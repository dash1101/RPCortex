#!/usr/bin/env python3
"""Checks for tools/pretest.py --wifi-off, against a pretend board: the radio goes off
on a Pico W even when it reads off, comes back when it should, is never touched on
another board, and an HTTPS check that went over Wi-Fi anyway fails."""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pretest  # noqa: E402

SYSINFO = "OS Version : v2.0.990-beta\nPlatform : {}\n"


class FakeBoard:
    def __init__(self, platform, radio="off", https_via="the bridge"):
        self.platform, self.radio, self.via = platform, radio, https_via
        self.sent = []

    def rpc(self, port, user, *args, timeout=600):
        cmd = " ".join(a for a in args if a not in ("exec", "--sudo"))
        self.sent.append(cmd)
        if cmd.startswith("sysinfo"):
            return 0, SYSINFO.format(self.platform)
        if cmd == "wifi status":
            return 0, "  Radio  : {}\n".format(self.radio)
        if cmd == "selftest":
            return 0, ("selftest board PASS ok\n"
                       "selftest https PASS latest.json: HTTP 200, 2048 bytes in 300 ms via {}\n".format(self.via))
        return 0, "Installed selftest"


class WifiOff(unittest.TestCase):
    def run_one(self, board, **kw):
        saved = pretest.rpc
        pretest.rpc = board.rpc
        try:
            res = {}
            pretest.one_board("/dev/fake", "root", None, wifi_off=True, results=res, **kw)
            return res
        finally:
            pretest.rpc = saved

    def test_the_radio_goes_off_even_when_it_reads_off(self):
        b = FakeBoard("pico_w", radio="off")
        self.run_one(b)
        self.assertIn("wifi off", b.sent)
        self.assertLess(b.sent.index("wifi off"), b.sent.index("selftest"))
        self.assertNotIn("wifi autoconnect", b.sent)        # it was off, and was not flashed

    def test_it_comes_back_when_it_was_on_or_the_board_was_just_flashed(self):
        for radio, flashed in (("on", False), ("off", True)):
            b = FakeBoard("pico_w", radio=radio)
            self.run_one(b, flashed=flashed)
            self.assertGreater(b.sent.index("wifi autoconnect"), b.sent.index("selftest"))

    def test_another_board_is_left_alone(self):
        for platform in ("pico2_w", "pico2", "pico"):
            b = FakeBoard(platform, radio="on")
            self.run_one(b)
            self.assertFalse([c for c in b.sent if c.startswith("wifi")], platform)

    def test_https_over_wifi_with_the_radio_meant_off_fails(self):
        res = self.run_one(FakeBoard("pico_w", https_via="Wi-Fi"))
        https = [c for c in res["checks"] if c["name"] == "https"][0]
        self.assertEqual(https["result"], "FAIL")
        res = self.run_one(FakeBoard("pico_w"))
        https = [c for c in res["checks"] if c["name"] == "https"][0]
        self.assertEqual(https["result"], "PASS")


if __name__ == "__main__":
    unittest.main()
