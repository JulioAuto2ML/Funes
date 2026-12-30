# publishing/

The scripts that turn a day's selected items into a rendered issue, put it in
people's inboxes, and post it to LinkedIn through the day. They used to live
only in `~/Documents/X_posts` on two machines and were deployed by `scp` — no
history, no review, and two copies that could silently diverge, one of which
decides whether mail goes out.

| Script | What it does |
|---|---|
| `publish_issue.py` | The current path. Renders a publication's artifacts from its issue JSON, re-checks every link, sends, writes the run record. Invoked by the `publish_issue` tool. |
| `send_newsletter.py` | Gmail SMTP. Takes `--subject` and `--recipients` from the publication config. |
| `post_tweet.py` | One LinkedIn post per invocation, from the issue JSON — and only if the day's run record says the issue was sent (or `partial`, 7.32.2). The post is the text and image; the source link goes in the **first comment**, a second API call (see below). |
| `linkedin_test.py` | The picture test, Mon 4 to Sat 16 January 2027 (see below): which item each slot posts, and whether with its image. Imported by `post_tweet.py`; outside the window slot N is item N. |
| `linkedin_report.py` | Matches a LinkedIn "Post Performance" export to the posted records and compares groups of posts within each day: `linkedin_report.py EXPORT.xlsx --dir data/newsletter [--csv OUT]`. Read-only. |
| `generate_images.py` | One LinkedIn illustration per item, from each item's `image_prompt`, through a running ComfyUI (Qwen Image 2.1). Writes `images/<pub>/<date>/<n>.png`. |
| `run_images.sh` | The cron entry for the above: lends the GPU from the LLM for a window and always gives it back (EXIT trap). Does nothing, GPU untouched, if there is nothing to render. While the model is away, `data/llm_maintenance.json` says until when, and Funes answers "back in N minutes" instead of failing (`src/core/llm_maintenance.h`). |
| `archive_newsletter.py` | Weekly (Sunday 04:00): everything dated more than 30 days ago — issues, runs, harvests, prompts, HTML, posts, carousels, images — into `archive/<YYYY-MM>.tar`; an original is deleted only once the tar holds it. `--dry-run` lists; restore with `tar -xf archive/2026-10.tar -C data/newsletter <path>`. |
| `weekly_carousel.py` | Sunday's LinkedIn carousel, one per edition: a PDF (cover, one slide per story, a closing slide) posted as a LinkedIn document. The stories are the first two items of each issue sent Monday–Saturday — the curator's own order, no model call. Links go in the first comment; `carousels/<pub>/<date>.json` stops a second post. `--dry-run` renders only. |
| `linkedin_token.py` | Keeps the LinkedIn token from lapsing unseen (it lasts 60 days; LinkedIn gives this app no refresh token). `check` (cron, daily) sends the admin a WhatsApp renewal link from seven days before expiry; `serve` (unit `linkedin-callback`) receives LinkedIn's redirect after the approval and writes the new token into `.env`; `url` prints a link now. The redirect goes through tailscale funnel's `/linkedin` path, so `LINKEDIN_REDIRECT_URI` must also be listed in the LinkedIn app. The callback acts only on the one pending random `state`, once. Added 2026-11-13, after the token expired at 19:15 the day before and the posts failed for a day with only a log line saying so. |
| `run_publication.sh` | The cron entry: runs the curator, then checks the run record rather than believing it. |
| `publish_newsletter.py` | The older path, reading the hand-written `X_posts_<date>.txt`. Still works, still tested; kept until the new path has run a clean week. Also the entry point to the test suite (`--self-test`). |

## Code here, data there

These scripts are code and live in the repo. The things they read and write are
not, and stay on the sending host:

| In the repo | On the host (`$FUNES_PUBLISH_DIR`) |
|---|---|
| the scripts above | `issues/<pub>/<date>.json` — the source of truth |
| `newsletter_template.html` (default) | `runs/<pub>/<date>.json` — what happened |
| `../publications/*.yaml` — the settings | `X_posts_<date>.txt`, `newsletter_<date>.html` — generated |
| — | `carousels/<pub>/<sunday>.{pdf,json}` — the weekly carousel and its post record |
| — | `.env` (Gmail + LinkedIn credentials), `subscribers.txt` |
| — | `linkedin/renew_state.json` — the one pending renewal `state` |

The issue directory is `--dir PATH`, else `$FUNES_PUBLISH_DIR`, else the current
working directory — in that order. It is deliberately *not* the script's own
directory, which is what tied the old copies to the machine they sat on.

Secrets are never in the repo, and `--dir` never needs to be a path inside it.

Nothing here parses a publication YAML. `publish_issue` copies the subject,
artifacts, channels and CTA into the issue JSON, and these read them from there
— one config dialect, in one language, in one place.

## Running

```sh
# Normally the publish_issue tool does this; by hand for a re-run or a rehearsal.
python3 publishing/publish_issue.py 2026-07-31 --publication ai-pulse \
        --dir data/newsletter --send

python3 publishing/post_tweet.py 3 --dir data/newsletter --dry-run
python3 publishing/publish_newsletter.py --self-test
```

Exit codes are the interface a caller branches on. `publish_issue.py`: `0` sent
(with `--send`) to every subscriber, `1` bad input or a send that reached nobody,
`2` broken links and nothing sent, `3` partial, `4` another run holds the issue,
`5` the record already says sent. `post_tweet.py`: `3` means it refused because
the day's issue did not go out, `6` another run held the day's posts too long.
A `partial` issue *is* posted, and is in the Sunday carousel (7.32.2, the
owner's call): most subscribers have it and the retry sends the same issue to
the rest. `weekly_carousel.py` takes `post_tweet.py`'s lock for its Sunday
(`6` busy as well).

**A send is per address, and remembered** (7.32.1). `send_newsletter.py` keeps
going past a refused address, reconnects once on a dropped connection, stops on
a refused *sender* (quota), and appends every accepted address to
`runs/<publication>/<date>.sent` as it goes. A retry skips those, so it reaches
only who is still owed; the run record says `partial` with `recipients`,
`failed` and `not_attempted` until then. The ledger is the issue's (publication + date),
not the HTML file's: `publish_issue.py` passes it, and `send_newsletter.py
--publication ID` by hand uses the same one. A retry whose rendered content
differs from what the first recipients got (`<ledger>.sha256`) still sends to
who is owed, but prints `CONTENT CHANGED` and the run record carries a `note`
(7.32.2). Before, one bad address at line 40
mailed 39 people, recorded `blocked`, told the curator "Nothing was sent", and
every retry mailed the 39 again.

**One run per issue at a time.** `publish_issue` (the tool) flocks
`runs/<publication>/<date>.lock` before it rewrites the issue and holds it
through `publish_issue.py --lock-held`; the script run by hand takes the same
lock, and refuses a `--send` whose record already says `sent`. `post_tweet.py`
waits for `posted/<publication>/<date>.lock` before reading the posted record,
so an approved `retry_post` in the cron slot's minute finds the slot posted.
`run_job_now` refuses a job that is already running.
A cron slot past the end of the issue exits `0` with "Nothing to post" — an
issue can carry fewer items than there are slots, because `publish_issue` drops
an item no page in the pool supports rather than sinking the whole issue, so a
short day is expected rather than a failure.

## The link goes in the first comment

LinkedIn demotes a post that carries an outbound link, so `post_tweet.py` posts
the text (and image) alone and then comments the source URL on it. A post is
therefore two API calls, and the second can fail after the first has made
something public. So the post id is written to
`posted/<publication>/<date>.json` the moment LinkedIn returns it, *before* the
comment is attempted:

```json
{"1": {"post_id": "urn:li:share:…", "comment": "done", "posted_at": "…"},
 "2": {"post_id": "urn:li:share:…", "comment": "pending", "comment_error": "HTTP 403 …"}}
```

- Re-running a slot only ever finishes its comment. It cannot repost.
- Every invocation also sweeps the day's earlier slots for comments still owed,
  so a transient failure heals at the next cron slot.
- The comment is retried (5 s, then 15 s) on 404/429/5xx and dropped connections
  — LinkedIn can 404 a post it created a second ago — and **not** on a 403,
  which is a missing permission and will not fix itself.
- Exit `4` = posted, but a comment is still owed. The post stays up without its
  link until a re-run or the next slot; look at `post_log.txt`.
- A corrupt `posted/` file is an error, not an empty record: treating it as
  empty would repost the day.

The comment is `POST /v2/socialActions/{post urn}/comments` as the member that
posted, which needs the `w_member_social` scope the post already requires.

## The picture test (7.38)

On 2026-12-05 no image was rendered and that day's text-only posts were seen 1.7
times as often as the days before: one day, so a hint. From 2027-01-04 to
2027-01-16 `post_tweet.py` asks `linkedin_test.py`, which draws, per edition and
day, the item each slot posts and whether it goes with its picture (half of
them). The shuffle is there because the curator's lead always took the first
slot, the one that does worst, so the hour and the item could not be told apart.
The images are still rendered for every item: Sunday's carousel uses them.

The draw is `posted/<pub>/<date>.plan.json`, made before the day's first post and
never redone; a day that already had posts when this was deployed is left alone.
Each posted entry keeps its `item`, `arm` and `image`. The dates are constants in
`linkedin_test.py`; after `END` nothing needs undoing.

To read it, from Monday 18 January: export the Post Performance table with every
post loaded and run `linkedin_report.py`. Topics are labelled by the curator from
7.38 on (`topic` in the issue), and the cap on policy stories
(`selection.topics` in the publication YAML) starts on the 18th, not before.

## Illustrations (LinkedIn only)

The curator may give each item an `image_prompt`; it is stored in the issue JSON
and listed in `image_prompts_<date>.json`. `run_images.sh` renders them once the
day's run record says `sent`, and `post_tweet.py` attaches `images/.../<n>.png`
to slot *n*. Images never reach the newsletter, and a missing or failed image
means that post goes out text-only.

Measured on yoda (RX 9060 XT 16 GB): ~170 s for the first image, ~106 s for each
after, nearly all of it the CPU VAE decode — the GPU decode runs out of memory
because the diffusion model stays resident, which is why ComfyUI runs with
`--cpu-vae`. **Funes has no model for the whole window** (~17 min for nine), so
schedule it where that is cheapest, and before the first post slot.

`run_images.sh` exit codes: `2` the issue was never sent, `4` VRAM never freed,
`5` the model did not come back healthy (look at this first), `6` already
running. The log is `images_log.txt`; ComfyUI's own is `comfy_images.log`.

## Scheduling

Funes has no scheduler. `run_publication.sh` is the smallest thing that closes
the gap that mattered — the newsletter was started by hand while the LinkedIn
posts consuming it were on cron, so a failed newsletter still left cron posting
yesterday's items.

Two editions share this machinery (`ai-pulse`, `ai-pulse-es`). Since
2026-11-02 they **alternate days**: English Monday, Wednesday and Friday,
Spanish Tuesday, Thursday and Saturday. Sunday has no issue; at 13:00 and 13:30
`weekly_carousel.py` posts each edition's carousel of the week instead. Both
editions harvest with `time_range: week` (bounded by `max_age_days`) so an
issue reaches back over the day without one.

The days are set in two places, and both have to agree:

- the issue itself is a Funes cron job per edition — change its days with
  `funes cron-schedule <id> "<expr>"`, which also moves the next run (the
  runner only re-reads a schedule after firing);
- images, posts and carousels are in the crontab, whose source is
  `scripts/yoda.crontab` — edit that and install it, not `crontab -e`.

Within a day the old timetable is unchanged: English posts on the hour, Spanish
on the half hour.

```cron
# Produce and send the issue, then post from it through the day.
0  9 * * * /path/to/Funes/publishing/run_publication.sh ai-pulse >> ~/Funes/data/newsletter/publication_log.txt 2>&1
30 12 * * * /usr/bin/python3 /path/to/Funes/publishing/post_tweet.py 1  >> ~/Funes/data/newsletter/post_log.txt 2>&1
30 13 * * * /usr/bin/python3 /path/to/Funes/publishing/post_tweet.py 2  >> ~/Funes/data/newsletter/post_log.txt 2>&1
...
30 21 * * * /usr/bin/python3 /path/to/Funes/publishing/post_tweet.py 10 >> ~/Funes/data/newsletter/post_log.txt 2>&1
```

Both ends read the same run record, so they agree on what "today went out"
means. Set `FUNES_PUBLISH_DIR` in the crontab or pass `--dir`.

The Spanish edition runs the same way, offset so the two never contend for the
model or the GPU. The newsletter is a Funes cron job (`schedule_job`, agent
`curator`, task "Publish today's ai-pulse-es issue", `30 10 * * *`); the rest is
crontab. The Spanish issue needs the LLM, so it starts only after the English
image window (09:30, which has ended between 09:43 and 09:48) has long closed,
and its own images follow at 11:00:

```cron
# Spanish edition: issue 10:30, images 11:00, posts on the half hour.
0 11 * * * /home/julio/Funes/publishing/run_images.sh ai-pulse-es >> ~/Funes/data/newsletter/images_log.txt 2>&1
30 13 * * * /usr/bin/python3 /home/julio/Funes/publishing/post_tweet.py 1 --publication ai-pulse-es --dir data/newsletter >> ~/Funes/data/newsletter/post_log.txt 2>&1
30 14 * * * … post_tweet.py 2 --publication ai-pulse-es …
...
30 21 * * * … post_tweet.py 9 --publication ai-pulse-es …
```

The Spanish issue is also limited to the nine slots its config asks for (the
English crontab has a tenth that the issue has never filled).

A scheduler inside Funes is a bigger question — it wants a job table, retries
and a UI — and is deliberately not this.

## Deployment

Same `git pull` as the binary (see the yoda deployment notes). Nothing to copy.

## Tests

`publishing/tests/`, run by `ctest` as the `publishing` test and by
`--self-test` on the host. One suite, both places.
