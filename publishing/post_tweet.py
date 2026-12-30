#!/usr/bin/env python3
"""
post_tweet.py — Posts one item of today's issue to LinkedIn.

Usage:
    python3 post_tweet.py <post_number> [--dir PATH] [--publication ID]
                          [--date YYYY-MM-DD] [--dry-run]

If <dir>/images/<publication>/<date>/<post_number>.png exists (see
generate_images.py) it is attached to the post. An image is garnish: a missing
file, or an upload that fails, posts text-only rather than not at all.

    post_number: the cron slot, 1-based. It is also the item's position in the
                 issue, except while linkedin_test.py's test runs: then the day's
                 plan says which item the slot posts, and whether with its image.
                 The posted record keeps `item`, `arm` and `image` per slot.

Two things changed when this moved into the repo, and both were bugs.

**It reads the issue JSON, not the posts .txt.** There used to be two
hand-rolled parsers of an undocumented format that a language model typed out —
one here, one in publish_newsletter.py — and they did not agree with each other.
Now the issue JSON is the source of truth and the .txt is a generated artifact,
so the URL this posts is the one the harvester fetched and the publisher
link-checked, not one re-parsed out of prose.

**It refuses to post when the day's run says nothing was sent.** (A partial
send — some subscribers have it, a retry will reach the rest — counts as sent
since 7.32.2.) Cron fires ten
times a day whether or not the morning's newsletter succeeded. Without this
check, a blocked run left yesterday's posts file in place and cron cheerfully
published from it — the asymmetry that made a silent failure into ten public
ones.

**The link goes in the first comment, not the body.** LinkedIn demotes a post
that carries an outbound link, so the post is the text (and image) alone and the
source URL follows as a comment, in a second API call. That makes a post two
steps, and the second can fail after the first has made something public — so
the post's id is written to <dir>/posted/<publication>/<date>.json the moment
LinkedIn returns it, before the comment is attempted. Re-running a slot then
only ever finishes the comment: it can never repost. Every invocation also
sweeps today's earlier slots for comments still owed, so a transient failure is
repaired by the next cron slot without anyone looking.

Credentials are read from <dir>/.env, which stays on the host.

Exit codes:
    0  posted and commented (or, with --dry-run, would have been)
    1  usage/input error
    3  refused: no run record for that date, or the issue was not sent
    4  posted, but a link comment could not be added (post id is on record;
       re-run the slot, or wait for the next one, to finish it)
    5  uncertain: the post request failed after it may have reached LinkedIn
       (or an earlier attempt did). Not retried without --force.
    6  busy: another run held this issue's posts for LOCK_WAIT_SECONDS. Nothing
       was posted.

Runs for one issue take turns (7.32.1): posted/<publication>/<date>.lock is
flock'ed from reading the posted record to writing it, so an approved
`retry_post` that lands in the cron slot's minute waits, then finds the slot
posted, instead of posting it a second time.
"""

import fcntl
import json
import os
import sys
import time
from datetime import date
from pathlib import Path
from urllib.parse import quote

import requests

SCRIPT_DIR = Path(__file__).parent.resolve()

EXIT_COMMENT_FAILED = 4
# The post request failed after it may have reached LinkedIn: the post may be
# public. The slot is recorded as uncertain and never posted again without
# --force — a person looks at the profile first (the token cannot read posts).
# A run record whose issue went out (7.32.2: a partial send did).
SENT_STATUSES = ("sent", "partial")

EXIT_UNCERTAIN = 5
EXIT_BUSY = 6
# How long a run waits for another run on the same issue before giving up. A
# post plus its comment retries takes well under a minute.
LOCK_WAIT_SECONDS = 300

# Seconds to wait before each retry of a comment. LinkedIn can answer 404 for a
# post it created a second earlier, so a short wait fixes the common failure;
# a module constant so tests don't sleep.
COMMENT_RETRY_DELAYS = (5, 15)
_RETRYABLE_COMMENT_STATUS = {404, 429, 500, 502, 503, 504}

sys.path.insert(0, str(SCRIPT_DIR))
import linkedin_test                                # noqa: E402
from publish_newsletter import issue_dir           # noqa: E402


# ── The issue and its run record ──────────────────────────────────────────────

def load_sent_issue(work_dir: Path, publication: str, target_date: date) -> dict:
    """The issue, but only if the run record says it went out.

    Raises RuntimeError with a message written for a cron log — nobody is
    watching when this fires, so the line it leaves behind is the whole
    diagnosis.
    """
    day = target_date.isoformat()
    run_path = work_dir / "runs" / publication / f"{day}.json"
    if not run_path.exists():
        raise RuntimeError(
            f"no run record at {run_path} — {publication} was never published "
            f"for {day}, so there is nothing to post.")

    record = json.loads(run_path.read_text(encoding="utf-8"))
    status = record.get("status")
    # 7.32.2: "partial" too — the issue went out, to most subscribers, and
    # the owner wants it on LinkedIn like a full send; the retry that reaches
    # the rest sends the same issue (runs/<publication>/<date>.sent).
    if status not in SENT_STATUSES:
        raise RuntimeError(
            f"{publication} {day} has status '{status}'"
            + (f" ({record['reason']})" if record.get("reason") else "")
            + " — refusing to post from an issue that did not go out.")

    issue_path = work_dir / "issues" / publication / f"{day}.json"
    if not issue_path.exists():
        raise RuntimeError(f"run record says sent, but no issue at {issue_path}")
    return json.loads(issue_path.read_text(encoding="utf-8"))


def _item(issue: dict, post_number: int) -> dict:
    items = issue.get("items", [])
    if post_number < 1 or post_number > len(items):
        raise IndexError(f"post_number must be between 1 and {len(items)}")
    return items[post_number - 1]


# Tells the reader where the link went, in the issue's language.
LINK_NOTES = {"en": "🔗 Full article in the first comment 👇",
              "es": "🔗 Artículo completo en el primer comentario 👇"}


def post_body(issue: dict, post_number: int) -> str:
    """Item N as a LinkedIn post: the text, a note pointing at the first
    comment, and the publication's own call to action — no link, which goes in
    the comment (see comment_text). Every part of it is looked up, not parsed."""
    item = _item(issue, post_number)
    emoji = item.get("emoji", "").strip()
    text = f"{emoji} {item['text']}".strip()
    note = LINK_NOTES.get(issue.get("language", "en"), LINK_NOTES["en"])
    cta = (issue.get("cta") or "").strip()
    return "\n\n".join(part for part in (text, note, cta) if part)


def comment_text(issue: dict, post_number: int) -> str:
    """The first comment on item N: its source URL, the one the harvester
    fetched and the publisher link-checked."""
    return _item(issue, post_number)["url"]


# ── What has been posted ──────────────────────────────────────────────────────

def posted_path(work_dir: Path, publication: str, target_date: date) -> Path:
    return work_dir / "posted" / publication / f"{target_date.isoformat()}.json"


def load_posted(work_dir: Path, publication: str, target_date: date) -> dict:
    """{slot: {post_id, posted_at, item, arm, image, comment: "pending"|"done",
    comment_error?}}. Records from before 7.38 have no `item`: it was the slot.

    A missing file is an empty record; an unreadable one is an error. Treating
    a corrupt record as empty would let the next cron slot repost the day."""
    path = posted_path(work_dir, publication, target_date)
    if not path.exists():
        return {}
    try:
        record = json.loads(path.read_text(encoding="utf-8"))
        if not isinstance(record, dict):
            raise ValueError("not a JSON object")
        return record
    except (ValueError, OSError) as e:
        raise RuntimeError(f"cannot read the posted record {path}: {e} — fix or "
                           f"remove it; refusing to guess what was already posted.")


def save_posted(work_dir: Path, publication: str, target_date: date, record: dict):
    path = posted_path(work_dir, publication, target_date)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(record, indent=1, ensure_ascii=False), encoding="utf-8")
    os.replace(tmp, path)


# ── The illustration ──────────────────────────────────────────────────────────

PNG_MAGIC = b"\x89PNG\r\n\x1a\n"


def lock_posts(work_dir: Path, publication: str, target_date: date, wait_s: float):
    """An exclusive flock on posted/<publication>/<date>.lock, waited for up to
    wait_s seconds; None if another run still holds it. Held until the file
    object is closed or the process exits."""
    path = work_dir / "posted" / publication / f"{target_date.isoformat()}.lock"
    path.parent.mkdir(parents=True, exist_ok=True)
    f = open(path, "a")
    deadline = time.monotonic() + wait_s
    while True:
        try:
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return f
        except BlockingIOError:
            if time.monotonic() >= deadline:
                f.close()
                return None
            time.sleep(1)


def image_path(work_dir: Path, publication: str, target_date: date, slot: int):
    """The slot's illustration, or None. generate_images.py writes
    <dir>/images/<publication>/<date>/<slot>.png; anything that is not a real PNG
    (empty, truncated at the header, an error page) counts as absent, so a
    render that died half way becomes a text-only post rather than a broken
    attachment."""
    path = (work_dir / "images" / publication / target_date.isoformat()
            / f"{slot}.png")
    try:
        with open(path, "rb") as f:
            return path if f.read(len(PNG_MAGIC)) == PNG_MAGIC else None
    except OSError:
        return None


# ── Credentials ───────────────────────────────────────────────────────────────

def load_env(path: Path) -> dict:
    env = {}
    if not path.exists():
        return env
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            key, _, value = line.partition("=")
            env[key.strip()] = value.strip()
    return env


def get_valid_token(creds: dict) -> str:
    token = creds.get("LI_ACCESS_TOKEN", "")
    expiry = int(creds.get("LI_TOKEN_EXPIRY", 0))

    if not token:
        print("ERROR: no access token found. Run:  python3 linkedin_auth.py")
        sys.exit(1)

    if expiry and time.time() > expiry:
        print("ERROR: LinkedIn access token has expired (valid for 60 days).")
        print("Re-run:  python3 linkedin_auth.py")
        sys.exit(1)

    if expiry and time.time() > expiry - 7 * 86400:
        days_left = int((expiry - time.time()) / 86400)
        print(f"Warning: LinkedIn token expires in {days_left} day(s). "
              "Run linkedin_auth.py soon to avoid interruption.")

    return token


# ── LinkedIn API ──────────────────────────────────────────────────────────────

def get_person_urn(token: str) -> str:
    r = requests.get(
        "https://api.linkedin.com/v2/userinfo",
        headers={"Authorization": f"Bearer {token}"}
    )
    r.raise_for_status()
    return f"urn:li:person:{r.json()['sub']}"


def upload_image(path: Path, token: str, author: str) -> str:
    """Registers an upload, PUTs the bytes, returns the asset URN."""
    auth = {"Authorization": f"Bearer {token}"}
    r = requests.post(
        "https://api.linkedin.com/v2/assets?action=registerUpload",
        headers={**auth, "Content-Type": "application/json"},
        json={"registerUploadRequest": {
            "recipes": ["urn:li:digitalmediaRecipe:feedshare-image"],
            "owner": author,
            "serviceRelationships": [{
                "relationshipType": "OWNER",
                "identifier": "urn:li:userGeneratedContent"}]}})
    r.raise_for_status()
    value = r.json()["value"]
    upload_url = (value["uploadMechanism"]
                  ["com.linkedin.digitalmedia.uploading.MediaUploadHttpRequest"]
                  ["uploadUrl"])
    put = requests.put(upload_url, headers=auth, data=path.read_bytes())
    put.raise_for_status()
    return value["asset"]


def post_to_linkedin(text: str, token: str, image=None, title: str = "",
                     author: str = None, sent: dict = None) -> str:
    """Posts `text`, with `image` attached when there is one and it uploads;
    `sent`, when given, gets "image": whether it did.

    Only the *upload* falls back to text-only. A failure creating the post
    itself is raised and never retried: it may have half gone through, and
    retrying is how a profile ends up with the same item twice."""
    author = author or get_person_urn(token)

    asset = None
    if image is not None:
        try:
            asset = upload_image(image, token, author)
        except Exception as e:                       # noqa: BLE001 — reported below
            print(f"WARNING: image upload failed ({e}); posting text-only.")

    if sent is not None:
        sent["image"] = bool(asset)

    content = {"shareCommentary": {"text": text}, "shareMediaCategory": "NONE"}
    if asset:
        media = {"status": "READY", "media": asset}
        if title:
            media["title"] = {"text": title}
        content.update(shareMediaCategory="IMAGE", media=[media])

    r = create_post(lambda: requests.post(
        "https://api.linkedin.com/v2/ugcPosts",
        headers={
            "Authorization": f"Bearer {token}",
            "Content-Type": "application/json",
            "X-Restli-Protocol-Version": "2.0.0"
        },
        json={
            "author": author,
            "lifecycleState": "PUBLISHED",
            "specificContent": {"com.linkedin.ugc.ShareContent": content},
            "visibility": {
                "com.linkedin.ugc.MemberNetworkVisibility": "PUBLIC"
            }
        }
    ), "ugcPosts")
    return r.headers.get("x-restli-id", r.text)


class UncertainPost(RuntimeError):
    """The create-post request failed in a way that does not say it was not
    created: the connection dropped after it was sent, or a 5xx/timeout. On
    2026-11-14 a 'Connection reset by peer' on ugcPosts was logged as a failed
    post; the post was public, and the retry made it twice."""


# Failures that say the request never left: nothing can have been created.
_NEVER_SENT = ("ConnectTimeout", "NewConnectionError", "NameResolutionError",
               "Failed to establish a new connection", "Failed to resolve")


def may_have_arrived(error: Exception) -> bool:
    text = f"{type(error).__name__}: {error}"
    return not any(sign in text for sign in _NEVER_SENT)


def create_post(send, what: str):
    """Runs `send()` (the one request that creates a post) and returns its
    response, raising UncertainPost when a failure leaves it unknown whether
    LinkedIn created it, and the plain error when it surely did not."""
    try:
        r = send()
    except Exception as e:                        # noqa: BLE001 — classified here
        if may_have_arrived(e):
            raise UncertainPost(f"{what}: {type(e).__name__}: {e}") from e
        raise
    if r.status_code >= 500:
        raise UncertainPost(f"{what}: HTTP {r.status_code} {(r.text or '')[:200]}".strip())
    r.raise_for_status()
    return r


def post_comment(post_urn: str, text: str, token: str, author: str) -> None:
    """Adds `text` as a comment on `post_urn`, as `author`. Raises RuntimeError
    when it cannot.

    Unlike the post, the comment is retried — but only on failures that mean
    "not yet" (404 right after creation, 429, 5xx, a dropped connection). A 403
    is a missing permission, and asking again will not grant it."""
    url = ("https://api.linkedin.com/v2/socialActions/"
           f"{quote(post_urn, safe='')}/comments")
    headers = {"Authorization": f"Bearer {token}",
               "Content-Type": "application/json",
               "X-Restli-Protocol-Version": "2.0.0"}
    body = {"actor": author, "message": {"text": text}}

    last = "no attempt made"
    for delay in (0,) + tuple(COMMENT_RETRY_DELAYS):
        if delay:
            time.sleep(delay)
        try:
            r = requests.post(url, headers=headers, json=body)
        except Exception as e:                        # noqa: BLE001 — retried below
            last = f"{type(e).__name__}: {e}"
            # Dropped after it was sent: the comment may be there. Asking again
            # is how a post gets its link twice.
            if may_have_arrived(e):
                raise UncertainPost(f"comment on {post_urn}: {last}") from e
            continue
        if r.status_code < 400:
            return
        last = f"HTTP {r.status_code} {(r.text or '')[:200]}".strip()
        if r.status_code not in _RETRYABLE_COMMENT_STATUS:
            break
    raise RuntimeError(f"comment on {post_urn} failed: {last}")


def finish_comments(issue: dict, posted: dict, work_dir: Path, publication: str,
                    target_date: date, token: str, author: str) -> list:
    """Adds every comment still owed today, lowest slot first, saving after each
    so a crash half way loses nothing. Returns the slots that still owe one."""
    still_owed = []
    for slot in sorted((k for k, v in posted.items()
                        if v.get("post_id") and v.get("comment") not in ("done", "uncertain")), key=int):
        entry = posted[slot]
        try:
            post_comment(entry["post_id"], comment_text(issue, entry.get("item", int(slot))),
                         token, author)
        except UncertainPost as e:
            # Not asked again: a person checks whether the link is there.
            print(f"WARNING: slot {slot}'s link comment may or may not be there: {e}")
            entry.update(comment="uncertain", comment_error=str(e))
        except (RuntimeError, IndexError, KeyError) as e:
            print(f"WARNING: slot {slot} is posted but has no link comment yet: {e}")
            entry.update(comment="pending", comment_error=str(e))
            still_owed.append(int(slot))
        else:
            print(f"Commented the source link on slot {slot}.")
            entry.update(comment="done")
            entry.pop("comment_error", None)
        save_posted(work_dir, publication, target_date, posted)
    return still_owed


# ── Main ──────────────────────────────────────────────────────────────────────

def main():
    return main_with_args(sys.argv[1:])


# Split from main() so the exit codes can be tested without patching sys.argv —
# they are the interface cron branches on, so they deserve coverage.
def main_with_args(args):

    def take(flag):
        if flag not in args:
            return None
        i = args.index(flag)
        if i + 1 >= len(args):
            print(f"ERROR: {flag} needs a value")
            sys.exit(1)
        value = args[i + 1]
        del args[i:i + 2]
        return value

    explicit_dir = take("--dir")
    publication = take("--publication") or "ai-pulse"
    day = take("--date")
    dry_run = "--dry-run" in args
    force = "--force" in args

    positional = [a for a in args if not a.startswith("-")]
    if len(positional) != 1 or not positional[0].isdigit():
        print("Usage: python3 post_tweet.py <post_number> [--dir PATH] "
              "[--publication ID] [--date YYYY-MM-DD] [--dry-run] [--force]")
        return 1
    post_number = int(positional[0])

    try:
        target_date = date.fromisoformat(day) if day else date.today()
    except ValueError:
        print(f"ERROR: invalid date '{day}' — use YYYY-MM-DD")
        return 1

    work_dir = issue_dir(explicit_dir)

    try:
        issue = load_sent_issue(work_dir, publication, target_date)
    except RuntimeError as e:
        print(f"REFUSED: {e}")
        return 3
    except (KeyError, json.JSONDecodeError) as e:
        print(f"ERROR: {e}")
        return 1

    # An issue can legitimately carry fewer items than there are cron slots:
    # publish_issue drops an item whose post text no page in the pool supports
    # rather than sinking the whole issue. A slot past the end is therefore an
    # expected quiet day, not a failure — exiting non-zero here would put an
    # ERROR in the log most days and teach us to stop reading it.
    item_count = len(issue.get("items", []))
    if post_number > item_count:
        print(f"Nothing to post: today's {publication} issue has {item_count} "
              f"item(s), and this is slot {post_number}.")
        return 0

    try:
        item, arm = linkedin_test.assignment(
            work_dir, publication, target_date, post_number, item_count,
            load_posted(work_dir, publication, target_date), save=not dry_run)
    except RuntimeError as e:
        print(f"ERROR: {e}")
        return 1
    if item > item_count:
        print(f"Nothing to post: slot {post_number} was drawn an item the issue no longer has.")
        return 0

    # Withdrawn: an item found wrong after the issue went out (the 2026-11-13
    # post naming models no page mentioned). It stays in the record, which is
    # what happened, but is not posted again — here or in Sunday's carousel.
    if issue["items"][item - 1].get("withdrawn"):
        print(f"Not posting #{post_number}: the item is withdrawn "
              f"({issue['items'][item - 1]['withdrawn']}).")
        return 0

    try:
        text = post_body(issue, item)
    except (IndexError, KeyError) as e:
        print(f"ERROR: {e}")
        return 1

    image = (None if arm == linkedin_test.TEXT
             else image_path(work_dir, publication, target_date, item))
    title = issue["items"][item - 1].get("headline", "")
    print(f"Posting #{post_number} to LinkedIn:\n{text}\n")
    if arm:
        print(f"picture test: slot {post_number} posts item {item}, {arm}")
    print(f"first comment: {comment_text(issue, item)}")
    print(f"image: {image}" if image else "no image for this slot (text-only)")
    if dry_run:
        print("[DRY RUN] nothing was posted.")
        return 0

    lock = lock_posts(work_dir, publication, target_date, LOCK_WAIT_SECONDS)
    if lock is None:
        print(f"BUSY: another run has held {publication} {target_date.isoformat()}'s posts "
              f"for {LOCK_WAIT_SECONDS}s. Nothing was posted; the next slot will sweep it.")
        return EXIT_BUSY
    try:
        return _post_slot(issue, post_number, text, image, title, work_dir, publication,
                          target_date, force, item, arm)
    finally:
        lock.close()


def _post_slot(issue, post_number, text, image, title, work_dir, publication, target_date,
               force, item, arm):
    try:
        posted = load_posted(work_dir, publication, target_date)
    except RuntimeError as e:
        print(f"ERROR: {e}")
        return 1

    slot = str(post_number)
    already = bool(posted.get(slot, {}).get("post_id"))
    owes_comment = any(v.get("post_id") and v.get("comment") not in ("done", "uncertain")
                       for v in posted.values())
    uncertain = posted.get(slot, {}).get("uncertain")
    if uncertain and not already and not force:
        print(f"UNCERTAIN: slot {post_number} may already be on LinkedIn — an earlier attempt "
              f"({posted[slot].get('attempted_at', '?')}) failed after sending: {uncertain}. "
              "Not posting again. Look at the profile; if it is not there, re-run with --force.")
        return EXIT_UNCERTAIN
    if already and not owes_comment:
        print(f"Slot {post_number} is already posted and commented — nothing to do.")
        return 0

    token = get_valid_token(load_env(work_dir / ".env"))
    author = get_person_urn(token)

    if already:
        print(f"Slot {post_number} is already posted ({posted[slot]['post_id']}); "
              "not posting again.")
    else:
        drawn = {"item": item, **({"arm": arm} if arm else {})}
        sent = {}
        try:
            post_id = post_to_linkedin(text, token, image, title, author=author, sent=sent)
        except UncertainPost as e:
            posted[slot] = {"uncertain": str(e)[:300], **drawn,
                            "attempted_at": time.strftime("%Y-%m-%dT%H:%M:%S%z")}
            save_posted(work_dir, publication, target_date, posted)
            print(f"UNCERTAIN: slot {post_number} may be on LinkedIn — {e}. Recorded; it will "
                  "not be posted again without --force. Look at the profile.")
            return EXIT_UNCERTAIN
        # Written before the comment is attempted: from here on the post is
        # public, and this record is what stops a re-run from making a second.
        posted[slot] = {"post_id": post_id, "comment": "pending", **drawn, **sent,
                        "posted_at": time.strftime("%Y-%m-%dT%H:%M:%S%z")}
        save_posted(work_dir, publication, target_date, posted)
        print(f"Posted successfully! Post ID: {post_id}")

    if finish_comments(issue, posted, work_dir, publication, target_date,
                       token, author):
        print("Exit 4: posted, but a link comment is still owed.")
        return EXIT_COMMENT_FAILED
    return 0


if __name__ == "__main__":
    sys.exit(main())
