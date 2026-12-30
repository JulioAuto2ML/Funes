"""The picture test (linkedin_test.py), what post_tweet.py does with it, and the
report that reads its result."""

import io
import json
import unittest
import zipfile
from contextlib import redirect_stdout
from datetime import date
from pathlib import Path
from tempfile import TemporaryDirectory

import linkedin_report as lr
import linkedin_test as lt
import post_tweet as pt
from tests.test_post_tweet import PNG, FakeRequests, Fixture

DAY = lt.START
ITEMS = 9


def issue(n=ITEMS, day=DAY):
    return {"publication": "ai-pulse", "date": day.isoformat(), "items": [
        {"n": i, "emoji": "🤖", "text": f"story number {i}.", "headline": f"h{i}",
         "url": f"https://example.com/{i}"} for i in range(1, n + 1)]}


class TheDraw(unittest.TestCase):
    def test_every_item_once_and_half_of_them_with_a_picture(self):
        for n in range(1, 11):
            plan = lt.draw("ai-pulse", DAY, n)
            self.assertEqual(sorted(plan, key=int), [str(i) for i in range(1, n + 1)])
            self.assertEqual(sorted(v["item"] for v in plan.values()), list(range(1, n + 1)))
            pictures = sum(v["arm"] == lt.IMAGE for v in plan.values())
            self.assertIn(pictures, (n // 2, n - n // 2))

    def test_days_and_editions_draw_apart(self):
        self.assertNotEqual(lt.draw("ai-pulse", DAY, 9), lt.draw("ai-pulse-es", DAY, 9))
        self.assertNotEqual(lt.draw("ai-pulse", DAY, 9), lt.draw("ai-pulse", lt.END, 9))

    def test_outside_the_window_a_slot_is_its_item(self):
        with TemporaryDirectory() as tmp:
            for day in (date(2026, 7, 30), date(2027, 1, 18)):
                self.assertEqual(lt.assignment(Path(tmp), "ai-pulse", day, 4, 9, {}), (4, None))
            self.assertEqual(list(Path(tmp).iterdir()), [])

    def test_the_first_draw_stands_when_the_issue_changes(self):
        with TemporaryDirectory() as tmp:
            d = Path(tmp)
            first = [lt.assignment(d, "ai-pulse", DAY, s, 9, {})[0] for s in range(1, 10)]
            again = [lt.assignment(d, "ai-pulse", DAY, s, 11, {"1": {}})[0] for s in range(1, 12)]
            self.assertEqual(again[:9], first)
            self.assertEqual(again[9:], [10, 11])

    def test_a_day_already_begun_is_left_alone(self):
        # Deployed at noon: slot 1 already posted item 1.
        with TemporaryDirectory() as tmp:
            self.assertEqual(
                lt.assignment(Path(tmp), "ai-pulse", DAY, 2, 9, {"1": {"post_id": "a"}}), (2, None))

    def test_a_corrupt_plan_is_an_error(self):
        with TemporaryDirectory() as tmp:
            path = lt.plan_path(Path(tmp), "ai-pulse", DAY)
            path.parent.mkdir(parents=True)
            for bad in ("{nope", '{"1": {"item": "2", "arm": "image"}}', "[1]"):
                path.write_text(bad)
                with self.assertRaises(RuntimeError):
                    lt.assignment(Path(tmp), "ai-pulse", DAY, 1, 9, {})


class ADayOfTheTest(unittest.TestCase):
    def setUp(self):
        self.tmp = TemporaryDirectory()
        self.f = Fixture(self.tmp.name, issue=issue())
        (self.f.dir / ".env").write_text("LI_ACCESS_TOKEN=tok\n")
        images = self.f.dir / "images" / "ai-pulse" / DAY.isoformat()
        images.mkdir(parents=True)
        for i in range(1, ITEMS + 1):
            (images / f"{i}.png").write_bytes(PNG + str(i).encode())
        self.real = pt.requests
        self._delays, pt.COMMENT_RETRY_DELAYS = pt.COMMENT_RETRY_DELAYS, (0, 0)

    def tearDown(self):
        pt.requests, pt.COMMENT_RETRY_DELAYS = self.real, self._delays
        self.tmp.cleanup()

    def run_slot(self, slot, fake, *extra):
        pt.requests = fake
        with redirect_stdout(io.StringIO()):
            return pt.main_with_args([str(slot), "--dir", str(self.f.dir),
                                      "--date", DAY.isoformat(), *extra])

    def test_each_slot_posts_its_item_with_that_items_link_and_picture(self):
        seen = set()
        for slot in range(1, ITEMS + 1):
            fake = FakeRequests()
            self.assertEqual(self.run_slot(slot, fake), 0)
            entry = pt.load_posted(self.f.dir, "ai-pulse", DAY)[str(slot)]
            n = entry["item"]
            seen.add(n)
            content = fake.posted_payload()["specificContent"]["com.linkedin.ugc.ShareContent"]
            self.assertIn(f"story number {n}.", content["shareCommentary"]["text"])
            self.assertEqual(fake.comment_calls()[0][2]["message"]["text"], f"https://example.com/{n}")
            puts = [c[2] for c in fake.calls if c[0] == "PUT"]
            self.assertEqual(puts, [PNG + str(n).encode()] if entry["arm"] == "image" else [])
            self.assertEqual(entry["image"], entry["arm"] == "image")
        self.assertEqual(seen, set(range(1, ITEMS + 1)))

    def test_a_comment_owed_by_an_earlier_slot_gets_its_items_link(self):
        self.assertEqual(self.run_slot(1, FakeRequests(comment_statuses=(403,))),
                         pt.EXIT_COMMENT_FAILED)
        n = pt.load_posted(self.f.dir, "ai-pulse", DAY)["1"]["item"]
        fake = FakeRequests()
        self.run_slot(2, fake)
        self.assertEqual(fake.comment_calls()[0][2]["message"]["text"], f"https://example.com/{n}")

    def test_a_dry_run_draws_nothing_for_good(self):
        self.assertEqual(self.run_slot(1, FakeRequests(), "--dry-run"), 0)
        self.assertFalse(lt.plan_path(self.f.dir, "ai-pulse", DAY).exists())


def post(day, impressions, arm, slot=1, item=1, kind=None, topic=""):
    return {"publication": "p", "day": day, "impressions": impressions, "arm": arm, "slot": slot,
            "item": item, "type": kind or ("Image" if arm == "image" else "Text"), "topic": topic}


class TheReport(unittest.TestCase):
    def test_compares_within_the_day(self):
        # Text is seen twice as often on every day, though the good day's
        # pictures beat the bad day's text.
        posts = []
        for d in range(6):
            scale = 10 if d % 2 else 1000
            posts += [post(str(d), scale, "image")] * 4 + [post(str(d), 2 * scale, "text")] * 4
        n, _, _, ratio, p = lr.compare(posts, lambda x: x["arm"] == "text")
        self.assertEqual(n, 24)
        self.assertAlmostEqual(ratio, 2.0)
        self.assertLess(p, 0.01)

    def test_no_difference_is_not_significant(self):
        posts = [post("1", 10 + i, "text" if i % 2 else "image") for i in range(10)]
        self.assertGreater(lr.compare(posts, lambda x: x["arm"] == "text")[4], 0.2)
        self.assertIsNone(lr.compare(posts, lambda x: False))

    def test_a_picture_that_never_was_is_left_out(self):
        posts = [post("1", 10, "image"), post("1", 20, "text"),
                 post("1", 30, "image", kind="Text")]
        self.assertIn("2 posts (1 left out", lr.report(posts)[0])

    def test_reads_an_export_and_joins_it(self):
        with TemporaryDirectory() as tmp:
            d = Path(tmp)
            Fixture(tmp, issue=issue())
            pid = "7544069812797374464"
            pt.save_posted(d, "ai-pulse", DAY, {"3": {"post_id": f"urn:li:share:{pid}", "item": 5,
                                                      "arm": "text"}})
            lt.plan_path(d, "ai-pulse", DAY).write_text("{}")       # not a posted record
            ns = 'xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"'
            with zipfile.ZipFile(d / "x.xlsx", "w") as z:
                z.writestr("xl/sharedStrings.xml", f"<sst {ns}><si><t>Post URL</t></si></sst>")
                z.writestr("xl/worksheets/sheet1.xml", f"""<worksheet {ns}><sheetData>
                  <row><c r="A1" t="s"><v>0</v></c><c r="B1" t="inlineStr"><is><t>Post type</t></is></c>
                       <c r="D1" t="inlineStr"><is><t>Impressions</t></is></c></row>
                  <row><c r="A2" t="inlineStr"><is><t>https://l/posts/a-share-{pid}-x</t></is></c>
                       <c r="B2" t="inlineStr"><is><t>Text</t></is></c>
                       <c r="D2" t="inlineStr"><is><t>1,234</t></is></c></row>
                  </sheetData></worksheet>""")
            exported = lr.export_posts(lr.read_xlsx(d / "x.xlsx"))
            self.assertEqual(exported[pid]["impressions"], 1234)
            ours = lr.our_posts(d)
            self.assertEqual((ours[pid]["slot"], ours[pid]["item"], ours[pid]["text"]),
                             (3, 5, "story number 5."))

    def test_another_spreadsheet_is_refused(self):
        with self.assertRaises(ValueError):
            lr.export_posts([["Name", "Age"]])


if __name__ == "__main__":
    unittest.main()
