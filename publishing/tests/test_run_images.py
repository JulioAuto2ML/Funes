"""run_images.sh: the GPU swap.

What matters is order and the trap. Funes' model must be stopped before ComfyUI
starts, ComfyUI must be gone before the model comes back, and the model must
come back no matter how the middle went. Every collaborator is a fake that
appends to one shared log, so the test reads the sequence of events.
"""

import json
import os
import subprocess
import tempfile
import textwrap
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent.parent / "run_images.sh"
DAY = "2026-07-30"
PNG = b"\x89PNG\r\n\x1a\n" + b"0" * 8


class Env:
    def __init__(self, tmp, status="sent", prompts=True, images=(),
                 generate_rc=0, vram_frees=True, comfy_starts=True):
        self.dir = Path(tmp)
        self.log = self.dir / "events.log"
        self.log.write_text("")
        pub = self.dir / "work"
        (pub / "runs" / "ai-pulse").mkdir(parents=True)
        (pub / "issues" / "ai-pulse").mkdir(parents=True)
        if status:
            (pub / "runs" / "ai-pulse" / f"{DAY}.json").write_text(
                json.dumps({"status": status}))
        items = [{"n": 1, "text": "a", **({"image_prompt": "p1"} if prompts else {})},
                 {"n": 2, "text": "b", **({"image_prompt": "p2"} if prompts else {})}]
        (pub / "issues" / "ai-pulse" / f"{DAY}.json").write_text(
            json.dumps({"items": items}))
        imgdir = pub / "images" / "ai-pulse" / DAY
        imgdir.mkdir(parents=True)
        for n in images:
            (imgdir / f"{n}.png").write_bytes(PNG)
        self.pub = pub
        self.marker = self.dir / "llm_maintenance.json"

        self.ctl = self._script("ctl.sh", f'echo "ctl $*" >> {self.log}\n')
        self.comfy = self._script("comfy.py", f"""\
            import http.server, signal, sys
            log = open("{self.log}", "a", buffering=1)
            class H(http.server.BaseHTTPRequestHandler):
                def do_GET(self):
                    self.send_response(200); self.end_headers(); self.wfile.write(b"{{}}")
                def log_message(self, *a): pass
            def bye(*a):
                log.write("comfy-down\\n"); sys.exit(0)
            signal.signal(signal.SIGTERM, bye)
            {"" if comfy_starts else "sys.exit(3)"}
            srv = http.server.HTTPServer(("127.0.0.1", int(sys.argv[1])), H)
            log.write("comfy-up\\n")
            srv.serve_forever()
            """, shebang="#!/usr/bin/env python3\n")
        self.generate = self._script(
            "generate.sh", f'echo "generate $*" >> {self.log}\nexit {generate_rc}\n')
        # VRAM: "used" starts high and drops once the LLM has been stopped.
        flag = self.dir / "llm_stopped"
        self.vram = self._script(
            "vram.sh",
            f'if grep -q "ctl stop" {self.log}; then echo '
            f'{"100" if vram_frees else "14000"}; else echo 14000; fi\n')
        self.backfill = self._script(
            "backfill.sh",
            f'echo backfill >> {self.log}\n'
            f'python3 - <<PY\nimport json,pathlib\n'
            f'p=pathlib.Path("{self.pub}/issues/ai-pulse/{DAY}.json")\n'
            f'd=json.loads(p.read_text())\n'
            f'[i.update(image_prompt="filled") for i in d["items"]]\n'
            f'p.write_text(json.dumps(d))\nPY\n')
        self.health = self._script(
            "health.sh",
            f'[ "$(grep -c "ctl start" {self.log})" -ge 1 ]\n')

    def _script(self, name, body, shebang="#!/usr/bin/env bash\n"):
        path = self.dir / name
        path.write_text(shebang + textwrap.dedent(body))
        path.chmod(0o755)
        return path

    def run(self, **extra):
        env = dict(os.environ,
                   FUNES_PUBLISH_DIR=str(self.pub),
                   RUN_DATE=DAY,
                   LLAMA_CTL=str(self.ctl),
                   COMFY_CMD=f"exec python3 {self.comfy} 18999",
                   COMFY_PORT="18999",
                   GENERATE_CMD=f"{self.generate}",
                   VRAM_USED_MB_CMD=str(self.vram),
                   HEALTH_CMD=str(self.health),
                   LOCK_FILE=str(self.dir / "lock"),
                   WAIT_SENT_S="2", POLL_S="1", VRAM_WAIT_S="3",
                   COMFY_WAIT_S="10", LLM_WAIT_S="5", GENERATE_TIMEOUT_S="20",
                   RESTORE_VRAM_WAIT_S="3",
                   BACKFILL_CMD="true",   # never reach for a real LLM in a test
                   LLAMA_PID_DIR=str(self.dir / "no-pids"),   # not this host's
                   LLM_MAINTENANCE_FILE=str(self.marker))
        env.update(extra)
        p = subprocess.run(["bash", str(SCRIPT), "ai-pulse"], env=env,
                           capture_output=True, text=True, timeout=60)
        events = [l for l in self.log.read_text().splitlines() if l.strip()]
        return p, events


class Swap(unittest.TestCase):
    def test_the_whole_sequence_in_order(self):
        with tempfile.TemporaryDirectory() as tmp:
            p, ev = Env(tmp).run()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(ev[0], "ctl stop qwen9b")
        self.assertEqual(ev[1], "comfy-up")
        self.assertTrue(ev[2].startswith("generate"))
        self.assertEqual(ev[3:], ["comfy-down", "ctl start qwen9b"])

    def test_it_swaps_whichever_model_is_serving_the_port(self):
        # 2026-10-18: Funes had been moved to qwen27b the evening before. The
        # fixed qwen9b stopped nothing (its pid file was stale), the VRAM never
        # freed, and no images were made.
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            pids = e.dir / "pids"
            pids.mkdir()
            (pids / "llama_qwen9b.pid").write_text("999999\n")            # stale
            other = subprocess.Popen(["python3", "-c", "import time; time.sleep(60)",
                                      "--port", "8081", "--host", "x"])
            served = subprocess.Popen(["python3", "-c", "import time; time.sleep(60)",
                                       "--port", "8080", "--host", "x"])
            try:
                (pids / "llama_embed.pid").write_text(f"{other.pid}\n")
                (pids / "llama_qwen27b.pid").write_text(f"{served.pid}\n")
                p, ev = e.run(LLAMA_PID_DIR=str(pids))
            finally:
                other.kill(); served.kill()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(ev[0], "ctl stop qwen27b")
        self.assertEqual(ev[-1], "ctl start qwen27b")

    def test_the_model_is_chosen_after_the_wait_not_before(self):
        # 2026-12-09: the run starts at 09:30 and may wait an hour for the issue.
        # The model was down when it began (default qwen9b); qwen27b was started
        # meanwhile. It stopped and restarted the wrong one.
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp, status=None)
            pids = e.dir / "pids"
            pids.mkdir()
            record = e.pub / "runs" / "ai-pulse" / f"{DAY}.json"
            served = subprocess.Popen(["python3", "-c", "import time; time.sleep(60)",
                                       "--port", "8080", "--host", "x"])
            helper = subprocess.Popen(["bash", "-c",
                f'sleep 0.5; echo {served.pid} > {pids}/llama_qwen27b.pid; '
                f"echo '{{\"status\": \"sent\"}}' > {record}"])
            try:
                p, ev = e.run(LLAMA_PID_DIR=str(pids))
            finally:
                helper.wait(); served.kill()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(ev[0], "ctl stop qwen27b")
        self.assertEqual(ev[-1], "ctl start qwen27b")

    def test_a_model_hung_in_shutdown_is_killed(self):
        # 2026-12-05 and 2026-12-10: `stop` sends SIGTERM and llama-server sat in
        # "cleaning up before exit" for minutes holding 15 GB of VRAM; the run
        # gave up on the images and no illustration was made. After a while the
        # model's own process is killed.
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            pids = e.dir / "pids"
            pids.mkdir()
            hung = subprocess.Popen(["python3", "-c",
                "import signal, time; signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(120)",
                "--port", "8080", "--host", "x"])
            pidfile = pids / "llama_qwen27b.pid"
            pidfile.write_text(f"{hung.pid}\n")
            e.ctl = e._script("ctl_hung.sh", f'''
                echo "ctl $*" >> {e.log}
                if [ "$1" = stop ]; then kill -TERM {hung.pid}; rm -f {pidfile}; fi
                ''')
            e.vram = e._script("vram_hung.sh",
                f'if kill -0 {hung.pid} 2>/dev/null && ! grep -q "^State:.Z" /proc/{hung.pid}/status; '
                f'then echo 15000; else echo 100; fi\n')   # a killed child is a zombie until reaped
            try:
                p, ev = e.run(LLAMA_PID_DIR=str(pids), VRAM_WAIT_S="8", KILL_AFTER_S="1")
                alive = hung.poll() is None
            finally:
                hung.kill(); hung.wait()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertFalse(alive)
        self.assertIn("killing", p.stdout)
        self.assertIn("comfy-up", ev)
        self.assertEqual(ev[-1], "ctl start qwen27b")

    def test_the_model_comes_back_when_generation_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            p, ev = Env(tmp, generate_rc=7).run()
        self.assertNotEqual(p.returncode, 0)
        self.assertEqual(ev[-2:], ["comfy-down", "ctl start qwen9b"])

    def test_the_model_comes_back_when_comfy_never_starts(self):
        with tempfile.TemporaryDirectory() as tmp:
            p, ev = Env(tmp, comfy_starts=False).run()
        self.assertNotEqual(p.returncode, 0)
        self.assertNotIn("generate", " ".join(ev))
        self.assertEqual(ev[-1], "ctl start qwen9b")

    def test_no_generation_when_the_vram_never_frees(self):
        with tempfile.TemporaryDirectory() as tmp:
            p, ev = Env(tmp, vram_frees=False).run()
        self.assertEqual(p.returncode, 4)
        self.assertNotIn("comfy-up", ev)
        self.assertEqual(ev, ["ctl stop qwen9b", "ctl start qwen9b"])

    def test_the_model_is_not_started_onto_a_gpu_that_is_still_full(self):
        # 2026-12-05: qwen27b was mid-reply when it was stopped and took longer
        # than the wait to let go. The script gave up on the images and started
        # the model anyway, onto 800 MB free; it died loading and nobody retried,
        # so Funes had no model for four days.
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            count = e.dir / "vram_calls"
            e.vram = e._script(
                "vram_slow.sh",
                f'n=$(cat {count} 2>/dev/null || echo 0); echo $((n+1)) > {count}\n'
                f'if [ "$n" -ge 6 ]; then echo 100; else echo 14000; fi\n')
            e.ctl = e._script(
                "ctl_vram.sh",
                f'echo "ctl $* vram=$({e.vram})" >> {e.log}\n')
            p, ev = e.run(VRAM_WAIT_S="2", RESTORE_VRAM_WAIT_S="20")
        self.assertEqual(p.returncode, 4, p.stdout + p.stderr)
        starts = [x for x in ev if x.startswith("ctl start")]
        self.assertEqual(len(starts), 1, ev)
        self.assertIn("vram=100", starts[0])

    def test_a_model_that_does_not_come_up_is_started_again(self):
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            e.health = e._script(
                "health2.sh",
                f'[ "$(grep -c "ctl start" {e.log})" -ge 2 ]\n')
            p, ev = e.run(LLM_WAIT_S="2")
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(ev.count("ctl start qwen9b"), 2, ev)

    def test_a_model_that_never_comes_up_is_reported(self):
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            e.health = e._script("health3.sh", "exit 1\n")
            p, ev = e.run(LLM_WAIT_S="1", RESTORE_ATTEMPTS="2")
        self.assertEqual(p.returncode, 5, p.stdout + p.stderr)
        self.assertEqual(ev.count("ctl start qwen9b"), 2, ev)

    def test_comfy_is_really_gone_afterwards(self):
        with tempfile.TemporaryDirectory() as tmp:
            Env(tmp).run()
            gone = subprocess.run(["pgrep", "-f", "comfy.py 18999"],
                                  capture_output=True).returncode != 0
        self.assertTrue(gone)


class TellsPeople(unittest.TestCase):
    """The marker Funes reads to answer "back in N minutes" (llm_maintenance.h)."""

    def test_the_marker_is_there_while_the_model_is_away(self):
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            e.generate.write_text(
                f'#!/usr/bin/env bash\necho "generate" >> {e.log}\n'
                f'cp {e.marker} {e.dir}/seen.json\n')
            p, ev = e.run(IMAGE_SECONDS="100", SWAP_OVERHEAD_S="200")
            seen = json.loads((e.dir / "seen.json").read_text())
            gone = not e.marker.exists()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(seen["reason"], "newsletter_images")
        # two images pending: 2 x 100 s + 200 s
        self.assertEqual(seen["until"] - seen["since"], 400)
        self.assertTrue(gone, "the marker must go once the model is back")

    def test_the_marker_goes_even_when_the_model_never_comes_back(self):
        # A marker that outlives the window says "back in 0 minutes" to people
        # while nothing is bringing the model back; better to fail honestly.
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            e.health = e._script("health_never.sh", "exit 1\n")
            p, _ = e.run(LLM_WAIT_S="1", RESTORE_ATTEMPTS="1")
            gone = not e.marker.exists()
        self.assertEqual(p.returncode, 5)
        self.assertTrue(gone)

    def test_no_marker_when_the_gpu_is_left_alone(self):
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp, images=(1, 2))
            p, _ = e.run()
            self.assertFalse(e.marker.exists())
        self.assertEqual(p.returncode, 0)


class TheLock(unittest.TestCase):
    def test_a_daemon_started_by_the_run_does_not_keep_the_lock(self):
        # `launch_llama.sh start` backgrounds llama-server from inside this
        # script. If that child inherits the lock's file descriptor it holds the
        # lock for as long as the model runs, and every later run exits 6.
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            e.ctl.write_text(
                f'#!/usr/bin/env bash\necho "ctl $*" >> {e.log}\n'
                f'if [ "$1" = start ]; then sleep 40 >/dev/null 2>&1 & echo $! > {e.dir}/daemon.pid; fi\n'
                f'exit 0\n')
            first, _ = e.run()
            try:
                second, ev = e.run()
            finally:
                try:
                    os.kill(int((e.dir / "daemon.pid").read_text()), 15)
                except (OSError, ValueError):
                    pass
        self.assertEqual(first.returncode, 0, first.stdout)
        self.assertEqual(second.returncode, 0, second.stdout + second.stderr)


class Backfill(unittest.TestCase):
    def test_backfill_runs_while_the_model_is_still_up(self):
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp, prompts=False)
            p, ev = e.run(BACKFILL_CMD=f"{e.backfill}")
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(ev[0], "backfill")           # before ctl stop
        self.assertEqual(ev[1], "ctl stop qwen9b")

    def test_a_failed_backfill_does_not_stop_the_run(self):
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            e.backfill.write_text(f'#!/usr/bin/env bash\necho backfill >> {e.log}\nexit 9\n')
            p, ev = e.run(BACKFILL_CMD=f"{e.backfill}")
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("ctl stop qwen9b", ev)


class Cancelling(unittest.TestCase):
    def test_sigterm_mid_render_restores_the_model_promptly(self):
        # Bash holds a trap until the foreground command finishes, so a render
        # run in the foreground would keep the model stopped for the whole batch.
        import signal, time
        with tempfile.TemporaryDirectory() as tmp:
            e = Env(tmp)
            e.generate.write_text(
                f'#!/usr/bin/env bash\necho "generate" >> {e.log}\nsleep 60\n')
            env = dict(os.environ, FUNES_PUBLISH_DIR=str(e.pub), RUN_DATE=DAY,
                       LLAMA_CTL=str(e.ctl),
                       COMFY_CMD=f"exec python3 {e.comfy} 18999", COMFY_PORT="18999",
                       GENERATE_CMD=str(e.generate), VRAM_USED_MB_CMD=str(e.vram),
                       HEALTH_CMD=str(e.health), LOCK_FILE=str(e.dir / "lock"),
                       LLAMA_PID_DIR=str(e.dir / "no-pids"),
                       BACKFILL_CMD="true",
                       WAIT_SENT_S="2", POLL_S="1", VRAM_WAIT_S="3", COMFY_WAIT_S="10",
                       LLM_WAIT_S="5", GENERATE_TIMEOUT_S="120")
            proc = subprocess.Popen(["bash", str(SCRIPT), "ai-pulse"], env=env,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            deadline = time.time() + 20
            while "generate" not in e.log.read_text() and time.time() < deadline:
                time.sleep(0.2)
            proc.send_signal(signal.SIGTERM)
            started = time.time()
            proc.wait(timeout=30)
            took = time.time() - started
            events = [l for l in e.log.read_text().splitlines() if l.strip()]
        self.assertLess(took, 15)
        self.assertEqual(events[-2:], ["comfy-down", "ctl start qwen9b"])


class LeavesTheGpuAlone(unittest.TestCase):
    def assert_untouched(self, p, ev, code):
        self.assertEqual(p.returncode, code, p.stdout + p.stderr)
        self.assertEqual(ev, [])

    def test_an_issue_that_was_not_sent(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assert_untouched(*Env(tmp, status="blocked").run(), 2)

    def test_no_run_record_at_all(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assert_untouched(*Env(tmp, status=None).run(), 2)

    def test_an_issue_with_no_prompts(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assert_untouched(*Env(tmp, prompts=False).run(), 0)

    def test_every_image_already_exists(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assert_untouched(*Env(tmp, images=(1, 2)).run(), 0)


if __name__ == "__main__":
    unittest.main()
