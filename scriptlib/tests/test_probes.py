"""Unit tests for the self-healing probes (H0, src/core/probes.h).

Each probe prints {"checks": [...]}; what is checked here is what each check
says in the cases the incidents came from — an expired token, posts that did
not go out, no internet — and that what does not apply is left out rather
than reported broken.
"""

import json
import sys
import tempfile
import time
import unittest
from datetime import datetime
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import probe_internet  # noqa: E402
import probe_newsletter  # noqa: E402
import probe_services  # noqa: E402

DAY = 86400
# A Monday (EN days are Mon/Wed/Fri), 15:10 local: the 15:00 post is still
# within its grace period.
MONDAY_1510 = datetime(2026, 11, 16, 15, 10).timestamp()

CRONTAB = """\
00 13 * * 1,3,5 /usr/bin/python3 /x/publishing/post_tweet.py 1  --dir /x >> /x/post_log.txt 2>&1
00 14 * * 1,3,5 /usr/bin/python3 /x/publishing/post_tweet.py 2  --dir /x >> /x/post_log.txt 2>&1
00 15 * * 1,3,5 /usr/bin/python3 /x/publishing/post_tweet.py 3  --dir /x >> /x/post_log.txt 2>&1
00 16 * * 1,3,5 /usr/bin/python3 /x/publishing/post_tweet.py 4  --dir /x >> /x/post_log.txt 2>&1
30 13 * * 2,4,6 /usr/bin/python3 /x/publishing/post_tweet.py 1 --publication ai-pulse-es --dir /x
# 00 12 * * 1 /usr/bin/python3 /x/publishing/post_tweet.py 9 --dir /x
"""


class Newsletter(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.crontab = self.dir / "crontab"
        self.crontab.write_text(CRONTAB)

    def tearDown(self):
        self.tmp.cleanup()

    def write(self, rel, data):
        p = self.dir / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(data if isinstance(data, str) else json.dumps(data))

    def issue(self, items=4, withdrawn=(), status="sent", pub="ai-pulse", day="2026-11-16"):
        self.write(f"runs/{pub}/{day}.json", {"status": status})
        self.write(f"issues/{pub}/{day}.json",
                   {"items": [{"text": f"#{i}", **({"withdrawn": "x"} if i in withdrawn else {})}
                              for i in range(1, items + 1)]})

    def checks(self, now=MONDAY_1510):
        return {c["name"]: c for c in probe_newsletter.collect(self.dir, self.crontab, now)}

    def test_token_valid_expiring_expired(self):
        self.write(".env", f"LI_ACCESS_TOKEN=secret\nLI_TOKEN_EXPIRY={int(MONDAY_1510 + 30 * DAY)}\n")
        c = self.checks()["linkedin_token"]
        self.assertTrue(c["ok"])
        self.assertNotIn("secret", json.dumps(c))

        self.write(".env", f"LI_TOKEN_EXPIRY={int(MONDAY_1510 + DAY)}\n")
        c = self.checks()["linkedin_token"]
        self.assertFalse(c["ok"])
        self.assertEqual(c["severity"], "warning")

        self.write(".env", f"LI_TOKEN_EXPIRY={int(MONDAY_1510 - DAY)}\n")
        c = self.checks()["linkedin_token"]
        self.assertFalse(c["ok"])
        self.assertEqual(c["severity"], "critical")
        self.assertIn("expired", c["summary"])

    def test_no_token_configured_is_no_check(self):
        self.assertNotIn("linkedin_token", self.checks())

    # The 2026-11-13 shape: the issue went out, the 13:00 and 14:00 posts did
    # not. One check per post since 7.23, so an incident names what to retry.
    def test_posts_due_but_not_posted(self):
        self.issue()
        self.write("post_log.txt", "Posting #1\nERROR: LinkedIn access token has expired (valid for 60 days).\n")
        checks = self.checks()
        for slot in (1, 2):
            c = checks[f"post.ai-pulse.{slot}"]
            self.assertFalse(c["ok"])
            self.assertIn(f"ai-pulse #{slot}", c["summary"])
            self.assertIn("token has expired", c["evidence"])
        # 15:00 is still within its grace period.
        self.assertNotIn("post.ai-pulse.3", checks)

    def test_posts_that_went_out(self):
        self.issue()
        self.write("posted/ai-pulse/2026-11-16.json", {"1": {"post_id": "a"}})
        checks = self.checks()
        self.assertTrue(checks["post.ai-pulse.1"]["ok"])
        self.assertFalse(checks["post.ai-pulse.2"]["ok"])

    # A post whose request dropped after sending may be public: its own key,
    # which heal.yaml explains rather than proposing a retry.
    def test_an_uncertain_post_is_its_own_check(self):
        self.issue()
        self.write("posted/ai-pulse/2026-11-16.json",
                   {"1": {"uncertain": "ugcPosts: ConnectionError: Connection reset by peer"}})
        checks = self.checks()
        self.assertNotIn("post.ai-pulse.1", checks)
        c = checks["post_unsure.ai-pulse.1"]
        self.assertFalse(c["ok"])
        self.assertIn("may or may not", c["summary"])
        self.assertIn("reset", c["evidence"])

    def test_check_names_are_probe_safe(self):
        # probes.cpp accepts [A-Za-z0-9_.-]; retry_post takes the part after "post."
        self.issue()
        for name in self.checks():
            self.assertRegex(name, r"^[A-Za-z0-9_.-]+$")

    def test_withdrawn_and_missing_items_are_not_owed(self):
        self.issue(items=1, withdrawn=(1,))
        self.assertEqual([n for n in self.checks() if n.startswith("post.")], [])

    def test_the_picture_tests_plan_says_which_item_a_slot_owes(self):
        # Slot 1 was drawn item 2, which is withdrawn; slot 2 owes item 1.
        self.issue(items=2, withdrawn=(2,))
        self.write("posted/ai-pulse/2026-11-16.plan.json",
                   {"1": {"item": 2, "arm": "text"}, "2": {"item": 1, "arm": "image"}})
        self.assertEqual([n for n in self.checks() if n.startswith("post.")], ["post.ai-pulse.2"])

    def test_no_issue_today_is_not_this_probes_failure(self):
        self.issue(status="blocked")
        self.assertEqual([n for n in self.checks() if n.startswith("post.")], [])
        self.assertEqual([n for n in self.checks(now=MONDAY_1510 + DAY) if n.startswith("post.")], [])

    def test_cron_dow(self):
        self.assertTrue(probe_newsletter.cron_dow_matches("1,3,5", 3))
        self.assertFalse(probe_newsletter.cron_dow_matches("1,3,5", 2))
        self.assertTrue(probe_newsletter.cron_dow_matches("1-5", 4))
        self.assertTrue(probe_newsletter.cron_dow_matches("7", 0))
        self.assertTrue(probe_newsletter.cron_dow_matches("*", 6))


class Internet(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.route = Path(self.tmp.name) / "route"
        self.route.write_text(
            "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
            "wlan0\t00000000\t0101A8C0\t0003\t0\t0\t600\t00000000\t0\t0\t0\n"
            "enp12s0\t00000000\t01000D11\t0003\t0\t0\t0\t00000000\t0\t0\t0\n"
            "enp12s0\t00000D11\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\n")

    def tearDown(self):
        self.tmp.cleanup()

    def test_default_routes_best_first(self):
        self.assertEqual(probe_internet.default_routes(str(self.route)), ["enp12s0", "wlan0"])

    def test_every_host_answering_is_ok(self):
        c = probe_internet.collect(["a", "b"], str(self.route), lambda h: "")[0]
        self.assertTrue(c["ok"])

    # The 2026-11-27..30 shape: LinkedIn and Parallel answered, Tavily and
    # Open-Meteo got "Network is unreachable" for 62 hours, and a probe that
    # was satisfied by any one host never opened an incident.
    def test_one_host_down_is_a_failure_that_names_it(self):
        answers = {"a": "a: OSError: [Errno 101] Network is unreachable", "b": ""}
        c = probe_internet.collect(["a", "b"], str(self.route), lambda h: answers[h])[0]
        self.assertFalse(c["ok"])
        self.assertIn("a", c["summary"])
        self.assertIn("1 of 2", c["summary"])
        self.assertIn("via enp12s0, wlan0", c["summary"])
        self.assertIn("Errno 101", c["evidence"])

    def test_the_jobs_hosts_are_checked(self):
        for host in ("api.tavily.com", "api.open-meteo.com", "api.linkedin.com"):
            self.assertIn(host, probe_internet.HOSTS)

    # The 2026-11-14 shape: nothing answers, the default route is the wired link.
    def test_no_internet_names_the_route(self):
        c = probe_internet.collect(["a", "b"], str(self.route), lambda h: f"{h}: No route to host")[0]
        self.assertFalse(c["ok"])
        self.assertIn("via enp12s0, wlan0", c["summary"])
        self.assertIn("No route to host", c["evidence"])


class Services(unittest.TestCase):
    def test_unconfigured_services_are_left_out(self):
        self.assertEqual(probe_services.collect({}), [])

    def test_base_url(self):
        self.assertEqual(probe_services.base_url("http://localhost:8080/v1"), "http://localhost:8080")
        self.assertEqual(probe_services.base_url(""), "")

    def test_a_service_that_does_not_answer(self):
        # Port 9 (discard) on localhost: nothing listens there in a test run.
        c = probe_services.collect({"LLM_URL": "http://127.0.0.1:9"})[0]
        self.assertEqual(c["name"], "llm")
        self.assertFalse(c["ok"])
        self.assertEqual(c["severity"], "critical")

    def _bridge(self, status_body):
        """A bridge on a free port; status_body None = no /api/status (old build)."""
        import threading
        from http.server import BaseHTTPRequestHandler, HTTPServer

        class H(BaseHTTPRequestHandler):
            def do_GET(self):
                if self.path == "/api/status" and status_body is not None:
                    self.send_response(200)
                    self.end_headers()
                    self.wfile.write(json.dumps(status_body).encode())
                else:
                    self.send_response(404)
                    self.end_headers()

            def log_message(self, *a):
                pass

        srv = HTTPServer(("127.0.0.1", 0), H)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        self.addCleanup(srv.shutdown)
        return f"http://127.0.0.1:{srv.server_address[1]}"

    def test_a_bridge_that_answers_but_is_not_connected(self):
        # 2026-12-07: both bridges answered on their ports for three days while
        # WhatsApp refused the client (405) and every send failed.
        url = self._bridge({"connected": False, "logged_in": True})
        c = probe_services.collect({"FUNES_BRIDGE_URL": url})[0]
        self.assertFalse(c["ok"])
        self.assertIn("not connected", c["summary"])

    def test_a_connected_bridge_is_ok(self):
        url = self._bridge({"connected": True, "logged_in": True})
        self.assertTrue(probe_services.collect({"FUNES_BRIDGE_URL": url})[0]["ok"])

    def test_a_bridge_without_status_is_judged_by_answering(self):
        url = self._bridge(None)
        self.assertTrue(probe_services.collect({"FUNES_BRIDGE_URL": url})[0]["ok"])

    def test_disk(self):
        with tempfile.TemporaryDirectory() as d:
            c = probe_services.collect({"DATA_DIR": d})[0]
            self.assertEqual(c["name"], "disk")
            self.assertIn("free", c["summary"])


if __name__ == "__main__":
    unittest.main()
