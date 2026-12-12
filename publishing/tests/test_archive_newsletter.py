"""archive_newsletter.py: last month's issues and images out of the working dir.

The property that matters: nothing is deleted that is not, verifiably, in the
archive. And nothing recent is touched — the harvest dedups against recent
issues, the Sunday carousel reads the week's, post_tweet reads today's.
"""

import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent.parent / "archive_newsletter.py"
TODAY = "2026-12-13"


def run(d, *extra):
    return subprocess.run([sys.executable, str(SCRIPT), "--dir", str(d), "--today", TODAY, *extra],
                          capture_output=True, text=True, timeout=60)


def make(root):
    d = Path(root)
    files = {
        # old (October): archived
        "harvest_ai-pulse_2026-10-20.json": "h",
        "image_prompts_ai-pulse-es_2026-10-21.json": "p",
        "image_prompts_2026-10-20.json": "p",
        "newsletter_2026-10-20.html": "<html>",
        "X_posts_2026-10-20.txt": "x",
        "issues/ai-pulse/2026-10-20.json": "{}",
        "runs/ai-pulse/2026-10-20.json": "{}",
        "posted/ai-pulse/2026-10-20.json": "{}",
        "carousels/ai-pulse/2026-10-25.pdf": "pdf",
        "images/ai-pulse/2026-10-20/1.png": "png1",
        "images/ai-pulse/2026-10-20/2.png": "png2",
        "images/ai-pulse/2026-10-13.zip": "zip",
        # a September one, to a different month's archive
        "issues/ai-pulse-es/2026-09-30.json": "{}",
        # recent (December): kept
        "harvest_ai-pulse_2026-12-11.json": "h",
        "issues/ai-pulse/2026-12-11.json": "{}",
        "images/ai-pulse/2026-12-11/1.png": "png",
        # no date, or not ours: never touched
        "newsletter_template.html": "t",
        "newsletter_log.txt": "log",
        "subscribers.txt": "a@b",
        "issues/ai-pulse/feed.json": "{}",
        "post_log.txt": "log",
    }
    for rel, body in files.items():
        p = d / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(body)
    return d


def members(tar_path):
    with tarfile.open(tar_path) as t:
        return {m.name for m in t.getmembers() if m.isfile()}


class Archives(unittest.TestCase):
    def test_old_things_move_into_monthly_archives(self):
        with tempfile.TemporaryDirectory() as tmp:
            d = make(tmp)
            p = run(d)
            self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
            oct_ = members(d / "archive" / "2026-10.tar")
            sep = members(d / "archive" / "2026-09.tar")
            self.assertIn("images/ai-pulse/2026-10-20/1.png", oct_)
            self.assertIn("images/ai-pulse/2026-10-20/2.png", oct_)
            self.assertIn("images/ai-pulse/2026-10-13.zip", oct_)
            self.assertIn("newsletter_2026-10-20.html", oct_)
            self.assertIn("image_prompts_ai-pulse-es_2026-10-21.json", oct_)
            self.assertIn("carousels/ai-pulse/2026-10-25.pdf", oct_)
            self.assertEqual(sep, {"issues/ai-pulse-es/2026-09-30.json"})
            self.assertFalse((d / "images/ai-pulse/2026-10-20").exists())
            self.assertFalse((d / "X_posts_2026-10-20.txt").exists())
            self.assertFalse((d / "runs/ai-pulse/2026-10-20.json").exists())
            # the bytes survive
            with tarfile.open(d / "archive" / "2026-10.tar") as t:
                self.assertEqual(t.extractfile("images/ai-pulse/2026-10-20/2.png").read(), b"png2")

    def test_recent_and_undated_files_stay(self):
        with tempfile.TemporaryDirectory() as tmp:
            d = make(tmp)
            run(d)
            for rel in ["harvest_ai-pulse_2026-12-11.json", "issues/ai-pulse/2026-12-11.json",
                        "images/ai-pulse/2026-12-11/1.png", "newsletter_template.html",
                        "newsletter_log.txt", "subscribers.txt", "issues/ai-pulse/feed.json",
                        "post_log.txt"]:
                self.assertTrue((d / rel).exists(), rel)

    def test_keep_days_is_the_cutoff(self):
        with tempfile.TemporaryDirectory() as tmp:
            d = make(tmp)
            # 2026-12-13 minus 60 days = 2026-10-14: the 13th goes, the 20th stays
            p = run(d, "--keep-days", "60")
            self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
            self.assertFalse((d / "images/ai-pulse/2026-10-13.zip").exists())
            self.assertTrue((d / "issues/ai-pulse/2026-10-20.json").exists())

    def test_dry_run_touches_nothing(self):
        with tempfile.TemporaryDirectory() as tmp:
            d = make(tmp)
            p = run(d, "--dry-run")
            self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
            self.assertIn("images/ai-pulse/2026-10-20", p.stdout)
            self.assertFalse((d / "archive").exists())
            self.assertTrue((d / "images/ai-pulse/2026-10-20/1.png").exists())

    def test_a_second_week_appends_to_the_same_month(self):
        with tempfile.TemporaryDirectory() as tmp:
            d = make(tmp)
            run(d)
            late = d / "issues/ai-pulse/2026-10-31.json"
            late.write_text("{}")
            p = run(d)
            self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
            got = members(d / "archive" / "2026-10.tar")
            self.assertIn("issues/ai-pulse/2026-10-31.json", got)
            self.assertIn("issues/ai-pulse/2026-10-20.json", got)
            self.assertFalse(late.exists())

    def test_a_rerun_after_an_interrupted_one_does_not_duplicate(self):
        # Interrupted between "added to the tar" and "deleted": the next run
        # finds it already archived, with the same size, and only deletes it.
        with tempfile.TemporaryDirectory() as tmp:
            d = make(tmp)
            run(d)
            back = d / "issues/ai-pulse/2026-10-20.json"
            back.write_text("{}")
            p = run(d)
            self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
            with tarfile.open(d / "archive" / "2026-10.tar") as t:
                names = [m.name for m in t.getmembers()]
            self.assertEqual(names.count("issues/ai-pulse/2026-10-20.json"), 1)
            self.assertFalse(back.exists())

    def test_a_different_file_under_an_archived_name_is_kept(self):
        # Same name, different size: not the same file. Keep it and say so,
        # rather than delete something that is not in the archive.
        with tempfile.TemporaryDirectory() as tmp:
            d = make(tmp)
            run(d)
            back = d / "issues/ai-pulse/2026-10-20.json"
            back.write_text('{"rewritten": true}')
            p = run(d)
            self.assertNotEqual(p.returncode, 0)
            self.assertTrue(back.exists())
            self.assertIn("2026-10-20.json", p.stdout + p.stderr)

    def test_nothing_to_do(self):
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / "issues/ai-pulse").mkdir(parents=True)
            p = run(d)
            self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
            self.assertFalse((d / "archive").exists())


if __name__ == "__main__":
    unittest.main()
