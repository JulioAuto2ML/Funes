#!/usr/bin/env python3
"""
send_newsletter.py — Sends the daily AI Pulse HTML newsletter via Gmail SMTP.

Usage:
    python3 send_newsletter.py [YYYY-MM-DD] [--dir PATH] [--dry-run]
                               [--subject TEXT] [--recipients FILE] [--html FILE]
                               [--publication ID] [--ledger FILE]

    If no date is given, today's date is used. --subject and --recipients come
    from the publication config via publish_issue.py; on their own the defaults
    are the AI newsletter's, which is what this script was written for.

The issue directory — holding newsletter_<date>.html, subscribers.txt and
optionally .env — is `--dir PATH`, else $FUNES_PUBLISH_DIR, else the current
working directory. This script lives in the Funes repo and is deployed by
`git pull`; the mailing list and the credentials stay on the host and are
never in the repo.

Credentials — GMAIL_ADDRESS and GMAIL_APP_PASSWORD — are read from the
process environment first (Funes populates this from config/funes.local at
startup, see core/funes_config.h), with <dir>/.env, if present, overriding
that. A Gmail App Password is NOT your regular password — generate one at:
https://myaccount.google.com/apppasswords (requires 2FA on your Google
account).

Subscribers are read from <dir>/subscribers.txt (one address per line; # = comment).

One address failing does not stop the others, and every address that was sent
is appended to a ledger the moment the server accepts it (`--ledger FILE`;
with `--publication ID` <dir>/runs/<ID>/<date>.sent, the issue's, which is
what publish_issue.py passes; else <dir>/runs/<newsletter file>.sent). A second
run for the same issue skips what the ledger holds, so a retry reaches only the
addresses still owed. If the content differs from what the first recipients
got (<ledger>.sha256), it says CONTENT CHANGED (7.32.2).
Until 7.32.1 a refused address at line 40 ended the run with 39 people mailed,
was reported as "nothing was sent", and every retry mailed those 39 again.

Exit codes: 0 every address has it (now or before), 3 partial — some have it,
some do not (the ledger says which), 1 nothing was sent (bad input, login).
"""

import os
import re
import sys
import smtplib
from pathlib import Path
from datetime import date
from email.mime.multipart import MIMEMultipart
from email.mime.text import MIMEText

# ── Helpers ────────────────────────────────────────────────────────────────────

def issue_dir(explicit=None) -> Path:
    """Where the issue, the subscriber list and .env live."""
    return Path(explicit or os.environ.get("FUNES_PUBLISH_DIR") or Path.cwd()).resolve()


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


def load_subscribers(path: Path) -> list[str]:
    if not path.exists():
        print(f"WARNING: subscribers file not found at {path}")
        return []
    addrs = []
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            addrs.append(line)
    return addrs


def load_newsletter(work_dir: Path, target_date: date,
                    subject: str = "", html_name: str = "") -> tuple[str, str]:
    """Returns (subject, html_body). Raises FileNotFoundError if missing.

    `html_name` is the newsletter file when it is not newsletter_<date>.html — a
    publication configures its own path so two publications' issues never share
    a file. Relative names are relative to the issue directory."""
    html_path = work_dir / (html_name or f"newsletter_{target_date.isoformat()}.html")
    if not html_path.exists():
        raise FileNotFoundError(f"Newsletter not found: {html_path}")
    html = html_path.read_text(encoding="utf-8")

    if not subject:
        # The AI newsletter's line, kept as the default so a publication with no
        # configured subject behaves exactly as this script always has.
        friendly = target_date.strftime("%A, %B %-d, %Y")
        subject = f"AI Pulse · {friendly}"
    return subject, html


def load_ledger(path) -> set:
    """Addresses this issue has already been sent to (lower-cased)."""
    if not path or not Path(path).exists():
        return set()
    return {line.strip().lower() for line in Path(path).read_text(encoding="utf-8").splitlines()
            if line.strip()}


def _record_sent(path, addr):
    # Appended and synced one address at a time: the ledger is only worth
    # anything if a crash right after a send still leaves that send in it.
    if not path:
        return
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    with open(path, "a", encoding="utf-8") as f:
        f.write(addr + "\n")
        f.flush()
        os.fsync(f.fileno())


def content_digest(subject: str, html_body: str) -> str:
    import hashlib
    return hashlib.sha256((subject + "\n" + html_body).encode("utf-8")).hexdigest()


def _digest_path(ledger) -> Path:
    """Beside the ledger: what the issue's first recipients were sent."""
    return Path(str(ledger) + ".sha256")


class SendReport:
    """What one run did: sent now, sent before (ledger), failed with why, and
    not attempted because the connection could not be had back."""
    def __init__(self):
        self.sent, self.already, self.failed, self.not_attempted = [], [], [], []
        self.content_changed = False

    @property
    def complete(self):
        return not self.failed and not self.not_attempted

    def summary(self):
        line = (f"SUMMARY sent={len(self.sent)} already={len(self.already)} "
                f"failed={len(self.failed)} not_attempted={len(self.not_attempted)}")
        for addr, why in self.failed:
            line += f"\n  FAILED {addr}: {why}"
        for addr in self.not_attempted:
            line += f"\n  NOT ATTEMPTED {addr}"
        return line


def _connect(gmail_address, app_password):
    server = smtplib.SMTP("smtp.gmail.com", 587)
    server.ehlo()
    server.starttls()
    server.login(gmail_address, app_password)
    return server


def send_newsletter(
    gmail_address: str,
    app_password: str,
    subscribers: list[str],
    subject: str,
    html_body: str,
    dry_run: bool = False,
    sender_name: str = "AI Pulse",
    ledger=None,
) -> SendReport:
    """Sends the newsletter to every subscriber the ledger does not already
    list. A refused address is recorded and skipped; a dropped connection is
    re-opened once per address. Login failure raises, before anything is sent."""
    report = SendReport()
    if not subscribers:
        print("No subscribers found — nothing to send.")
        return report

    done = set() if dry_run else load_ledger(ledger)
    todo = []
    for addr in subscribers:
        (report.already if addr.lower() in done else todo).append(addr)
    if report.already:
        print(f"{len(report.already)} address(es) already have this issue (ledger {ledger}) — skipped.")
    if not todo:
        print("Every subscriber already has this issue — nothing to send.")
        return report

    # 7.32.2: the ledger is the issue's (publication + date), so a retry after
    # the HTML was rendered again still reaches only who is owed — but if what
    # it would send is not what the first recipients got, it says so rather
    # than quietly sending a different issue to the rest. The digest of the
    # first attempt's content stays beside the ledger.
    if ledger and not dry_run:
        digest = content_digest(subject, html_body)
        dpath = _digest_path(ledger)
        if dpath.exists():
            first = dpath.read_text(encoding="utf-8").strip()
            if done and first and first != digest:
                report.content_changed = True
                print(f"CONTENT CHANGED: {len(report.already)} subscriber(s) got an earlier "
                      f"version of this issue; the {len(todo)} still owed get this one.")
        elif not done:
            dpath.parent.mkdir(parents=True, exist_ok=True)
            dpath.write_text(digest + "\n", encoding="utf-8")

    plain = re.sub(r"<[^>]+>", "", html_body)
    plain = re.sub(r"\n{3,}", "\n\n", plain).strip()

    def message(addr):
        msg = MIMEMultipart("alternative")
        msg["Subject"] = subject
        # The subject already names the publication; the From line follows
        # it rather than hardcoding one publication's name into the sender.
        msg["From"]    = f"{sender_name} <{gmail_address}>"
        msg["To"]      = addr
        msg.attach(MIMEText(plain, "plain", "utf-8"))
        msg.attach(MIMEText(html_body, "html", "utf-8"))
        return msg.as_string()

    # A dry run still logs in: checking the credentials is half of what a
    # person running one before a first live send wants to know.
    print(f"Connecting to Gmail SMTP as {gmail_address} …")
    server = _connect(gmail_address, app_password)
    print("Authenticated ✓")
    if dry_run:
        for addr in todo:
            print(f"  [DRY RUN] Would send to: {addr}")
        try:
            server.quit()
        except Exception:
            pass
        print("Done.")
        return report
    try:
        for i, addr in enumerate(todo):
            for attempt in (1, 2):
                try:
                    server.sendmail(gmail_address, addr, message(addr))
                except smtplib.SMTPSenderRefused as e:
                    # The account itself is refused (quota, suspension): every
                    # other address would be refused the same way.
                    report.failed.append((addr, f"sender refused: {e.smtp_code} {e.smtp_error!r}"))
                    report.not_attempted.extend(todo[i + 1:])
                    print(f"  ✗ the server refuses the sender — stopping: {e}")
                    print(report.summary())
                    return report
                except (smtplib.SMTPRecipientsRefused, smtplib.SMTPDataError,
                        smtplib.SMTPResponseException) as e:
                    report.failed.append((addr, str(e)[:200]))
                    print(f"  ✗ Not sent to {addr}: {e}")
                    break
                except (smtplib.SMTPServerDisconnected, OSError) as e:
                    # Dropped mid-send (last: every SMTPException is an
                    # OSError): the message may or may not have been
                    # delivered; one possible duplicate beats a lost address.
                    if attempt == 2:
                        report.failed.append((addr, f"disconnected: {e}"))
                        break
                    try:
                        server = _connect(gmail_address, app_password)
                        continue
                    except (smtplib.SMTPException, OSError) as e2:
                        report.failed.append((addr, f"disconnected: {e}"))
                        report.not_attempted.extend(todo[i + 1:])
                        print(f"  ✗ lost the connection and could not reconnect: {e2}")
                        print(report.summary())
                        return report
                else:
                    _record_sent(ledger, addr)
                    report.sent.append(addr)
                    print(f"  ✓ Sent to {addr}")
                    break
    finally:
        try:
            server.quit()
        except Exception:
            pass

    print(report.summary())
    print("Done.")
    return report


# ── Main ───────────────────────────────────────────────────────────────────────

def main():
    args = sys.argv[1:]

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
    subject_line = take("--subject") or ""
    recipients   = take("--recipients") or "subscribers.txt"
    html_name    = take("--html") or ""
    ledger_arg   = take("--ledger")
    publication  = take("--publication") or ""

    dry_run = "--dry-run" in args
    positional = [a for a in args if not a.startswith("-")]

    if positional:
        try:
            target_date = date.fromisoformat(positional[0])
        except ValueError:
            print(f"ERROR: invalid date '{positional[0]}' — use YYYY-MM-DD format")
            sys.exit(1)
    else:
        target_date = date.today()

    work_dir = issue_dir(explicit_dir)

    # Load credentials — process environment first (Funes sets this from
    # config/funes.local at startup), <dir>/.env overrides if present.
    creds = {**os.environ, **load_env(work_dir / ".env")}
    gmail_address = creds.get("GMAIL_ADDRESS", "").strip()
    app_password  = creds.get("GMAIL_APP_PASSWORD", "").strip()

    if not gmail_address or not app_password:
        print(
            f"ERROR: GMAIL_ADDRESS and GMAIL_APP_PASSWORD must be set, either "
            f"in the environment (e.g. config/funes.local) or in "
            f"{work_dir / '.env'}\n"
            "  Generate an App Password at: https://myaccount.google.com/apppasswords\n"
            "  (2FA must be enabled on your Google account)"
        )
        sys.exit(1)

    # Load subscribers
    subscribers = load_subscribers(work_dir / recipients)
    print(f"Subscribers loaded: {len(subscribers)}")

    # Load newsletter
    try:
        subject, html_body = load_newsletter(work_dir, target_date, subject_line,
                                             html_name)
    except FileNotFoundError as e:
        print(f"ERROR: {e}")
        sys.exit(1)

    print(f"Subject: {subject}")
    print(f"Sending to {len(subscribers)} subscriber(s) …\n")

    # "AI Pulse · Thursday, ..." -> "AI Pulse". A subject built from a title is
    # the closest thing to a publication name this script is given.
    sender_name = subject.split("·")[0].strip() or "AI Pulse"
    html_file = Path(html_name).name if html_name else f"newsletter_{target_date.isoformat()}.html"
    # The issue's ledger, the one publish_issue.py passes, when the
    # publication is known (7.32.2); else one per newsletter file, as before.
    if ledger_arg:
        ledger = Path(ledger_arg)
    elif publication:
        ledger = work_dir / "runs" / publication / f"{target_date.isoformat()}.sent"
    else:
        ledger = work_dir / "runs" / f"{html_file}.sent"
    try:
        report = send_newsletter(gmail_address, app_password, subscribers, subject, html_body,
                                 dry_run=dry_run, sender_name=sender_name, ledger=ledger)
    except (smtplib.SMTPException, OSError) as e:
        # Before the first send (connect, TLS, login): nothing new went out.
        print(f"ERROR: could not start sending: {e}")
        sys.exit(1 if not load_ledger(ledger) else 3)
    if report.complete:
        sys.exit(0)
    sys.exit(3 if (report.sent or report.already) else 1)


if __name__ == "__main__":
    main()
