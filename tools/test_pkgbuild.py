#!/usr/bin/env python3
"""tools/pkgbuild.py and tools/fatapp.py: one source, a build per target, one fat file.

The builds are real (arm-none-eabi-g++ and the firmware's own checkers), of an app
written into a temporary directory the way a developer outside this tree would
have it. The fat-file tests need no compiler.
"""
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import fatapp  # noqa: E402
import pkgbuild  # noqa: E402
import pkgcheck  # noqa: E402

HAVE_CC = shutil.which("arm-none-eabi-g++") is not None

APP = r'''
#include "rpc_app.h"
RPC_APP_VER_FLAGS("multi", "1.2", RPC_APP_F_ON_DEMAND);

static int cmd(int argc, char **argv) {
    float f = (float)argc * 1.5f;
    double d = (double)argc * 2.718281828459045 + 0.1;
    fw_printf("%d %d %d\n", argc / (argc + 1), (int)(f * 100.0f), (int)(d * 1000.0));
    return 0;
}

extern "C" int app_main(int arg) {
    (void)arg;
    rpc_register_command("multi", "a test", cmd);
    return 0;
}
'''


def header(data):
    """(minor, flags) from a thin package's RpcAppHeader."""
    elf = pkgcheck.Elf(data)
    s = elf.section(".rpc_app_header")
    _magic, _major, minor = struct.unpack_from("<IHH", data, s["off"])
    flags, = struct.unpack_from("<I", data, s["off"] + 44)
    return minor, flags


class Fat(unittest.TestCase):
    def test_round_trip(self):
        blob = fatapp.pack([("armv6m", b"A" * 5), ("armv8m", b"B" * 9), ("wasm", b"\0asm\1\0\0\0")])
        self.assertTrue(fatapp.is_fat(blob))
        slices = fatapp.parse(blob)
        self.assertEqual([s[0] for s in slices], ["armv6m", "armv8m", "wasm"])
        for t, off, size, digest in slices:
            self.assertEqual(off % 4, 0)
            self.assertEqual(hashlib.sha256(blob[off:off + size]).digest(), digest)
        self.assertEqual(fatapp.slice_bytes(blob, "armv8m"), b"B" * 9)

    def test_old_firmware_sees_neither_elf_nor_wasm(self):
        blob = fatapp.pack([("armv6m", b"\x7fELF....")])
        self.assertFalse(blob.startswith(b"\x7fELF") or blob.startswith(b"\0asm"))

    def test_the_choice_per_board(self):
        every = ["armv6m", "armv8m", "wasm"]
        self.assertEqual(fatapp.pick(every, "armv8m"), "armv8m")
        self.assertEqual(fatapp.pick(every, "armv6m"), "armv6m")
        self.assertEqual(fatapp.pick(every, "xtensa"), "wasm")
        self.assertEqual(fatapp.pick(["armv6m"], "armv8m"), "armv6m")
        self.assertIsNone(fatapp.pick(["armv8m"], "armv6m"))
        self.assertIsNone(fatapp.pick(["armv6m", "armv8m"], "xtensa"))

    def test_what_is_refused(self):
        with self.assertRaises(fatapp.FatError):
            fatapp.pack([("armv6m", b"x"), ("armv6m", b"y")])
        with self.assertRaises(fatapp.FatError):
            fatapp.pack([("armv6m", fatapp.pack([("armv6m", b"x")]))])
        blob = bytearray(fatapp.pack([("armv6m", b"AAAA")]))
        blob[-1] ^= 1
        with self.assertRaises(fatapp.FatError):
            fatapp.slice_bytes(bytes(blob), "armv6m")
        with self.assertRaises(fatapp.FatError):
            fatapp.parse(bytes(blob[:-1]))                   # the slice runs past the end
        blob = bytearray(fatapp.pack([("armv6m", b"AAAA")]))
        blob[4] = 2
        with self.assertRaises(fatapp.FatError):
            fatapp.parse(bytes(blob))


@unittest.skipUnless(HAVE_CC, "needs arm-none-eabi-g++")
class Build(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()
        self.app = os.path.join(self.dir, "multi")
        os.mkdir(self.app)
        open(os.path.join(self.app, "multi.cpp"), "w").write(APP)

    def tearDown(self):
        shutil.rmtree(self.dir)

    def test_one_command_every_target_and_a_fat_file(self):
        r = pkgbuild.build_app(self.app, quiet=True)
        self.assertEqual(sorted(r), ["armv6m", "armv8m", "fat"])
        v6, v8 = open(r["armv6m"], "rb").read(), open(r["armv8m"], "rb").read()
        self.assertEqual(fatapp.thin_target(v6), "armv6m")
        self.assertEqual(fatapp.thin_target(v8), "armv8m")
        minor, flags = header(v8)
        self.assertGreaterEqual(minor, 34, "an armv8m build must be refused by older firmware")
        self.assertEqual(flags & 0xF, 1, "the package's own flags are kept")
        self.assertEqual(pkgcheck.code_target(pkgcheck.Elf(v8)), "armv8m")
        fp = pkgbuild.footprint(r["armv8m"])
        self.assertEqual(fp["stack"], 3072 + 8192)
        self.assertEqual(fp["heap"], 12 * 1024, "no heap flag: the 12 KB default")
        self.assertEqual(fp["total"], fp["data"] + fp["bss"] + fp["stack"] + fp["heap"])
        self.assertGreaterEqual(fp["data"] + fp["bss"], 0)
        self.assertIsNone(pkgbuild.footprint_warning("armv8m", fp))
        self.assertIn("advised", pkgbuild.footprint_warning("armv6m", dict(fp, total=64 * 1024)))
        fat = open(r["fat"], "rb").read()
        self.assertEqual(fatapp.slice_bytes(fat, "armv6m"), v6)
        self.assertEqual(fatapp.slice_bytes(fat, "armv8m"), v8)
        self.assertEqual([m for s, _w, m in pkgcheck.check(r["fat"]) if s == "error"], [])
        # Packed (names stripped, as the index sees it), its constant pools are
        # still found: a double loaded with ldrd or vldr is not read as code.
        for t in ("armv6m", "armv8m"):
            self.assertEqual([m for s, _w, m in pkgcheck.check(r[t]) if s == "error"], [], t)
        # The armv8m build divides and multiplies floats inline.
        dis = subprocess.run(["arm-none-eabi-objdump", "-d", os.path.splitext(r["armv8m"])[0] + ".dbg"],
                             capture_output=True, text=True).stdout
        self.assertIn("sdiv", dis)
        self.assertIn("vmul.f32", dis)
        self.assertTrue(os.path.exists(os.path.splitext(r["armv6m"])[0] + ".dbg"))

    def test_a_real_package_packed_passes(self):
        # calc's armv8m build loads its double constants with adr + ldrd and vldr.
        # Packed, with no mapping symbols left, those pool words read as cdp2 and
        # svc unless the checker knows them for data; the index checks it packed.
        r = pkgbuild.build_app(os.path.join(os.path.dirname(HERE), "os", "apps", "calc"),
                               out_dir=os.path.join(self.dir, "calc"), quiet=True)
        for t in ("armv6m", "armv8m"):
            self.assertEqual([m for s, _w, m in pkgcheck.check(r[t]) if s == "error"], [], t)

    def test_an_app_can_opt_out_of_a_target(self):
        json.dump({"targets": ["armv6m"], "name": "solo"}, open(os.path.join(self.app, "pkgbuild.json"), "w"))
        r = pkgbuild.build_app(self.app, quiet=True)
        self.assertEqual(sorted(r), ["armv6m", "fat"])
        self.assertTrue(r["fat"].endswith("solo.app"))
        self.assertEqual([s[0] for s in fatapp.parse(open(r["fat"], "rb").read())], ["armv6m"])

    def test_an_unknown_setting_is_refused(self):
        json.dump({"target": ["armv6m"]}, open(os.path.join(self.app, "pkgbuild.json"), "w"))
        with self.assertRaises(pkgbuild.BuildError):
            pkgbuild.build_app(self.app, quiet=True)

    def test_a_package_that_reaches_past_the_abi_fails_the_build(self):
        open(os.path.join(self.app, "multi.cpp"), "a").write(
            "extern \"C\" void poke(void) { *(volatile unsigned *)0x40058000u = 0; }\n")
        with self.assertRaises(pkgbuild.BuildError) as e:
            pkgbuild.build_app(self.app, quiet=True)
        self.assertIn("0x40058000", str(e.exception))

    def test_a_wasm_build_rides_in_the_fat_file(self):
        mod = os.path.join(self.dir, "multi.wasm")
        open(mod, "wb").write(b"\0asm\1\0\0\0")
        r = pkgbuild.build_app(self.app, wasm=mod, quiet=True)
        self.assertEqual([s[0] for s in fatapp.parse(open(r["fat"], "rb").read())],
                         ["armv6m", "armv8m", "wasm"])

    def test_the_command_line(self):
        out = os.path.join(self.dir, "out")
        r = subprocess.run([sys.executable, os.path.join(HERE, "pkgbuild.py"), self.app, "-o", out],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("install this one on any board", r.stdout)
        for p in ("armv6m/multi.app", "armv8m/multi.app", "multi.app"):
            self.assertTrue(os.path.exists(os.path.join(out, p)), p)


if __name__ == "__main__":
    unittest.main()
