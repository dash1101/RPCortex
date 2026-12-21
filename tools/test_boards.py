#!/usr/bin/env python3
"""Checks for tools/boards.py: the config, finding boards, claims. No board needed."""
import json
import os
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import boards as B  # noqa: E402

CONFIG = '''
[host]
lock_dir = "%s"

[[board]]
serial = "AAAA1111"
board = "pico2_w"
user = "dash"
password = "hunter22"
flash = false
soak = false

[[board]]
serial = "BBBB2222"
board = "pico"
user = "root"
password = "s3cret!"

[[board]]
serial = "11:22:33"
board = "esp32s3"
v2 = false
'''


class Config(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp()
        self.path = os.path.join(self.d, "boards.toml")

    def write(self, text, mode=0o600):
        with open(self.path, "w") as f:
            f.write(text)
        os.chmod(self.path, mode)

    def test_a_private_config_is_read(self):
        self.write(CONFIG % self.d)
        cfg = B.load_config(self.path)
        self.assertEqual([b["serial"] for b in cfg["board"]], ["AAAA1111", "BBBB2222", "11:22:33"])
        self.assertEqual(B.lock_dir(cfg), self.d)

    def test_a_config_others_can_read_is_refused(self):
        for mode in (0o644, 0o640, 0o604):
            self.write(CONFIG % self.d, mode)
            with self.assertRaises(SystemExit) as e:
                B.load_config(self.path)
            self.assertIn("chmod 600", str(e.exception))

    def test_a_missing_config_says_how_to_make_one(self):
        with self.assertRaises(SystemExit) as e:
            B.load_config(self.path)
        self.assertIn("chmod 600", str(e.exception))

    def test_a_board_needs_a_known_type_and_a_unique_serial(self):
        self.write('[[board]]\nserial = "X"\nboard = "pico3"\n')
        self.assertRaises(SystemExit, B.load_config, self.path)
        self.write('[[board]]\nserial = "X"\nboard = "pico"\n[[board]]\nserial = "X"\nboard = "pico2"\n')
        self.assertRaises(SystemExit, B.load_config, self.path)

    def test_passwords_are_blanked_out_of_text(self):
        self.write(CONFIG % self.d)
        cfg = B.load_config(self.path)
        out = B.redact("login root s3cret! then hunter22", B.passwords(cfg))
        self.assertNotIn("s3cret!", out)
        self.assertNotIn("hunter22", out)

    def test_selecting_by_type_serial_and_exclusion(self):
        self.write(CONFIG % self.d)
        cfg = B.load_config(self.path)
        self.assertEqual(len(B.select(cfg, [], True)), 3)
        self.assertEqual([b["serial"] for b in B.select(cfg, [], True, ["AAAA1111"])], ["BBBB2222", "11:22:33"])
        self.assertEqual([b["serial"] for b in B.select(cfg, ["pico"], False)], ["BBBB2222"])
        self.assertRaises(SystemExit, B.select, cfg, ["nope"], False)
        self.assertRaises(SystemExit, B.select, cfg, [], False)

    def test_the_lock_directory_can_come_from_the_environment(self):
        os.environ["RPC_BOARD_LOCKS"] = "/x/y"
        try:
            self.assertEqual(B.lock_dir({"host": {"lock_dir": "/a"}}), "/x/y")
        finally:
            del os.environ["RPC_BOARD_LOCKS"]
        self.assertEqual(B.lock_dir({"host": {"lock_dir": "/a"}}), "/a")


class Finding(unittest.TestCase):
    NAMES = ["/dev/serial/by-id/usb-Nova_Labs_RPCortex_AAAA1111-if00",
             "/dev/serial/by-id/usb-Nova_Labs_RPCortex_AAAA1111-if05",
             "/dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_11:22:33-if00",
             "/dev/serial/by-id/usb-Nova_Labs_RPCortex_CCCC3333-if00"]

    def test_the_console_is_the_if00_port_with_the_serial(self):
        self.assertEqual(B.console_for("AAAA1111", self.NAMES), self.NAMES[0])
        self.assertEqual(B.console_for("11:22:33", self.NAMES), self.NAMES[2])
        self.assertIsNone(B.console_for("BBBB2222", self.NAMES))
        self.assertIsNone(B.console_for("AAAA", self.NAMES))       # a prefix is not a serial

    def test_the_maker_name_does_not_matter(self):
        # The USB manufacturer string was "Nova Labs" and is "Phylax" since the
        # rename; a board keeps its serial across a flash, so both are found.
        names = self.NAMES + ["/dev/serial/by-id/usb-Phylax_RPCortex_DDDD4444-if00"]
        self.assertEqual(B.console_for("DDDD4444", names), names[-1])
        self.assertEqual(B.console_for("AAAA1111", names), names[0])

    def test_a_board_not_in_the_config_is_named(self):
        cfg = {"board": [{"serial": "AAAA1111"}, {"serial": "11:22:33"}]}
        self.assertEqual(B.unknown_consoles(cfg, self.NAMES), [("CCCC3333", self.NAMES[3])])

    def test_a_port_another_program_holds_is_found(self):
        proc = tempfile.mkdtemp()
        port = os.path.join(proc, "ttyFAKE")
        open(port, "w").close()
        for pid, target in (("4242", port), ("4343", "/dev/null")):
            os.makedirs(os.path.join(proc, pid, "fd"))
            os.symlink(target, os.path.join(proc, pid, "fd", "3"))
            with open(os.path.join(proc, pid, "cmdline"), "wb") as f:
                f.write(b"python3\0soak.py\0")
        self.assertEqual(B.port_users(port, proc), [(4242, "python3 soak.py")])

    def test_the_build_is_read_from_the_version(self):
        self.assertEqual(B.build_of("v2.0.974-beta"), 974)
        self.assertEqual(B.build_of("2.0.731"), 731)
        self.assertIsNone(B.build_of("-"))


class Claims(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp()

    def test_one_claim_wins_and_the_other_is_told_who_has_it(self):
        ok, token = B.claim(self.d, "S1", "alpha", 10)
        self.assertTrue(ok)
        ok, got = B.claim(self.d, "S1", "beta", 10)
        self.assertFalse(ok)
        self.assertEqual(got["owner"], "alpha")
        self.assertIn("alpha until", B.describe_claim(got))

    def test_the_owner_extends_its_own_claim(self):
        now = time.time()
        B.claim(self.d, "S1", "alpha", 10, now)
        ok, _ = B.claim(self.d, "S1", "alpha", 120, now)
        self.assertTrue(ok)
        self.assertGreater(B.read_claim(self.d, "S1")["expires"], now + 100 * 60)

    def test_an_ended_claim_is_taken_over(self):
        now = time.time()
        B.claim(self.d, "S1", "alpha", 1, now - 3600)
        ok, _ = B.claim(self.d, "S1", "beta", 10, now)
        self.assertTrue(ok)
        self.assertEqual(B.read_claim(self.d, "S1")["owner"], "beta")

    def test_release_removes_only_your_own(self):
        B.claim(self.d, "S1", "alpha", 10)
        ok, why = B.release(self.d, "S1", "beta")
        self.assertFalse(ok)
        self.assertIn("alpha", why)
        self.assertTrue(os.path.exists(os.path.join(self.d, "S1")))
        self.assertEqual(B.release(self.d, "S1", "alpha"), (True, None))
        self.assertFalse(os.path.exists(os.path.join(self.d, "S1")))
        self.assertEqual(B.release(self.d, "S1", "alpha"), (True, None))      # nothing there: fine

    def test_a_free_text_claim_without_a_date_is_held(self):
        with open(os.path.join(self.d, "S1"), "w") as f:
            f.write("perf until 14:20\n")
        c = B.read_claim(self.d, "S1")
        self.assertTrue(c["legacy"])
        ok, _ = B.claim(self.d, "S1", "perf", 10, time.time() + 10 * 86400)   # even days later, even "perf"
        self.assertFalse(ok)
        self.assertFalse(B.release(self.d, "S1", "perf")[0])

    def test_a_free_text_claim_with_a_date_ends_then(self):
        with open(os.path.join(self.d, "S1"), "w") as f:
            f.write("esp32 agent (port work) until 11:00 2026-12-09\n")
        c = B.read_claim(self.d, "S1")
        self.assertFalse(c["legacy"])
        self.assertEqual(c["owner"], "esp32 agent (port work)")
        end = c["expires"]
        self.assertFalse(B.claim(self.d, "S1", "me", 10, end - 60)[0])
        self.assertTrue(B.claim(self.d, "S1", "me", 10, end + 60)[0])

    def test_a_claim_file_says_who_and_when_in_words_too(self):
        B.claim(self.d, "S1", "alpha", 10)
        with open(os.path.join(self.d, "S1")) as f:
            first = f.read().splitlines()[0]
        self.assertTrue(first.startswith("alpha until "))

    def test_busy_names_a_claim_or_an_open_port(self):
        b = {"serial": "S1"}
        self.assertIsNone(B.busy(self.d, b, None, "alpha"))
        B.claim(self.d, "S1", "beta", 10)
        self.assertIn("claimed by beta", B.busy(self.d, b, None, "alpha"))
        self.assertIsNone(B.busy(self.d, b, None, "beta"))

    def test_an_owner_is_required(self):
        os.environ.pop("RPC_CLAIM_OWNER", None)
        self.assertRaises(SystemExit, B.owner_of, None)
        self.assertRaises(SystemExit, B.owner_of, "two words")
        self.assertEqual(B.owner_of("tooling"), "tooling")


class Record(unittest.TestCase):
    def test_only_a_pass_is_written(self):
        path = os.path.join(tempfile.mkdtemp(), "boards.json")
        with open(path, "w") as f:
            json.dump({"schema": 1, "boards": [{"id": "pico", "status": "verified", "verified_build": 900},
                                               {"id": "pico_w", "status": "verified", "verified_build": 900}]}, f)
        changed = B.record([{"board": "pico", "version": "v2.0.974-beta", "verdict": "PASS"},
                            {"board": "pico_w", "version": "v2.0.974-beta", "verdict": "FAIL"}], path)
        self.assertEqual(changed, ["pico at 974"])
        with open(path) as f:
            data = json.load(f)
        self.assertEqual([b["verified_build"] for b in data["boards"]], [974, 900])


if __name__ == "__main__":
    unittest.main()
