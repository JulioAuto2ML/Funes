#!/usr/bin/env python3
"""Move old newsletter issues and images out of the working directory, weekly.

data/newsletter grows by a day's issue, run record, harvest, prompts, HTML,
posts and ~10 PNGs (≈15 MB) three times a week per edition. Nothing reads them
after a few weeks: the harvest dedups against the last `dedup_issues` issues
(default 7), the Sunday carousel reads the past week, post_tweet reads today's.
So everything dated more than --keep-days ago (default 30) goes into
`archive/<YYYY-MM>.tar` by its own date, and is then deleted from the working
directory.

What counts as dated:
  - top-level files `harvest_*`, `image_prompts_*`, `newsletter_*`, `X_posts_*`
    whose name ends in a date (so newsletter_template.html and the logs stay);
  - `<issues|runs|images|carousels|posted>/<publication>/<date>…` — a file
    (2026-10-20.json, 2026-10-13.zip) or a directory (images/…/2026-10-20/).

The one rule: **nothing is deleted that is not, verifiably, in the archive.**
A month's tar is rebuilt beside the old one (copy, append, re-read, compare every
member's size) and only then renamed over it; an interrupted run leaves the old
tar and every original where they were. A name already archived is not added
twice: with the same size the original is just deleted (an earlier run was
interrupted after archiving it), with a different size it is kept and reported —
something rewrote it, and it is not what the archive holds.

Restore with `tar -xf archive/2026-10.tar -C data/newsletter <path>`.

Usage:
  archive_newsletter.py --dir data/newsletter [--keep-days 30] [--dry-run]

Exit: 0 done (or nothing to do), 1 something was kept because it could not be
verified (the output says what), 2 bad arguments.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import sys
import tarfile
from datetime import date, datetime, timedelta
from pathlib import Path

TOP_PREFIXES = ("harvest_", "image_prompts_", "newsletter_", "X_posts_")
SUBDIRS = ("issues", "runs", "images", "carousels", "posted")
TOP_DATED = re.compile(r"_(\d{4}-\d{2}-\d{2})\.[A-Za-z0-9]+$")
LEADING_DATE = re.compile(r"^(\d{4}-\d{2}-\d{2})(?:$|[._-])")


def log(msg: str) -> None:
    print(f"[{datetime.now().isoformat(timespec='seconds')}] {msg}", flush=True)


def parse_day(s: str) -> date | None:
    try:
        return date.fromisoformat(s)
    except ValueError:
        return None


def dated_items(root: Path) -> list[tuple[date, Path]]:
    """(date, path) for everything this script is allowed to archive."""
    out: list[tuple[date, Path]] = []
    for p in root.iterdir():
        if p.is_file() and p.name.startswith(TOP_PREFIXES):
            m = TOP_DATED.search(p.name)
            if m and (d := parse_day(m.group(1))):
                out.append((d, p))
    for sub in SUBDIRS:
        base = root / sub
        if not base.is_dir():
            continue
        for pub in base.iterdir():
            if not pub.is_dir() or pub.is_symlink():
                continue
            for p in pub.iterdir():
                m = LEADING_DATE.match(p.name)
                if m and not p.is_symlink() and (d := parse_day(m.group(1))):
                    out.append((d, p))
    return sorted(out)


def files_of(item: Path) -> list[Path]:
    if item.is_dir():
        return sorted(f for f in item.rglob("*") if f.is_file() and not f.is_symlink())
    return [item]


def tar_sizes(path: Path) -> dict[str, int]:
    if not path.exists():
        return {}
    with tarfile.open(path) as t:
        return {m.name: m.size for m in t.getmembers() if m.isfile()}


def archive_month(root: Path, month: str, items: list[Path]) -> tuple[int, int, list[str]]:
    """Archive `items` into archive/<month>.tar. Returns (items removed, bytes freed, problems)."""
    arch_dir = root / "archive"
    arch_dir.mkdir(exist_ok=True)
    final = arch_dir / f"{month}.tar"
    tmp = arch_dir / f".{month}.tar.tmp"
    tmp.unlink(missing_ok=True)

    before = tar_sizes(final)
    problems: list[str] = []
    to_add: list[tuple[Path, str]] = []
    for item in items:
        for f in files_of(item):
            name = f.relative_to(root).as_posix()
            if name in before:
                if before[name] != f.stat().st_size:
                    problems.append(f"{name}: already archived with a different size — kept")
                continue
            to_add.append((f, name))

    if to_add:
        if final.exists():
            shutil.copyfile(final, tmp)
        with tarfile.open(tmp, "a") as t:
            for f, name in to_add:
                t.add(f, arcname=name, recursive=False)
        with open(tmp, "rb") as fh:
            os.fsync(fh.fileno())
        after = tar_sizes(tmp)   # re-read from disk: this is the check
        for name, size in before.items():
            if after.get(name) != size:
                tmp.unlink(missing_ok=True)
                return 0, 0, [f"{month}.tar: rebuilt copy lost {name}; nothing changed"]
        os.replace(tmp, final)
    else:
        after = before

    removed, freed = 0, 0
    for item in items:
        fs = files_of(item)
        ok = all(after.get(f.relative_to(root).as_posix()) == f.stat().st_size for f in fs)
        if not ok:
            if not any(p.startswith(item.relative_to(root).as_posix()) for p in problems):
                problems.append(f"{item.relative_to(root)}: not verified in {final.name} — kept")
            continue
        size = sum(f.stat().st_size for f in fs)
        if item.is_dir():
            shutil.rmtree(item)
        else:
            item.unlink()
        removed += 1
        freed += size
    return removed, freed, problems


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--dir", required=True, help="the newsletter working directory")
    ap.add_argument("--keep-days", type=int, default=30)
    ap.add_argument("--today", help="YYYY-MM-DD (tests); default: today")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args(argv)

    root = Path(args.dir).resolve()
    if not root.is_dir():
        print(f"no such directory: {root}", file=sys.stderr)
        return 2
    if args.keep_days < 14:
        # The carousel reads a week, the harvest dedups against ~2.5 weeks.
        print("--keep-days below 14 would archive issues still in use", file=sys.stderr)
        return 2
    today = parse_day(args.today) if args.today else date.today()
    if today is None:
        print(f"bad --today: {args.today}", file=sys.stderr)
        return 2
    cutoff = today - timedelta(days=args.keep_days)

    by_month: dict[str, list[Path]] = {}
    for d, p in dated_items(root):
        if d < cutoff:
            by_month.setdefault(d.strftime("%Y-%m"), []).append(p)

    log(f"=== archive {root} — before {cutoff.isoformat()} ({args.keep_days} days kept) ===")
    if not by_month:
        log("nothing to archive")
        return 0

    problems: list[str] = []
    total_items = total_bytes = 0
    for month in sorted(by_month):
        items = by_month[month]
        if args.dry_run:
            for p in items:
                print(f"  would archive {p.relative_to(root)} → archive/{month}.tar")
            continue
        n, b, probs = archive_month(root, month, items)
        total_items += n
        total_bytes += b
        problems += probs
        log(f"{month}: {n} of {len(items)} archived, {b / 1e6:.1f} MB freed")

    for p in problems:
        log(f"KEPT {p}")
    if not args.dry_run:
        log(f"done: {total_items} item(s), {total_bytes / 1e6:.1f} MB moved into archive/"
            + (f"; {len(problems)} kept" if problems else ""))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
