"""Unit tests for send_newsletter.py.

SMTP itself is not tested — that is smtplib's job, and a test that opens a real
connection to Gmail is not a test. What is tested is everything around it: where
the credentials and the mailing list are read from, what the subject line says,
and that --dry-run really sends nothing. The last one matters because --dry-run
is what a human reaches for before a first live run.
"""

import io
import unittest
from contextlib import redirect_stdout
from datetime import date
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest import mock

import send_newsletter as sn


class LoadEnv(unittest.TestCase):
    def test_missing_file_is_empty_not_an_error(self):
        with TemporaryDirectory() as tmp:
            self.assertEqual(sn.load_env(Path(tmp) / ".env"), {})

    def test_comments_and_blanks_are_skipped(self):
        with TemporaryDirectory() as tmp:
            env = Path(tmp) / ".env"
            env.write_text("# a comment\n\nGMAIL_ADDRESS = a@b.com \nX=1=2\n")
            loaded = sn.load_env(env)
        self.assertEqual(loaded["GMAIL_ADDRESS"], "a@b.com")
        self.assertEqual(loaded["X"], "1=2")          # only the first = splits
        self.assertNotIn("# a comment", loaded)


class LoadSubscribers(unittest.TestCase):
    def test_missing_file_warns_and_returns_empty(self):
        with TemporaryDirectory() as tmp:
            with redirect_stdout(io.StringIO()) as out:
                addrs = sn.load_subscribers(Path(tmp) / "subscribers.txt")
        self.assertEqual(addrs, [])
        self.assertIn("WARNING", out.getvalue())

    def test_comments_and_blanks_are_skipped(self):
        with TemporaryDirectory() as tmp:
            f = Path(tmp) / "subscribers.txt"
            f.write_text("# people\na@b.com\n\n  c@d.com  \n")
            self.assertEqual(sn.load_subscribers(f), ["a@b.com", "c@d.com"])


class LoadNewsletter(unittest.TestCase):
    def test_reads_the_issue_for_that_date(self):
        with TemporaryDirectory() as tmp:
            (Path(tmp) / "newsletter_2026-07-30.html").write_text("<p>hi</p>")
            subject, body = sn.load_newsletter(Path(tmp), date(2026, 7, 30))
        self.assertEqual(body, "<p>hi</p>")
        self.assertEqual(subject, "AI Pulse · Thursday, July 30, 2026")

    def test_subject_day_is_not_zero_padded(self):
        with TemporaryDirectory() as tmp:
            (Path(tmp) / "newsletter_2026-07-03.html").write_text("x")
            subject, _ = sn.load_newsletter(Path(tmp), date(2026, 7, 3))
        self.assertIn("July 3, 2026", subject)

    def test_reads_a_named_file_when_the_publication_has_its_own(self):
        # A second publication's newsletter must not be (or overwrite) the AI
        # newsletter's newsletter_<date>.html.
        with TemporaryDirectory() as tmp:
            (Path(tmp) / "newsletter_2026-07-30.html").write_text("<p>english</p>")
            (Path(tmp) / "newsletter_es_2026-07-30.html").write_text("<p>hola</p>")
            _, body = sn.load_newsletter(Path(tmp), date(2026, 7, 30),
                                         html_name="newsletter_es_2026-07-30.html")
        self.assertEqual(body, "<p>hola</p>")

    def test_a_named_file_may_be_an_absolute_path(self):
        with TemporaryDirectory() as tmp, TemporaryDirectory() as other:
            path = Path(other) / "n.html"
            path.write_text("<p>abs</p>")
            _, body = sn.load_newsletter(Path(tmp), date(2026, 7, 30), html_name=str(path))
        self.assertEqual(body, "<p>abs</p>")

    def test_a_missing_issue_raises(self):
        with TemporaryDirectory() as tmp:
            with self.assertRaises(FileNotFoundError):
                sn.load_newsletter(Path(tmp), date(2026, 7, 30))


class SendNewsletter(unittest.TestCase):
    HTML = "<html><body><p>Hello &amp; welcome</p></body></html>"

    def _send(self, subscribers, dry_run, ledger=None, server=None):
        server = server or mock.MagicMock()
        smtp = mock.MagicMock(return_value=server)
        with mock.patch.object(sn.smtplib, "SMTP", smtp):
            with redirect_stdout(io.StringIO()) as out:
                self.report = sn.send_newsletter("me@gmail.com", "pw", subscribers,
                                                 "Subject", self.HTML, dry_run=dry_run,
                                                 ledger=ledger)
        return server, out.getvalue()

    def test_no_subscribers_opens_no_connection(self):
        server, out = self._send([], dry_run=False)
        server.login.assert_not_called()
        self.assertIn("nothing to send", out)

    def test_one_message_per_subscriber(self):
        server, _ = self._send(["a@b.com", "c@d.com"], dry_run=False)
        self.assertEqual(server.sendmail.call_count, 2)

    def test_dry_run_sends_nothing(self):
        server, out = self._send(["a@b.com"], dry_run=True)
        server.sendmail.assert_not_called()
        self.assertIn("DRY RUN", out)

    def test_message_carries_a_plain_text_alternative(self):
        server, _ = self._send(["a@b.com"], dry_run=False)
        raw = server.sendmail.call_args.args[2]
        self.assertIn("text/plain", raw)
        self.assertIn("text/html", raw)


class PartialSend(unittest.TestCase):
    """One refused address used to end the run with everyone before it mailed,
    reported as "nothing was sent", and mailed again by every retry (7.32.1)."""
    HTML = "<p>issue</p>"
    SUBS = [f"s{i}@example.com" for i in range(1, 6)]

    def _server_refusing(self, *bad):
        server = mock.MagicMock()
        def sendmail(frm, to, raw):
            if to in bad:
                raise sn.smtplib.SMTPRecipientsRefused({to: (550, b"no such user")})
        server.sendmail.side_effect = sendmail
        return server

    def _run(self, ledger, server):
        with mock.patch.object(sn.smtplib, "SMTP", mock.MagicMock(return_value=server)):
            with redirect_stdout(io.StringIO()):
                return sn.send_newsletter("me@gmail.com", "pw", self.SUBS, "S", self.HTML,
                                          ledger=ledger)

    def test_a_refused_address_does_not_stop_the_rest(self):
        with TemporaryDirectory() as tmp:
            ledger = Path(tmp) / "runs" / "issue.sent"
            report = self._run(ledger, self._server_refusing("s3@example.com"))
            self.assertEqual(report.sent, ["s1@example.com", "s2@example.com",
                                           "s4@example.com", "s5@example.com"])
            self.assertEqual([a for a, _ in report.failed], ["s3@example.com"])
            self.assertFalse(report.complete)
            self.assertEqual(sn.load_ledger(ledger),
                             {"s1@example.com", "s2@example.com", "s4@example.com", "s5@example.com"})

    def test_a_retry_sends_only_to_who_is_still_owed(self):
        with TemporaryDirectory() as tmp:
            ledger = Path(tmp) / "issue.sent"
            self._run(ledger, self._server_refusing("s3@example.com"))
            again = self._server_refusing()          # s3's address is fixed now
            report = self._run(ledger, again)
            self.assertEqual([c.args[1] for c in again.sendmail.call_args_list], ["s3@example.com"])
            self.assertEqual(report.sent, ["s3@example.com"])
            self.assertEqual(len(report.already), 4)
            self.assertTrue(report.complete)
            # And a third run sends nobody anything.
            third = self._server_refusing()
            self._run(ledger, third)
            third.sendmail.assert_not_called()

    def test_a_refused_sender_stops_and_says_who_was_not_attempted(self):
        server = mock.MagicMock()
        calls = []
        def sendmail(frm, to, raw):
            calls.append(to)
            if len(calls) == 2:
                raise sn.smtplib.SMTPSenderRefused(550, b"daily limit exceeded", frm)
        server.sendmail.side_effect = sendmail
        with TemporaryDirectory() as tmp:
            report = self._run(Path(tmp) / "l.sent", server)
        self.assertEqual(report.sent, ["s1@example.com"])
        self.assertEqual([a for a, _ in report.failed], ["s2@example.com"])
        self.assertEqual(report.not_attempted, self.SUBS[2:])

    def test_a_dropped_connection_is_reopened_once(self):
        server = mock.MagicMock()
        state = {"dropped": False}
        def sendmail(frm, to, raw):
            if to == "s2@example.com" and not state["dropped"]:
                state["dropped"] = True
                raise sn.smtplib.SMTPServerDisconnected("gone")
        server.sendmail.side_effect = sendmail
        with TemporaryDirectory() as tmp:
            report = self._run(Path(tmp) / "l.sent", server)
        self.assertTrue(report.complete)
        self.assertEqual(report.sent, self.SUBS)

    def test_main_exits_3_on_a_partial_send(self):
        with TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / "newsletter_2026-12-15.html").write_text("<p>x</p>")
            (d / "subscribers.txt").write_text("\n".join(self.SUBS))
            (d / ".env").write_text("GMAIL_ADDRESS=me@gmail.com\nGMAIL_APP_PASSWORD=pw\n")
            server = self._server_refusing("s5@example.com")
            argv = ["send_newsletter.py", "2026-12-15", "--dir", str(d)]
            with mock.patch.object(sn.smtplib, "SMTP", mock.MagicMock(return_value=server)), \
                 mock.patch.object(sn.sys, "argv", argv), redirect_stdout(io.StringIO()):
                with self.assertRaises(SystemExit) as cm:
                    sn.main()
            self.assertEqual(cm.exception.code, 3)
            self.assertEqual(len(sn.load_ledger(d / "runs" / "newsletter_2026-12-15.html.sent")), 4)


    # 7.32.2: the ledger belongs to the issue, and a retry that would send
    # different content than the first recipients got says so.
    def test_a_retry_with_different_content_says_so(self):
        with TemporaryDirectory() as tmp:
            ledger = Path(tmp) / "runs" / "ai-pulse" / "2026-12-15.sent"
            self._run(ledger, self._server_refusing("s3@example.com"))
            self.HTML = "<p>issue, rewritten</p>"
            out = io.StringIO()
            with mock.patch.object(sn.smtplib, "SMTP", mock.MagicMock(return_value=self._server_refusing())), \
                    redirect_stdout(out):
                report = sn.send_newsletter("me@gmail.com", "pw", self.SUBS, "S", self.HTML,
                                            ledger=ledger)
            self.assertTrue(report.content_changed)
            self.assertIn("CONTENT CHANGED: 4 subscriber(s)", out.getvalue())
            self.assertEqual(report.sent, ["s3@example.com"])          # still only who is owed

    def test_a_retry_with_the_same_content_is_quiet(self):
        with TemporaryDirectory() as tmp:
            ledger = Path(tmp) / "l.sent"
            self._run(ledger, self._server_refusing("s3@example.com"))
            out = io.StringIO()
            with mock.patch.object(sn.smtplib, "SMTP", mock.MagicMock(return_value=self._server_refusing())), \
                    redirect_stdout(out):
                report = sn.send_newsletter("me@gmail.com", "pw", self.SUBS, "S", self.HTML,
                                            ledger=ledger)
            self.assertFalse(report.content_changed)
            self.assertNotIn("CONTENT CHANGED", out.getvalue())

    def test_by_hand_with_a_publication_uses_the_issues_ledger(self):
        # The same file publish_issue.py passes, so a hand retry after a
        # partial publish continues that list instead of starting a new one.
        with TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / "newsletter_2026-12-15.html").write_text("<p>x</p>")
            (d / "subscribers.txt").write_text("\n".join(self.SUBS))
            (d / ".env").write_text("GMAIL_ADDRESS=me@gmail.com\nGMAIL_APP_PASSWORD=pw\n")
            ledger = d / "runs" / "ai-pulse" / "2026-12-15.sent"
            ledger.parent.mkdir(parents=True)
            ledger.write_text("s1@example.com\ns2@example.com\n")
            server = self._server_refusing()
            argv = ["send_newsletter.py", "2026-12-15", "--dir", str(d), "--publication", "ai-pulse"]
            with mock.patch.object(sn.smtplib, "SMTP", mock.MagicMock(return_value=server)), \
                 mock.patch.object(sn.sys, "argv", argv), redirect_stdout(io.StringIO()):
                with self.assertRaises(SystemExit) as cm:
                    sn.main()
            self.assertEqual(cm.exception.code, 0)
            self.assertEqual(len(server.sendmail.call_args_list), 3)


if __name__ == "__main__":
    unittest.main()
