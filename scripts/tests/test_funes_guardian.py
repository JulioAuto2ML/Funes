"""funes_guardian.py — snapshots, undo, commit-confirmed (self-healing H1).

The guardian is what undoes a change when the thing that made it — Funes, or
a deploy — is the thing that broke, so what it restores is checked for real
against a temporary checkout: files back byte for byte, files the change
created removed, a directory restored whole. Health, systemctl, git and
WhatsApp are injected.
"""

import json
import sqlite3
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import funes_guardian as fg  # noqa: E402


class Fake:
    """What the guardian reaches outside its own state directory."""

    def __init__(self):
        self.now = 1_000_000.0
        self.up = True
        self.commands = []
        self.sent = []
        self.git_head = "aaa111"
        self.dirty = ""

    def run(self, argv, cwd=None, timeout=None):
        self.commands.append(argv)
        if argv[:3] == ["git", "rev-parse", "HEAD"]:
            return 0, self.git_head + "\n"
        if argv[:3] == ["git", "status", "--porcelain"]:
            return 0, self.dirty
        return 0, ""


class GuardianTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        (self.root / "agents").mkdir()
        (self.root / "agents" / "researcher.yaml").write_text("name: researcher\nmax_steps: 8\n")
        (self.root / "config").mkdir()
        (self.root / "data").mkdir()
        self.fake = Fake()
        self.g = self.guardian()

    def tearDown(self):
        self.tmp.cleanup()

    def guardian(self):
        f = self.fake
        return fg.Guardian(self.root, run=f.run, now=lambda: f.now,
                           funes_up=lambda: f.up,
                           send=lambda jid, text: f.sent.append((jid, text)) or True,
                           admin_jids=lambda: ["111@lid"])

    # ── snapshot and undo ─────────────────────────────────────────────────────

    def test_undo_restores_an_edited_file(self):
        n = self.g.begin("create_agent researcher", "funes:create_agent",
                         ["agents/researcher.yaml"], restart=["funes"])
        (self.root / "agents" / "researcher.yaml").write_text("name: researcher\nmax_steps: 64\n")
        self.g.applied(n, confirm_after=600)
        ok, msg = self.g.undo(n, by="julio")
        self.assertTrue(ok, msg)
        self.assertEqual((self.root / "agents" / "researcher.yaml").read_text(),
                         "name: researcher\nmax_steps: 8\n")
        self.assertEqual(self.g.load(n)["state"], "undone")
        # The unit that reads the file is restarted, after a delay (it may be
        # the process that asked).
        self.assertTrue(any("funes" in " ".join(c) and "restart" in c for c in self.fake.commands))

    def test_undo_removes_a_file_the_change_created(self):
        n = self.g.begin("create_agent shiny", "funes:create_agent", ["agents/shiny.yaml"])
        (self.root / "agents" / "shiny.yaml").write_text("name: shiny\n")
        self.g.applied(n)
        self.assertTrue(self.g.undo(n)[0])
        self.assertFalse((self.root / "agents" / "shiny.yaml").exists())

    def test_undo_restores_a_directory_whole(self):
        n = self.g.begin("rewrite agents", "cli", ["agents"])
        (self.root / "agents" / "researcher.yaml").unlink()
        (self.root / "agents" / "extra.yaml").write_text("x")
        self.g.applied(n)
        self.assertTrue(self.g.undo(n)[0])
        self.assertTrue((self.root / "agents" / "researcher.yaml").exists())
        self.assertFalse((self.root / "agents" / "extra.yaml").exists())

    def test_undo_twice_is_a_clear_no(self):
        n = self.g.begin("x", "cli", ["agents/researcher.yaml"])
        self.g.applied(n)
        self.assertTrue(self.g.undo(n)[0])
        ok, msg = self.g.undo(n)
        self.assertFalse(ok)
        self.assertIn("ya estaba deshecho", msg)
        self.assertFalse(self.g.undo(999)[0])

    def test_paths_outside_the_checkout_and_its_own_state_are_refused(self):
        for bad in ["/etc/passwd", "../outside", "data/guardian/txns", "agents/../../x"]:
            with self.assertRaises(fg.GuardianError, msg=bad):
                self.g.begin("x", "cli", [bad])

    # ── commit-confirmed ──────────────────────────────────────────────────────

    def test_a_healthy_change_is_confirmed_after_its_window(self):
        n = self.g.begin("x", "funes:create_agent", ["agents/researcher.yaml"])
        self.g.applied(n, confirm_after=600)
        self.fake.now += 300
        self.g.watch()
        self.assertEqual(self.g.load(n)["state"], "applied")
        self.fake.now += 400
        self.g.watch()
        self.assertEqual(self.g.load(n)["state"], "confirmed")
        # Confirmed is final: undo still works on request, the watch leaves it.
        self.fake.up = False
        self.fake.now += 600
        self.g.watch()
        self.assertEqual(self.g.load(n)["state"], "confirmed")

    def test_a_change_that_breaks_funes_is_undone_by_itself(self):
        n = self.g.begin("x", "funes:create_agent", ["agents/researcher.yaml"], restart=["funes"])
        (self.root / "agents" / "researcher.yaml").write_text("{{ not yaml")
        self.g.applied(n, confirm_after=600)
        self.fake.up = False
        self.fake.now += 60
        self.g.watch()              # one failed check is not enough
        self.assertEqual(self.g.load(n)["state"], "applied")
        self.fake.now += 60
        self.g.watch()
        t = self.g.load(n)
        self.assertEqual(t["state"], "undone")
        self.assertIn("Funes", t["undo_reason"])
        self.assertIn("max_steps: 8", (self.root / "agents" / "researcher.yaml").read_text())
        self.assertTrue(any("Deshice" in text for _, text in self.fake.sent))

    def test_a_new_incident_after_the_change_counts_as_broken(self):
        db = self.root / "data" / "memory.db"
        con = sqlite3.connect(db)
        con.execute("CREATE TABLE incidents (id INTEGER PRIMARY KEY, key TEXT, summary TEXT, "
                    "opened_at INTEGER, resolved_at INTEGER)")
        con.commit()
        n = self.g.begin("x", "deploy", ["agents/researcher.yaml"])
        self.g.applied(n, confirm_after=600)
        con.execute("INSERT INTO incidents(key, summary, opened_at, resolved_at) VALUES(?,?,?,0)",
                    ("probe_services:llm", "llama-server does not answer", int(self.fake.now) + 30))
        con.commit()
        con.close()
        for _ in range(2):
            self.fake.now += 60
            self.g.watch()
        t = self.g.load(n)
        self.assertEqual(t["state"], "undone")
        self.assertIn("llama-server", t["undo_reason"])

    # 2026-11-14: the 7.20.0 deploy was undone because the TV job — which
    # runs every minute and fails whenever the TV does not answer — failed in
    # the window. It had failed the same way an hour before the deploy. A key
    # with incidents before the change is the system's weather, not the change.
    def test_an_incident_that_also_happened_before_the_change_is_not_the_change(self):
        db = self.root / "data" / "memory.db"
        con = sqlite3.connect(db)
        con.execute("CREATE TABLE incidents (id INTEGER PRIMARY KEY, key TEXT, summary TEXT, "
                    "opened_at INTEGER, resolved_at INTEGER)")
        con.execute("INSERT INTO incidents(key, summary, opened_at, resolved_at) VALUES(?,?,?,?)",
                    ("jobs:5", "arte y clima failed", int(self.fake.now) - 3600, int(self.fake.now) - 3000))
        con.commit()
        n = self.g.begin("deploy", "deploy", ["agents/researcher.yaml"])
        self.g.applied(n, confirm_after=600)
        con.execute("INSERT INTO incidents(key, summary, opened_at, resolved_at) VALUES(?,?,?,0)",
                    ("jobs:5", "arte y clima failed", int(self.fake.now) + 30))
        con.commit()
        con.close()
        for _ in range(11):
            self.fake.now += 60
            self.g.watch()
        self.assertEqual(self.g.load(n)["state"], "confirmed")

    def test_a_begun_change_never_applied_is_abandoned_not_undone(self):
        n = self.g.begin("x", "funes:create_agent", ["agents/researcher.yaml"])
        (self.root / "agents" / "researcher.yaml").write_text("changed")
        self.fake.now += 2 * 3600
        self.g.watch()
        self.assertEqual(self.g.load(n)["state"], "abandoned")
        self.assertEqual((self.root / "agents" / "researcher.yaml").read_text(), "changed")

    def test_funes_changes_are_announced_with_their_number(self):
        n = self.g.begin("create_agent researcher", "funes:create_agent", ["agents/researcher.yaml"])
        self.g.applied(n)
        self.assertEqual(len(self.fake.sent), 1)
        self.assertIn(f"deshacer {n}", self.fake.sent[0][1])

    # ── deploy ────────────────────────────────────────────────────────────────

    def test_deploy_refuses_a_dirty_checkout(self):
        self.fake.dirty = " M src/core/agent.cpp\n"
        with self.assertRaises(fg.GuardianError):
            self.g.deploy()

    def test_undoing_a_deploy_resets_git_and_restores_the_binary(self):
        (self.root / "bin").mkdir()
        (self.root / "bin" / "funes").write_bytes(b"old binary")
        self.fake.git_head = "aaa111"

        def run(argv, cwd=None, timeout=None):
            if argv[:2] == ["git", "pull"]:
                self.fake.git_head = "bbb222"
            if argv[:2] == ["cmake", "--build"]:
                (self.root / "bin" / "funes").write_bytes(b"new binary")
            return Fake.run(self.fake, argv, cwd, timeout)
        self.fake.run = run
        g = self.guardian()
        n = g.deploy(confirm_after=600)
        self.assertEqual(g.load(n)["state"], "applied")
        self.assertEqual(g.load(n)["git_head"], "aaa111")
        self.assertTrue(g.undo(n)[0])
        self.assertEqual((self.root / "bin" / "funes").read_bytes(), b"old binary")
        self.assertIn(["git", "reset", "--hard", "aaa111"], self.fake.commands)

    # ── 7.32.2: an undo that would throw away a newer deploy ────────────────

    def deployer(self, heads):
        """A guardian whose `git pull` moves HEAD through `heads`."""
        (self.root / "bin").mkdir(exist_ok=True)
        (self.root / "bin" / "funes").write_bytes(b"binary 0")
        it = iter(heads)

        def run(argv, cwd=None, timeout=None):
            if argv[:2] == ["git", "pull"]:
                self.fake.git_head = next(it)
            if argv[:2] == ["cmake", "--build"]:
                (self.root / "bin" / "funes").write_bytes(self.fake.git_head.encode())
            return Fake.run(self.fake, argv, cwd, timeout)
        self.fake.run = run
        return self.guardian()

    def resets(self):
        return [c for c in self.fake.commands if c[:3] == ["git", "reset", "--hard"]]

    def test_undoing_a_deploy_with_a_newer_one_live_is_refused(self):
        g = self.deployer(["bbb222", "ccc333"])
        a = g.deploy()
        b = g.deploy()
        self.assertEqual(g.load(a)["new_head"], "bbb222")
        ok, msg = g.undo(a, by="julio")
        self.assertFalse(ok)
        self.assertIn(f"#{b}", msg)
        self.assertEqual(g.load(a)["state"], "applied")
        self.assertEqual(self.resets(), [])
        self.assertEqual((self.root / "bin" / "funes").read_bytes(), b"ccc333")
        # Undoing the newest first is fine, and then the older one is too.
        self.assertTrue(g.undo(b)[0])
        self.fake.git_head = "bbb222"          # what the reset did
        self.assertTrue(g.undo(a)[0])

    def test_undoing_a_deploy_after_head_moved_is_refused_unless_forced(self):
        g = self.deployer(["bbb222"])
        a = g.deploy()
        self.fake.git_head = "ddd444"          # someone pulled by hand
        ok, msg = g.undo(a, by="julio")
        self.assertFalse(ok)
        self.assertIn("ddd444"[:7], msg)
        self.assertEqual(self.resets(), [])
        ok, msg = g.undo(a, by="julio", force=True)
        self.assertTrue(ok, msg)
        self.assertIn(["git", "reset", "--hard", "aaa111"], self.resets())

    def test_a_deploy_recorded_before_new_head_is_checked_by_its_reason(self):
        g = self.deployer(["bbb222"])
        a = g.deploy()
        t = g.load(a)
        del t["new_head"]                      # a 7.32.1 record: "deploy aaa111→bbb222"
        g.save(t)
        self.fake.git_head = "eee555"
        self.assertFalse(g.undo(a)[0])
        self.fake.git_head = "bbb2229999"
        self.assertTrue(g.undo(a)[0])

    def test_deshacer_over_whatsapp_never_forces(self):
        g = self.deployer(["bbb222", "ccc333"])
        a = g.deploy()
        g.deploy()
        store = self.root / "messages.db"
        con = sqlite3.connect(store)
        con.execute("CREATE TABLE messages (id TEXT, chat_jid TEXT, content TEXT, timestamp TIMESTAMP, "
                    "is_from_me BOOLEAN)")
        con.execute("INSERT INTO messages VALUES ('m0', '111@lid', 'hola', '2099-01-01 09:00:00-03:00', 0)")
        con.commit()
        g.poll_whatsapp(store)                 # first run starts from now
        con.execute("INSERT INTO messages VALUES ('m1', '111@lid', ?, '2099-01-01 10:00:00-03:00', 0)",
                    (f"deshacer {a}",))
        con.commit()
        con.close()
        g.poll_whatsapp(store)
        self.assertEqual(g.load(a)["state"], "applied")
        reply = [t for j, t in self.fake.sent if j == "111@lid" and "No deshice" in t]
        self.assertEqual(len(reply), 1)
        self.assertEqual(self.resets(), [])

    def test_the_watch_does_not_overwrite_an_undo_made_meanwhile(self):
        n = self.g.begin("x", "funes:create_agent", ["agents/researcher.yaml"])
        self.g.applied(n, confirm_after=600)
        other = self.guardian()                # another process: "deshacer N"

        def health(t):
            other.undo(n, by="julio")
            return "Funes no responde"
        self.g.health = health
        self.fake.now += 60
        self.g.watch()
        self.assertEqual(self.g.load(n)["state"], "undone")
        self.assertEqual(self.g.load(n)["undone_by"], "julio")

    def test_a_bad_snapshot_member_is_refused_before_anything_is_deleted(self):
        import tarfile
        target = self.root / "agents" / "researcher.yaml"
        n = self.g.begin("x", "cli", ["agents/researcher.yaml"])
        target.write_text("changed")
        self.g.applied(n)
        # A snapshot holding a link where the file was (tampered, or a bug).
        snap = self.g.snaps / f"{n}.tar"
        snap.unlink()
        with tarfile.open(snap, "w") as tar:
            m = tarfile.TarInfo("agents/researcher.yaml")
            m.type = tarfile.SYMTYPE
            m.linkname = "/etc/passwd"
            tar.addfile(m)
        ok, msg = self.g.undo(n)
        self.assertFalse(ok)
        self.assertIn("refusing member", msg)
        self.assertEqual(target.read_text(), "changed")    # not deleted first

    # ── 7.32.2: the database is copied, never rolled back ────────────────────

    def make_db(self, rows):
        con = sqlite3.connect(self.root / "data" / "memory.db")
        con.execute("CREATE TABLE IF NOT EXISTS memories (id INTEGER PRIMARY KEY, text TEXT)")
        con.executemany("INSERT INTO memories(text) VALUES(?)", [(r,) for r in rows])
        con.commit()
        con.close()

    def test_a_deploy_backs_up_the_database_and_undo_says_where(self):
        self.make_db(["before"])
        g = self.deployer(["bbb222"])
        n = g.deploy()
        snap = g.db_snapshot(n)
        self.assertTrue(snap.exists())
        con = sqlite3.connect(snap)
        self.assertEqual(con.execute("SELECT text FROM memories").fetchall(), [("before",)])
        con.close()
        self.make_db(["after"])                # written by the new version
        ok, msg = g.undo(n)
        self.assertTrue(ok, msg)
        self.assertIn("base de datos", msg)
        self.assertIn(str(snap), msg)
        con = sqlite3.connect(self.root / "data" / "memory.db")
        self.assertEqual(len(con.execute("SELECT * FROM memories").fetchall()), 2)   # not restored
        con.close()

    def test_only_the_last_few_database_copies_are_kept(self):
        self.make_db(["x"])
        g = self.deployer(["b1", "b2", "b3", "b4"])
        ids = [g.deploy() for _ in range(4)]
        kept = [n for n in ids if g.db_snapshot(n).exists()]
        self.assertEqual(kept, ids[-fg.KEEP_DB_SNAPSHOTS:])
        # The undo of one whose copy was pruned says so.
        for n in reversed(ids[1:]):
            self.fake.git_head = g.load(n)["new_head"]
            self.assertTrue(g.undo(n)[0])
        self.fake.git_head = "b1"
        ok, msg = g.undo(ids[0])
        self.assertTrue(ok, msg)
        self.assertIn("no se volvió atrás", msg)

    def test_deploy_with_nothing_new_is_not_a_change(self):
        self.make_db(["x"])
        n = self.g.deploy()
        self.assertIsNone(n)
        self.assertEqual(list(self.g.snaps.glob("*.memory.db")), [])

    # ── "deshacer N" over WhatsApp ────────────────────────────────────────────

    def test_parse_undo(self):
        self.assertEqual(fg.parse_undo("deshacer 3"), 3)
        self.assertEqual(fg.parse_undo("  Deshacer #12. "), 12)
        self.assertEqual(fg.parse_undo("undo 4"), 4)
        self.assertIsNone(fg.parse_undo("deshacer el cambio 3"))
        self.assertIsNone(fg.parse_undo("aprobar 3"))

    def test_whatsapp_undo_from_an_admin_only(self):
        n = self.g.begin("x", "funes:create_agent", ["agents/researcher.yaml"])
        (self.root / "agents" / "researcher.yaml").write_text("changed")
        self.g.applied(n)
        store = self.root / "messages.db"
        con = sqlite3.connect(store)
        con.execute("CREATE TABLE messages (id TEXT, chat_jid TEXT, content TEXT, timestamp TIMESTAMP, "
                    "is_from_me BOOLEAN)")
        con.execute("INSERT INTO messages VALUES ('m1', '999@lid', ?, '2099-01-01 10:00:00-03:00', 0)",
                    (f"deshacer {n}",))
        con.commit()
        self.g.poll_whatsapp(store)
        self.assertEqual(self.g.load(n)["state"], "applied")      # not an admin
        con.execute("INSERT INTO messages VALUES ('m2', '111@lid', ?, '2099-01-01 10:01:00-03:00', 0)",
                    (f"deshacer {n}",))
        con.commit()
        con.close()
        self.g.poll_whatsapp(store)
        self.assertEqual(self.g.load(n)["state"], "undone")
        self.g.poll_whatsapp(store)                              # seen once, handled once
        replies = [t for j, t in self.fake.sent if j == "111@lid" and "#" + str(n) in t]
        self.assertGreaterEqual(len(replies), 1)

    def test_list_shows_recent_changes(self):
        a = self.g.begin("first", "cli", ["agents/researcher.yaml"])
        self.g.applied(a)
        rows = self.g.list()
        self.assertEqual(rows[0]["id"], a)
        self.assertEqual(json.loads(json.dumps(rows))[0]["reason"], "first")


if __name__ == "__main__":
    unittest.main()
