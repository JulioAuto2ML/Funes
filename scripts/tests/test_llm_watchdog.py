"""llm_watchdog.sh: when it starts the model, and when it must not.

What matters is the "must not": a swap by run_images.sh, a model that is only
slow, a GPU still full, a person who stopped it on purpose, and a model that
dies every time. Every collaborator is a fake that appends to one log.
"""

import fcntl
import os
import subprocess
import tempfile
import textwrap
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent.parent / "llm_watchdog.sh"


class Env:
    def __init__(self, tmp, healthy=False, vram=100):
        self.dir = Path(tmp)
        self.log = self.dir / "events.log"
        self.log.write_text("")
        self.state = self.dir / "state"
        self.lock = self.dir / "lock"
        self.ctl = self._script("ctl.sh", f'echo "ctl $*" >> {self.log}\n')
        self.health = self._script("health.sh", "exit 0\n" if healthy else "exit 1\n")
        self.vram = self._script("vram.sh", f"echo {vram}\n")
        self.pids = self.dir / "pids"
        self.pids.mkdir()
        self.now = 1_000_000

    def _script(self, name, body):
        path = self.dir / name
        path.write_text("#!/usr/bin/env bash\n" + textwrap.dedent(body))
        path.chmod(0o755)
        return path

    def run(self, **extra):
        env = dict(os.environ,
                   LLM_WATCHDOG_DIR=str(self.state), LLAMA_CTL=str(self.ctl),
                   LLAMA_PID_DIR=str(self.pids), HEALTH_CMD=str(self.health),
                   VRAM_USED_MB_CMD=str(self.vram), LOCK_FILE=str(self.lock),
                   LLM_WATCHDOG_NOW=str(self.now))
        env.update(extra)
        p = subprocess.run(["bash", str(SCRIPT)], env=env, capture_output=True,
                           text=True, timeout=30)
        return p, [l for l in self.log.read_text().splitlines() if l.strip()]

    def run_times(self, n, **extra):
        for _ in range(n):
            p, ev = self.run(**extra)
        return p, ev


class Starts(unittest.TestCase):
    def test_it_starts_the_model_after_three_checks_down(self):
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            _, ev = e.run_times(2)
            self.assertEqual(ev, [])                      # slow is not dead
            p, ev = e.run()
            self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
            self.assertEqual(ev, ["ctl start qwen27b"])

    def test_it_restarts_the_model_that_was_serving(self):
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            e.state.mkdir()
            (e.state / "last_model").write_text("qwen9b\n")
            _, ev = e.run_times(3)
        self.assertEqual(ev, ["ctl start qwen9b"])

    def test_it_records_the_model_while_it_is_healthy(self):
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp, healthy=True)
            served = subprocess.Popen(["python3", "-c", "import time; time.sleep(60)",
                                       "--port", "8080", "--host", "x"])
            try:
                (e.pids / "llama_qwen27b.pid").write_text(f"{served.pid}\n")
                e.run()
            finally:
                served.kill()
            self.assertEqual((e.state / "last_model").read_text().strip(), "qwen27b")
            self.assertEqual(e.log.read_text(), "")

    def test_a_healthy_model_resets_the_count(self):
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            e.run_times(2)
            e.health = e._script("health.sh", "exit 0\n")
            e.run()
            e.health = e._script("health.sh", "exit 1\n")
            _, ev = e.run_times(2)
        self.assertEqual(ev, [])


class DoesNotStart(unittest.TestCase):
    def test_not_while_run_images_holds_the_gpu(self):
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            fd = os.open(e.lock, os.O_CREAT | os.O_WRONLY)
            fcntl.flock(fd, fcntl.LOCK_EX)
            try:
                _, ev = e.run_times(5)
            finally:
                os.close(fd)
        self.assertEqual(ev, [])

    def test_not_onto_a_gpu_that_is_still_full(self):
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp, vram=15000)
            p, ev = e.run_times(5)
            self.assertEqual(ev, [])
            self.assertIn("GPU is still in use", p.stdout)
            e.vram = e._script("vram.sh", "echo 100\n")       # it frees up
            _, ev = e.run()
        self.assertEqual(ev, ["ctl start qwen27b"])

    def test_not_when_paused(self):
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            e.state.mkdir()
            (e.state / "paused").write_text("")
            _, ev = e.run_times(5)
        self.assertEqual(ev, [])

    def test_not_more_than_three_times_an_hour(self):
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            for i in range(3):
                e.now = 1_000_000 + i * 600
                _, ev = e.run_times(3)
            self.assertEqual(ev.count("ctl start qwen27b"), 3)
            e.now = 1_000_000 + 3 * 600
            p, ev = e.run_times(3)
            self.assertEqual(ev.count("ctl start qwen27b"), 3)     # no fourth
            self.assertEqual(p.returncode, 1)
            e.now = 1_000_000 + 3700                                # an hour on
            _, ev = e.run_times(3)
        self.assertEqual(ev.count("ctl start qwen27b"), 4)

    def test_a_started_daemon_does_not_keep_the_lock(self):
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            e.ctl = e._script(
                "ctl.sh", f'echo "ctl $*" >> {e.log}\n(sleep 3 >/dev/null 2>&1 &)\n')
            e.run_times(3)
            fd = os.open(e.lock, os.O_CREAT | os.O_WRONLY)
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                free = True
            except BlockingIOError:
                free = False
            finally:
                os.close(fd)
        self.assertTrue(free)


if __name__ == "__main__":
    unittest.main()
