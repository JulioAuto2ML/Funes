#!/usr/bin/env python3
"""
linkedin_report.py — what LinkedIn's numbers say about the posts we made.

Usage:
    python3 linkedin_report.py EXPORT.xlsx [--dir PATH] [--from YYYY-MM-DD]
                               [--to YYYY-MM-DD] [--csv OUT.csv]

EXPORT is the "Post Performance" table's own export (desktop: Analytics → the
table with one row per post → scroll until every post is loaded → Export; it
writes only the rows that are loaded). Each row is matched to the posted record
by the id in its url, and the issue says what the post was.

Every comparison is between posts of the same edition and day: impressions swing
more from one day to the next than anything we choose. `x1.50` means the group was
seen 1.5 times as often as the rest of its day (geometric mean); `p` is how often
shuffling the labels within each day gives a difference that large. Posts less
than two days older than the newest in the file are left out: still being shown.

Reads only; needs nothing but the standard library.
"""

import csv
import json
import math
import random
import re
import sys
import zipfile
from collections import defaultdict
from datetime import datetime, timezone
from pathlib import Path
from statistics import median
from xml.etree import ElementTree

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR))
from publish_newsletter import issue_dir   # noqa: E402

SETTLE_HOURS = 48
SHUFFLES = 4000
_NS = "{http://schemas.openxmlformats.org/spreadsheetml/2006/main}"


def read_xlsx(path: Path) -> list:
    """The first sheet as a list of rows of strings."""
    with zipfile.ZipFile(path) as z:
        shared = []
        if "xl/sharedStrings.xml" in z.namelist():
            root = ElementTree.fromstring(z.read("xl/sharedStrings.xml"))
            shared = ["".join(t.text or "" for t in si.iter(_NS + "t"))
                      for si in root.iter(_NS + "si")]
        sheet = sorted(n for n in z.namelist() if n.startswith("xl/worksheets/sheet"))[0]
        rows = []
        for row in ElementTree.fromstring(z.read(sheet)).iter(_NS + "row"):
            cells = {}
            for at, c in enumerate(row.iter(_NS + "c")):
                ref = re.match(r"[A-Z]+", c.get("r") or "")
                col = at
                if ref:
                    col = 0
                    for ch in ref.group():
                        col = col * 26 + ord(ch) - 64
                    col -= 1
                if c.get("t") == "inlineStr":
                    value = "".join(t.text or "" for t in c.iter(_NS + "t"))
                else:
                    v = c.find(_NS + "v")
                    value = (v.text or "") if v is not None else ""
                    if c.get("t") == "s" and value:
                        value = shared[int(value)]
                cells[col] = value
            rows.append([cells.get(i, "") for i in range(max(cells, default=-1) + 1)])
    return rows


def number(text: str) -> float:
    try:
        return float(text.replace(",", "").replace("%", ""))
    except ValueError:
        return 0.0


def export_posts(rows: list) -> dict:
    """{post id: {type, impressions, reactions, posted}}"""
    head = {name.strip(): i for i, name in enumerate(rows[0])} if rows else {}
    missing = [c for c in ("Post URL", "Post type", "Impressions") if c not in head]
    if missing:
        raise ValueError(f"not a Post Performance export: no column {', '.join(missing)}")
    out = {}
    for row in rows[1:]:
        cell = lambda name: row[head[name]] if name in head and head[name] < len(row) else ""  # noqa: E731
        ids = re.findall(r"\d{19}", cell("Post URL"))
        if ids:
            # The id carries the moment the post was made, in milliseconds.
            when = datetime.fromtimestamp((int(ids[-1]) >> 22) / 1000, timezone.utc)
            out[ids[-1]] = {"type": cell("Post type"), "impressions": number(cell("Impressions")),
                            "reactions": number(cell("Reactions")), "posted": when}
    return out


def our_posts(work_dir: Path) -> dict:
    """{post id: {publication, day, slot, item, arm, topic, source, text}}"""
    out = {}
    for path in sorted((work_dir / "posted").glob("*/????-??-??.json")):
        pub, day = path.parent.name, path.stem
        try:
            record = json.loads(path.read_text(encoding="utf-8"))
            items = json.loads((work_dir / "issues" / pub / f"{day}.json")
                               .read_text(encoding="utf-8"))["items"]
        except (OSError, ValueError, KeyError) as e:
            print(f"WARNING: skipping {pub} {day}: {e}")
            continue
        for slot, entry in record.items():
            n = entry.get("item", int(slot))
            if entry.get("post_id") and 1 <= n <= len(items):
                it = items[n - 1]
                out[entry["post_id"].rsplit(":", 1)[-1]] = {
                    "publication": pub, "day": day, "slot": int(slot), "item": n,
                    "arm": entry.get("arm", ""), "topic": it.get("topic", ""),
                    "source": it.get("source", ""), "text": it.get("text", "")}
    return out


def compare(posts: list, chosen, seed: int = 0):
    """(n, median, median of the rest, ratio, p) for the posts `chosen` picks,
    over the days that have both kinds. None when no day does."""
    days = defaultdict(list)
    for p in posts:
        days[(p["publication"], p["day"])].append(p)
    groups, inside, outside = [], [], []
    for day in days.values():
        flags = [bool(chosen(p)) for p in day]
        if not (any(flags) and not all(flags)):
            continue
        logs = [math.log(max(p["impressions"], 1)) for p in day]
        mean = sum(logs) / len(logs)
        groups.append(([x - mean for x in logs], flags))
        for p, f in zip(day, flags):
            (inside if f else outside).append(p["impressions"])
    if not groups:
        return None

    def gap(labelled):
        a = [x for xs, fs in labelled for x, f in zip(xs, fs) if f]
        b = [x for xs, fs in labelled for x, f in zip(xs, fs) if not f]
        return sum(a) / len(a) - sum(b) / len(b)

    seen = gap(groups)
    rng = random.Random(seed)
    as_large = sum(abs(gap([(xs, rng.sample(fs, len(fs))) for xs, fs in groups])) >= abs(seen) - 1e-12
                   for _ in range(SHUFFLES))
    return (len(inside), median(inside), median(outside), math.exp(seen),
            (as_large + 1) / (SHUFFLES + 1))


def report(posts: list) -> list:
    lines = []

    def line(label, result):
        if result:
            n, med, rest, ratio, p = result
            lines.append(f"  {label:<26} n={n:<4} median {med:>5.0f} vs {rest:<5.0f} "
                         f"x{ratio:.2f}  p={p:.3f}")

    test = [p for p in posts if p["arm"]]
    if test:
        # A picture that was drawn but never rendered or uploaded says nothing
        # about pictures.
        kept = [p for p in test if (p["type"] == "Image") == (p["arm"] == "image")]
        lines.append(f"Picture test: {len(kept)} posts" + (
            f" ({len(test) - len(kept)} left out: the picture was missing)"
            if len(kept) < len(test) else ""))
        line("text only", compare(kept, lambda p: p["arm"] == "text"))
        lines.append("Slot against item (drawn apart during the test)")
        line("first slot", compare(test, lambda p: p["slot"] == 1))
        line("curator's first item", compare(test, lambda p: p["item"] == 1))
    lines.append(f"All {len(posts)} posts")
    line("first slot", compare(posts, lambda p: p["slot"] == 1))
    labelled = [p for p in posts if p["topic"]]
    for topic in sorted({p["topic"] for p in labelled}):
        line(f"topic: {topic}", compare(labelled, lambda p, t=topic: p["topic"] == t))
    return lines


def main(args) -> int:
    args = list(args)

    def take(flag):
        if flag not in args:
            return None
        i = args.index(flag)
        if i + 1 >= len(args):
            raise SystemExit(f"ERROR: {flag} needs a value")
        value = args[i + 1]
        del args[i:i + 2]
        return value

    explicit_dir, out = take("--dir"), take("--csv")
    first, last = take("--from") or "0000", take("--to") or "9999"
    if len(args) != 1:
        print("Usage: python3 linkedin_report.py EXPORT.xlsx [--dir PATH] "
              "[--from DATE] [--to DATE] [--csv OUT.csv]")
        return 1
    try:
        exported = export_posts(read_xlsx(Path(args[0])))
    except (OSError, ValueError, zipfile.BadZipFile, ElementTree.ParseError) as e:
        print(f"ERROR: {args[0]}: {e}")
        return 1
    ours = our_posts(issue_dir(explicit_dir))
    joined = [{**exported[i], **ours[i], "id": i} for i in exported if i in ours]
    in_range = [p for p in joined if first <= p["day"] <= last]
    print(f"{len(exported)} posts in the export, {len(joined)} matched to a posted record, "
          f"{len(in_range)} in range")
    if not in_range:
        return 1
    if out:
        with open(out, "w", newline="", encoding="utf-8-sig") as f:
            w = csv.DictWriter(f, fieldnames=sorted(in_range[0]))
            w.writeheader()
            w.writerows(in_range)
        print(f"wrote {out}")
    newest = max(p["posted"] for p in exported.values())
    settled = [p for p in in_range
               if (newest - p["posted"]).total_seconds() >= SETTLE_HOURS * 3600]
    print(f"{len(in_range) - len(settled)} left out as too recent\n")
    print("\n".join(report(settled)) if settled else "Nothing old enough to compare yet.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
