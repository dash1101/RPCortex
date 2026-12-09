#!/usr/bin/env python3
"""Checks for tools/check.py: what it builds, how it reads the results, and that a
failing build's own words reach the screen. Nothing is really built."""
import io
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import check as C  # noqa: E402
import release  # noqa: E402

HOST_OK = """Host tests:
  path_test        ok
  realapp_test     ok   12 loaded
  rpc_tools        not run: no rpcortex-studio checkout at ../x (set RPC_STUDIO_DIR)
  ssh_interop      SKIPPED no ssh
  release_py       ok  Ran 40 tests

  147 passed, 0 failed, 1 skipped
"""
HOST_BAD = """Host tests:
  path_test        ok
  smp_test         FAILED
      smp_test.cpp:88: expected 2, got 3
      aborted
  release_py       ok  Ran 40 tests

  146 passed, 1 failed
"""


class Choosing(unittest.TestCase):
    def test_everything_is_every_release_image_and_the_esp32(self):
        got = C.choose([], False, True)
        self.assertEqual(sorted(got), sorted(release.targets()))      # each once: it is a release board
        self.assertEqual(got.count(("esp32s3", "")), 1)
        self.assertEqual(got[-1], ("esp32s3", ""))
        self.assertNotIn(("esp32s3", ""), C.choose([], False, False))

    def test_quick_is_the_tightest_image(self):
        self.assertEqual(C.choose([], True, True), [("pico_w", "")])

    def test_a_board_brings_its_variants_and_an_image_name_only_itself(self):
        got = C.choose(["pico_w"], False, True)
        self.assertEqual(got[0], ("pico_w", ""))
        self.assertEqual(set(v for _, v in got[1:]), set(release.VARIANTS["pico_w"]))
        self.assertEqual(C.choose(["pico_w-nobt"], False, True), [("pico_w", "nobt")])
        self.assertEqual(C.choose(["esp32s3"], False, True), [("esp32s3", "")])
        self.assertRaises(SystemExit, C.choose, ["pico3"], False, True)

    def test_a_variant_builds_with_the_release_arguments(self):
        self.assertEqual(C.build_args("pico_w", "nobt"), ["./build.sh", "pico_w"] + release.VARIANTS["pico_w"]["nobt"])
        self.assertEqual(C.build_args("pico", ""), ["./build.sh", "pico"])


class Room(unittest.TestCase):
    def test_the_pico_w_floor_fails_only_its_standard_image(self):
        slot = 832 * 1024
        self.assertEqual(C.verdict("pico_w", "", slot - 16 * 1024, slot), "ok")
        self.assertEqual(C.verdict("pico_w", "", slot - 7 * 1024, slot), "FAIL")
        self.assertEqual(C.verdict("pico_w", "nobt", slot - 7 * 1024, slot), "low")
        self.assertEqual(C.verdict("pico2", "", slot + 1, slot), "FAIL")

    def test_room_is_read_from_the_build_directory(self):
        root = tempfile.mkdtemp()
        d = os.path.join(root, "os", "build_pico_w-nobt")
        os.makedirs(d)
        os.makedirs(os.path.join(root, "out"))
        with open(os.path.join(d, "fw_reserve.txt"), "w") as f:
            f.write("1703936\n")
        with open(os.path.join(root, "out", "rpcortex-v2-pico_w-nobt.bin"), "wb") as f:
            f.write(b"\0" * 1000)
        self.assertEqual(C.room("pico_w", "nobt", root), (1000, 851968))
        with open(os.path.join(d, "fw_slot.txt"), "w") as f:     # an A/B slot wins
            f.write("4096\n")
        self.assertEqual(C.room("pico_w", "nobt", root), (1000, 4096))
        self.assertIsNone(C.room("pico", "", root))

    def test_the_esp32_slot_is_its_app_partition(self):
        self.assertEqual(C.esp_slot(), 0x3f0000)

    def test_the_table_says_which_image_is_short(self):
        lines = C.size_table([("pico_w", 100, 4000, "FAIL"), ("pico", 100, 900000, "ok")])
        self.assertIn("FAIL", lines[1])
        self.assertNotIn("FAIL", lines[2])


class HostSuites(unittest.TestCase):
    def test_a_pass_with_skips_and_suites_not_run(self):
        r = C.parse_host(HOST_OK)
        self.assertTrue(r["ok"])
        self.assertEqual((r["passed"], r["failed"], r["skipped"]), (147, 0, 1))
        self.assertEqual(r["not_run"], ["rpc_tools"])

    def test_a_failure_brings_its_own_lines(self):
        r = C.parse_host(HOST_BAD)
        self.assertFalse(r["ok"])
        self.assertEqual(len(r["failures"]), 1)
        self.assertIn("expected 2, got 3", r["failures"][0])

    def test_output_with_no_summary_is_not_a_pass(self):
        self.assertFalse(C.parse_host("  path_test ok\nSegmentation fault\n")["ok"])


class Building(unittest.TestCase):
    def setUp(self):
        self.saved = (C.build_args, C.LOGDIR)
        C.LOGDIR = tempfile.mkdtemp()

    def tearDown(self):
        C.build_args, C.LOGDIR = self.saved

    def test_a_failing_build_shows_its_own_error(self):
        C.build_args = lambda b, v: ["sh", "-c", "echo compiling; echo 'net.cpp:12: error: no such thing' >&2; "
                                     "echo '[!] 3 KB OVER the slot'; exit 2"]
        said = []
        res = C.build_all([("pico_w", "")], jobs=1, say=said.append)
        self.assertFalse(res[0]["ok"])
        text = "\n".join(said)
        self.assertIn("FAILED", text)
        self.assertIn("net.cpp:12: error: no such thing", text)
        self.assertIn("3 KB OVER the slot", text)

    def test_builds_run_together_and_report_in_order(self):
        C.build_args = lambda b, v: ["sh", "-c", "sleep 0.2; test %s != pico" % b]
        res = C.build_all([("pico2", ""), ("pico", ""), ("pico_w", "")], jobs=3, say=lambda t: None)
        self.assertEqual([r["name"] for r in res], ["pico2", "pico", "pico_w"])
        self.assertEqual([r["ok"] for r in res], [True, False, True])

    def test_the_esp32_without_esp_idf_is_skipped_and_says_why(self):
        said = []
        res = C.build_all([("esp32s3", "")], jobs=1, idf=None, say=said.append)
        self.assertIsNone(res[0]["ok"])
        self.assertIn("ESP-IDF not found", "\n".join(said))

    def test_esp_idf_is_found_where_it_is_given(self):
        d = tempfile.mkdtemp()
        open(os.path.join(d, "export.sh"), "w").close()
        self.assertEqual(C.find_idf(d), d)


class Record(unittest.TestCase):
    def test_a_quick_run_keeps_the_full_runs_images_on_the_same_commit(self):
        full = {"commit": "abc", "build": 9, "dirty": False, "date": "d1",
                "images": {"pico": {"ok": True}, "pico_w": {"ok": True}}, "host": {"ok": True}}
        quick = {"commit": "abc", "build": 9, "dirty": False, "date": "d2",
                 "images": {"pico_w": {"ok": False}}, "host": None}
        rec = C.merge_record(full, quick)
        self.assertEqual(rec["images"], {"pico": {"ok": True}, "pico_w": {"ok": False}})
        self.assertEqual(rec["host"], {"ok": True})

    def test_another_commit_or_a_dirty_tree_starts_again(self):
        old = {"commit": "abc", "dirty": False, "images": {"pico": {"ok": True}}, "host": {"ok": True}}
        for new in ({"commit": "def", "build": 10, "dirty": False, "date": "d", "images": {}, "host": None},
                    {"commit": "abc", "build": 9, "dirty": True, "date": "d", "images": {}, "host": None}):
            rec = C.merge_record(old, new)
            self.assertEqual(rec["images"], {})
            self.assertIsNone(rec["host"])


if __name__ == "__main__":
    unittest.main()
