#!/usr/bin/env python3
"""Checks for tools/soak.py --all: reading a soak log for the running summary and
the END table. No board, and no pyserial, needed."""
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import soak  # noqa: E402

LOG = """2026-12-09 01:00:00  START  port=/dev/x interval=300s hours=8.0 check-every=3600s load=True
2026-12-09 01:00:01  version:
    Features: wifi ssh tabs
2026-12-09 01:00:05  up=100s heap_free=66KB largest=40KB fs_free=300KB fs_used=20% tasks=9 done=0 cpu=3%
2026-12-09 01:01:05  HTTPS ok  (heap free before: 66 KB)
2026-12-09 01:02:00  STUCK  'tabs' did not return to the prompt in 20 s
    STUCK  this indented line is part of the block, not a second one
2026-12-09 01:03:00  JOIN+HTTPS ok
2026-12-09 01:04:00  JOIN+HTTPS FAIL
    out
2026-12-09 01:05:00  RESET  uptime 400s -> 3s
2026-12-09 01:05:30  up=30s heap_free=70KB largest=44KB fs_free=300KB fs_used=20% tasks=9 done=0 cpu=3%
2026-12-09 09:00:00  END  8.0 hours elapsed; resets 1; heap_free_kb 27..70; largest_kb 17..44; passed help 3/3
"""


class FakeProc:
    def __init__(self, rc):
        self.returncode = rc

    def poll(self):
        return self.returncode


class ReadingALog(unittest.TestCase):
    def setUp(self):
        self.path = os.path.join(tempfile.mkdtemp(), "b.log")
        with open(self.path, "w") as f:
            f.write(LOG)

    def test_counts_and_the_last_sample(self):
        r = soak.read_log(self.path)
        self.assertEqual(r["counts"], {"STUCK": 1, "FAIL": 1, "RESET": 1})
        self.assertEqual(r["https_ok"], 2)
        self.assertEqual(soak.field(r["last"], "heap_free"), "70KB")
        self.assertTrue(r["end"].startswith("8.0 hours elapsed"))

    def test_the_end_table(self):
        rows = soak.end_rows([{"board": "pico_w", "serial": "S", "log": self.path, "proc": FakeProc(0)}])
        self.assertEqual(rows[0][:6], ("pico_w", "S", "8.0 hours elapsed", "1", "27..70", "17..44"))
        self.assertIn("RESET 1", rows[0][7])

    def test_a_run_that_never_wrote_end_says_so(self):
        empty = self.path + ".none"
        rows = soak.end_rows([{"board": "pico", "serial": "S", "log": empty, "proc": FakeProc(3)}])
        self.assertIn("no END line (exit 3)", rows[0][2])
        rows = soak.status_rows([{"board": "pico", "serial": "S", "log": empty, "proc": FakeProc(3)}])
        self.assertEqual(rows[0][2], "exit 3")


class Prompts(unittest.TestCase):
    def test_the_login_and_sudo_questions_are_recognised(self):
        self.assertTrue(soak.ASK_USER.search("Please enter a username.\nUsername ••>  "))
        self.assertTrue(soak.ASK_USER.search("\nUsername: "))
        self.assertTrue(soak.ASK_PASS.search("Password ••>  "))
        self.assertTrue(soak.ASK_PASS.search("Password for dash, to use sudo ••>  "))
        self.assertFalse(soak.ASK_USER.search("[?] User 'version' not found."))


class UpdateCheck(unittest.TestCase):
    def test_what_counts_as_reaching_the_list(self):
        self.assertTrue(soak.update_checked("Installed v2.0.1104-rc, the newest."))
        self.assertTrue(soak.update_checked("No release listed for this board (pico_w)."))
        # a final build before the first milestone: the stable list is not there yet
        self.assertTrue(soak.update_checked(
            "[!] server refused - HTTP 404\n  No stable release has been published yet: "
            "the first is v2.0 \"Vela II\"."))
        self.assertFalse(soak.update_checked("[!] server refused - HTTP 404"))
        self.assertFalse(soak.update_checked("[!] could not connect"))


if __name__ == "__main__":
    unittest.main()
