#!/usr/bin/env python3
"""tools/pkgcheck.py against packages compiled here, each built to do one thing.

Every case is real compiler output for the RP2040 (arm-none-eabi-g++, the flags
rpc_add_app uses), so what is tested is what the checker meets in a real package,
including the constants a compiler builds in two instructions and the float
constants that look like peripheral addresses. Skipped without the compiler.
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import pkgcheck  # noqa: E402

ROOT = os.path.dirname(HERE)
CC = os.environ.get("CXX_ARM", "arm-none-eabi-g++")
HAVE_CC = shutil.which(CC) is not None

PRELUDE = '#include "rpc_app.h"\nRPC_APP_VER("t", "1.0");\n'


def build(body):
    d = tempfile.mkdtemp()
    src, obj = os.path.join(d, "t.cpp"), os.path.join(d, "t.app")
    # Packages are C++ (rpc_app.h is), with the entry point unmangled.
    body = body.replace("int app_main(", 'extern "C" int app_main(')
    body = body.replace("extern void ", 'extern "C" void ')
    open(src, "w").write(PRELUDE + body)
    r = subprocess.run([CC, "-x", "c++", "-c", "-mcpu=cortex-m0plus", "-mthumb", "-Os",
                        "-ffreestanding", "-fno-exceptions", "-fno-rtti", "-fno-common",
                        "-I", os.path.join(ROOT, "os", "include"), "-o", obj, src],
                       capture_output=True, text=True)
    if r.returncode:
        raise AssertionError("the test package did not compile:\n" + r.stderr[-1500:])
    return obj


def errors(obj):
    return [m for s, _w, m in pkgcheck.check(obj) if s == "error"]


@unittest.skipUnless(HAVE_CC, "needs arm-none-eabi-g++")
class Pkgcheck(unittest.TestCase):
    def test_a_package_that_only_uses_the_abi_passes(self):
        obj = build('int app_main(int a) { fw_printf("hi %d\\n", a); return 0; }')
        self.assertEqual(errors(obj), [])

    def test_writing_the_watchdog_is_refused(self):
        obj = build("int app_main(int a) { *(volatile unsigned *)0x40058000u = 0; return a; }")
        e = errors(obj)
        self.assertTrue(any("writes 0x40058000" in m and "peripherals" in m for m in e), e)

    def test_an_address_built_in_two_instructions_is_followed(self):
        # gcc builds 0x40000000 as movs #1; lsls #30, with no literal to find.
        obj = build("int app_main(int a) { *(volatile unsigned *)0x40000000u = a; return 0; }")
        self.assertTrue(any("writes 0x40000000" in m for m in errors(obj)))

    def test_turning_interrupts_off_is_refused(self):
        obj = build('int app_main(int a) { __asm volatile("cpsid i"); return a; }')
        self.assertTrue(any(m.startswith("cpsid") for m in errors(obj)))

    def test_a_function_outside_the_abi_is_refused(self):
        obj = build("extern void flash_range_erase(unsigned, unsigned);\n"
                    "int app_main(int a) { flash_range_erase(0, 4096); return a; }")
        self.assertTrue(any("flash_range_erase" in m and "not in the ABI" in m for m in errors(obj)))

    def test_calling_into_the_boot_rom_is_refused(self):
        obj = build("int app_main(int a) { ((void (*)(void))0x00000101u)(); return a; }")
        self.assertTrue(any("calls 0x00000100" in m for m in errors(obj)), errors(obj))

    def test_the_os_s_ram_at_a_fixed_address_is_refused(self):
        obj = build("int app_main(int a) { return *(volatile int *)0x20001000u + a; }")
        self.assertTrue(any("0x20001000" in m and "OS's RAM" in m for m in errors(obj)))

    def test_float_constants_are_not_addresses(self):
        # 2.5f is 0x40200000, squarely in the peripheral range as a bit pattern.
        obj = build("float g;\nint app_main(int a) { g = a * 2.5f + 3.0f; return (int)g; }")
        self.assertEqual([m for m in errors(obj) if "fixed address" in m], [])

    def test_indexing_a_local_array_is_not_an_address(self):
        obj = build("int app_main(int a) { char b[64]; for (int i = 0; i < 64; i++) b[i] = (char)i;"
                    " fw_printf(b); return a; }")
        self.assertEqual([m for m in errors(obj) if "fixed address" in m], [])

    def test_the_limit_a_computed_address_is_not_caught(self):
        # Said in pkgcheck.py's header and in PACKAGES.md: an address computed at run
        # time from data the checker cannot see gets past it. This test exists so that
        # the claim is never quietly made stronger than the tool.
        obj = build("int app_main(int a) { *(volatile unsigned *)(unsigned)(fw_millis() | 0x40000000u) = 1;"
                    " return a; }")
        self.assertEqual([m for m in errors(obj) if "fixed address" in m], [])


if __name__ == "__main__":
    unittest.main()
