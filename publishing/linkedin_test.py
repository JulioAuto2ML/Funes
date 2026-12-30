"""
linkedin_test.py — the picture test: does the illustration help a post?

On 2026-12-05 no image was rendered, and that day's text-only posts were seen
1.7 times as often as the days before. One day proves nothing, so for two weeks
post_tweet.py lets a coin decide:

  which item goes in which slot   the curator's lead always went out first, so
                                  "the first slot does worst" could not be told
                                  from "the lead does worst";
  picture or text only            half of each issue's items get each.

Both are drawn per publication and day, so a good news day, a language or an
edition weighs the same on both sides. publishing/linkedin_report.py reads the
result out of a LinkedIn export.

The draw is made once, before the day's first post, and kept in
posted/<publication>/<date>.plan.json: an issue rewritten during the day must
not move an item into a slot that has yet to post it a second time. Outside the
window, slot N is item N with its picture, as always.
"""

import json
import os
import random
from datetime import date
from pathlib import Path

# Mon 4 to Sat 16 January 2027: twelve issues, about a hundred posts. With
# December's spread, 51 posts a side is what a 1.5x difference takes (80% power).
START, END = date(2027, 1, 4), date(2027, 1, 16)

IMAGE, TEXT = "image", "text"


def active(day: date) -> bool:
    return START <= day <= END


def draw(publication: str, day: date, items: int) -> dict:
    """{slot: {"item": n, "arm": "image"|"text"}} — every item once."""
    rng = random.Random(f"{publication}:{day.isoformat()}")
    order = list(range(1, items + 1))
    rng.shuffle(order)
    # An odd issue has one more on a side; which side is drawn too.
    arms = [IMAGE, TEXT] * (items // 2) + ([rng.choice([IMAGE, TEXT])] if items % 2 else [])
    rng.shuffle(arms)
    return {str(i + 1): {"item": item, "arm": arm}
            for i, (item, arm) in enumerate(zip(order, arms))}


def plan_path(work_dir: Path, publication: str, day: date) -> Path:
    return work_dir / "posted" / publication / f"{day.isoformat()}.plan.json"


def load_plan(work_dir: Path, publication: str, day: date) -> dict:
    """The day's plan, {} when there is none. A corrupt one raises: guessing
    would post an item twice."""
    path = plan_path(work_dir, publication, day)
    if not path.exists():
        return {}
    try:
        plan = json.loads(path.read_text(encoding="utf-8"))
        if not all(isinstance(v["item"], int) and v["arm"] in (IMAGE, TEXT)
                   for v in plan.values()):
            raise ValueError("not a plan")
        return plan
    except (ValueError, KeyError, TypeError, AttributeError, OSError) as e:
        raise RuntimeError(f"cannot read the day's plan {path}: {e} — refusing to "
                           "guess which item belongs in this slot.")


def assignment(work_dir: Path, publication: str, day: date, slot: int, items: int,
               posted: dict, save: bool = True) -> tuple:
    """(item, arm) for `slot`; arm is None when no test applies. `posted` is the
    day's record: a day that already began without a plan stays without one."""
    plan = load_plan(work_dir, publication, day)
    if not plan:
        if not active(day) or posted:
            return slot, None
        plan = draw(publication, day, items)
        if save:
            path = plan_path(work_dir, publication, day)
            path.parent.mkdir(parents=True, exist_ok=True)
            tmp = path.with_suffix(".tmp")
            tmp.write_text(json.dumps(plan, indent=1), encoding="utf-8")
            os.replace(tmp, path)
    if str(slot) in plan:
        return plan[str(slot)]["item"], plan[str(slot)]["arm"]
    # The issue grew after the draw: the slots past it take what is left over.
    rest = sorted(set(range(1, items + 1)) - {v["item"] for v in plan.values()})
    at = slot - len(plan) - 1
    return (rest[at] if 0 <= at < len(rest) else items + 1), None
