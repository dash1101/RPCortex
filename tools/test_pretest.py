#!/usr/bin/env python3
"""Checks for tools/pretest.py. Its --wifi-off, against a pretend board: the radio goes off
on a Pico W even when it reads off, comes back when it should, is never touched on
another board, and an HTTPS check that went over Wi-Fi anyway fails.

The ESP32-S3's checks (esp_verdicts) are read from output taken from the board,
and each board gets its own image (image_for)."""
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


TOKEN = "pt12345"
GOOD = {
    "memory": (0, "  Total : 8508 KB\n  Used  : 193 KB  (2%)\n  Free  : 8314 KB\n  Largest block : 8063 KB\n", 0.4),
    "fs": (0, "pt12345\n8\n  TYPE   SIZE     MODIFIED             NAME\n  ----\n  FILE   1.4M     -                    bl.bin\n", 0.6),
    "timers": (0, "[:] real 1.000 s\n", 1.4),
    "shell": (0, "3\n", 0.3),
    "registry": (0, "[@] Pretest.Token  =  pt12345\npt12345\n[@] Pretest.Token  =  done\n", 0.4),
    "dns": (0, "  github.com  ->  140.82.112.4\n", 0.5),
    "https": (0, "[:] Fetching https://raw.githubusercontent.com/x/latest.json\n[@] Saved /tmp/pretest-latest.json (2834 bytes)\n2834\n", 2.1),
    "tls": (1, "[!] could not connect - self-signed.badssl.com:443\n  refused the server: its certificate "
               "does not lead to a root this board trusts (flags 0x8).\n", 1.0),
    "wasm": (0, "[@] Installed hello 1.0 (674 bytes, wasm).\nHello from WebAssembly on esp32s3.\n", 3.0),
    "update": (0, "[:] Checking for an update (rolling channel)...\n[!] No release listed for this board (esp32s3).\n", 1.5),
}


def verdicts(outs, host_len=2834):
    return {n: (ok, text) for n, ok, text in pretest.esp_verdicts(outs, TOKEN, host_len)}


class EspChecks(unittest.TestCase):
    def test_a_healthy_board_passes_everything(self):
        v = verdicts(GOOD)
        self.assertEqual(sorted(v), sorted(n for n, _ in pretest.esp_commands(TOKEN)))
        for n, (ok, text) in v.items():
            self.assertIs(ok, True, "%s: %s" % (n, text))
        self.assertIn("140.82.112.4", v["dns"][1])
        self.assertIn("1.000 s", v["timers"][1])

    def broken(self, name, out, **kw):
        outs = dict(GOOD)
        outs[name] = (1, out, 1.0)
        return verdicts(outs, **kw)[name]

    def test_each_check_can_fail(self):
        self.assertFalse(self.broken("memory", "  Free  : 300 KB\n  Largest block : 100 KB\n")[0])
        self.assertFalse(self.broken("fs", "pt12345\n8\n  FILE   8        -                    pretest.txt\n")[0], "not removed")
        self.assertFalse(self.broken("fs", "pt12345\n3\n")[0], "short copy")
        self.assertFalse(self.broken("timers", "[:] real 2.400 s\n")[0])
        self.assertFalse(self.broken("shell", "2\n")[0])
        self.assertFalse(self.broken("registry", "pt12345\n")[0])
        self.assertFalse(self.broken("dns", "[!] no answer for github.com\n")[0])
        self.assertFalse(self.broken("https", "[@] Saved /tmp/pretest-latest.json (2700 bytes)\n2700\n")[0], "short body")
        self.assertFalse(self.broken("https", "[!] could not connect\n")[0])
        self.assertFalse(self.broken("tls", "<html><head><title>self-signed.badssl.com</title>")[0])
        no_net = "[!] Not connected. Use 'wifi connect <ssid>' first.\n"
        ok, text = self.broken("tls", no_net)
        self.assertFalse(ok)
        self.assertNotIn("ACCEPTED", text, "no network is not an accepted certificate")
        self.assertFalse(self.broken("dns", no_net)[0])
        self.assertFalse(self.broken("https", no_net)[0])
        self.assertFalse(self.broken("wasm", "[!] Could not install hello\n")[0])
        self.assertFalse(self.broken("update", "[!] The release list's signature did not verify.\n")[0])

    def test_https_without_a_host_copy_still_passes_on_a_body(self):
        ok, text = verdicts(GOOD, host_len=None)["https"]
        self.assertTrue(ok)
        self.assertIn("not compared", text)

    def test_the_update_check_passes_with_an_entry_too(self):
        outs = dict(GOOD)
        outs["update"] = (0, "  Channel    rolling\n  Installed  v2.0.990-beta\n  Available  2.0.990\n[@] Already up to date.\n", 1.0)
        self.assertTrue(verdicts(outs)["update"][0])


class WifiJoin(unittest.TestCase):
    def test_a_radio_on_without_a_link_is_still_joining(self):
        self.assertTrue(pretest.wifi_joining("  Radio  : on\n  Link   : down\n"))
        self.assertFalse(pretest.wifi_joining("  Radio  : on\n  Link   : connected\n  Network: dash_\n"))
        self.assertFalse(pretest.wifi_joining("  Radio  : off\n"))


class Images(unittest.TestCase):
    def test_each_board_gets_its_own_image(self):
        self.assertTrue(pretest.image_for("esp32s3").endswith(os.path.join("out", "rpcortex-v2-esp32s3.factory.bin")))
        self.assertTrue(pretest.image_for("pico2_w").endswith(os.path.join("out", "rpcortex-v2-pico2_w.uf2")))



class SameBoard(unittest.TestCase):
    # The USB maker in the by-id name changed from Nova Labs to Phylax; a board
    # flashed across that comes back under the new name with its serial.
    def test_a_board_is_followed_by_its_serial(self):
        old = "/dev/serial/by-id/usb-Nova_Labs_RPCortex_CA1AD872F9D9CC80-if00"
        names = ["/dev/serial/by-id/usb-Phylax_RPCortex_CA1AD872F9D9CC80-if05",
                 "/dev/serial/by-id/usb-Phylax_RPCortex_CA1AD872F9D9CC80-if00",
                 "/dev/serial/by-id/usb-Phylax_RPCortex_E665983523988936-if00"]
        self.assertEqual(pretest.same_board(old, names), names[1])
        self.assertEqual(pretest.same_board(names[2], names), names[2])
        self.assertEqual(pretest.same_board("/dev/ttyACM0", names), "/dev/ttyACM0")
        self.assertEqual(pretest.same_board(old, []), old)

if __name__ == "__main__":
    unittest.main()
