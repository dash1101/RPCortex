#!/usr/bin/env python3
"""tools/pkgcheck.py against packages compiled here, each built to do one thing.

Every case is real compiler output (arm-none-eabi-g++, the flags tools/pkgbuild.py
uses), for the RP2040 and, in Pkgcheck8, for the RP2350's armv8m target, so what is
tested is what the checker meets in a real package, including the constants a
compiler builds in two instructions and the float constants that look like
peripheral addresses. Skipped without the compiler.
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


V6 = ["-mcpu=cortex-m0plus"]
V8 = ["-mcpu=cortex-m33", "-mfloat-abi=softfp"]


def build(body, cpu=V6, prelude=PRELUDE):
    d = tempfile.mkdtemp()
    src, obj = os.path.join(d, "t.cpp"), os.path.join(d, "t.app")
    # Packages are C++ (rpc_app.h is), with the entry point unmangled.
    body = body.replace("int app_main(", 'extern "C" int app_main(')
    body = body.replace("extern void ", 'extern "C" void ')
    open(src, "w").write(prelude + body)
    r = subprocess.run([CC, "-x", "c++", "-c"] + cpu + ["-mthumb", "-Os",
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



@unittest.skipUnless(HAVE_CC, "needs arm-none-eabi-g++")
class Pkgcheck8(unittest.TestCase):
    """The armv8m target: Thumb-2 builds its constants differently, and has
    instructions an ARMv6-M package cannot contain at all."""

    def test_a_float_and_divide_package_passes(self):
        obj = build("float g; int app_main(int a) { g = a * 2.5f; fw_printf(\"%d\", a / (a + 3));"
                    " return (int)(g / 3.0f); }", V8)
        self.assertEqual(errors(obj), [])
        self.assertEqual(pkgcheck.code_target(pkgcheck.Elf(open(obj, "rb").read())), "armv8m")

    def test_writing_the_watchdog_is_refused(self):
        obj = build("int app_main(int a) { *(volatile unsigned *)0x40058000u = 0; return a; }", V8)
        self.assertTrue(any("writes 0x40058000" in m for m in errors(obj)), errors(obj))

    def test_an_address_built_with_movw_and_movt_is_followed(self):
        obj = build('int app_main(int a) { __asm volatile("movw r3, #0x8000\\n movt r3, #0x4005\\n'
                    ' str %0, [r3]" :: "r"(a) : "r3"); return 0; }', V8)
        self.assertTrue(any("writes 0x40058000" in m for m in errors(obj)), errors(obj))

    def test_a_store_pair_to_a_fixed_address_is_refused(self):
        obj = build('int app_main(int a) { __asm volatile("movw r3, #0x8000\\n movt r3, #0x4005\\n'
                    ' strd %0, %0, [r3, #8]" :: "r"(a) : "r3"); return 0; }', V8)
        self.assertTrue(any("writes 0x40058008" in m for m in errors(obj)), errors(obj))

    def test_a_coprocessor_is_refused(self):
        # The RP2350's GPIO coprocessor drives pins with no MPU in the way.
        obj = build('int app_main(int a) { __asm volatile("mcrr p0, #4, %0, %0, c0" :: "r"(a));'
                    ' return 0; }', V8)
        self.assertTrue(any(m.startswith("mcrr") for m in errors(obj)), errors(obj))

    def test_a_coprocessor_objdump_cannot_name_is_still_refused(self):
        # Some objdumps print `mrc p0` (a GPIO coprocessor read) as UNDEFINED for
        # this core, which the scan used to skip as data; newer ones name it. Either
        # way it must be refused: by its name, or from the encoding.
        obj = build('int app_main(int a) { unsigned v; __asm volatile("mrc p0, #0, %0, c0, c8" : "=r"(v));'
                    ' return (int)v + a; }', V8)
        self.assertTrue(any(m.startswith("mrc") or "coprocessor instruction (p0" in m for m in errors(obj)),
                        errors(obj))

    def test_changing_the_fpu_mode_is_refused(self):
        obj = build('int app_main(int a) { __asm volatile("vmsr fpscr, %0" :: "r"(a)); return 0; }', V8)
        self.assertTrue(any(m.startswith("vmsr") for m in errors(obj)), errors(obj))

    def test_a_non_secure_branch_is_refused(self):
        obj = build('int app_main(int a) { __asm volatile("bxns %0" :: "r"(a)); return 0; }',
                    V8 + ["-mcmse"])
        self.assertTrue(any(m.startswith("bxns") for m in errors(obj)), errors(obj))

    def test_a_header_that_claims_the_other_target_is_refused(self):
        # Written by hand rather than by RPC_APP_VER, which cannot get it wrong: an
        # RP2040 would take Thumb-2 code labelled armv6m and fault on it.
        hand = ('#include "rpc_app.h"\n__attribute__((section(".rpc_app_header"), used))\n'
                'const RpcAppHeader rpc_app_header = {RPC_APP_MAGIC, 1, 34, "t", "1.0", 0};\n')
        obj = build("int app_main(int a) { return a / 3; }", V8, prelude=hand)
        self.assertTrue(any("header says armv6m but the code is built for armv8m" in m
                            for m in errors(obj)), errors(obj))
        self.assertEqual(errors(build("int app_main(int a) { return a / 3; }", V6, prelude=hand)), [])

    def test_a_fat_package_is_checked_slice_by_slice(self):
        import fatapp
        good6 = open(build('int app_main(int a) { fw_printf("x"); return a; }'), "rb").read()
        good8 = open(build('int app_main(int a) { fw_printf("x"); return a; }', V8), "rb").read()
        bad8 = open(build("int app_main(int a) { *(volatile unsigned *)0x40058000u = 0; return a; }",
                          V8), "rb").read()
        d = tempfile.mkdtemp()
        fat = os.path.join(d, "t.app")
        open(fat, "wb").write(fatapp.pack([("armv6m", good6), ("armv8m", good8)]))
        self.assertEqual(errors(fat), [])
        open(fat, "wb").write(fatapp.pack([("armv6m", good6), ("armv8m", bad8)]))
        self.assertTrue(any("0x40058000" in m for m in errors(fat)), errors(fat))
        open(fat, "wb").write(fatapp.pack([("armv6m", good8)]))
        self.assertTrue(any("listed as armv6m is armv8m" in m for m in errors(fat)), errors(fat))
        blob = bytearray(fatapp.pack([("armv6m", good6), ("armv8m", good8)]))
        blob[-20] ^= 0xFF
        open(fat, "wb").write(bytes(blob))
        self.assertTrue(any("does not match its SHA-256" in m for m in errors(fat)), errors(fat))


class Model(unittest.TestCase):
    """The register model on a listing made by hand: the cases a compiler makes only
    in a large package, where they were found."""

    def scan(self, listing):
        lines = ["00000000 <app_main>:"] + listing
        old = pkgcheck.disassemble
        pkgcheck.disassemble = lambda path, section: lines
        try:
            findings = []

            class E:
                def word(self, sec, at):
                    return 0x51a0              # what the misread pool "load" would fetch

            pkgcheck.scan_code("x", E(), {"name": ".text"}, {}, findings)
            return [m for s, _w, m in findings if s == "error"]
        finally:
            pkgcheck.disassemble = old

    def test_a_call_forgets_the_scratch_registers(self):
        self.assertEqual(self.scan([
            "     100:\tmovs\tr3, #1",
            "     102:\tbl\t200 <app_main+0x200>",
            "     106:\tadds\tr3, #145",
            "     108:\tstr\tr0, [r3, #4]",
        ]), [])

    def test_an_instruction_taken_for_data_forgets_everything(self):
        # 0x10 "loads" the word at 0x1a0, so 0x1a0 counts as data; the real load there
        # must not leave r3 looking like the 1 from before it (tailnet 0.1, 0x195).
        self.assertEqual(self.scan([
            "      10:\tldr\tr5, [pc, #396]",
            "     19c:\tmovs\tr3, #1",
            "     19e:\tmovs\tr1, r5",
            "     1a0:\tldr\tr3, [sp, #32]",
            "     1a2:\tadds\tr3, #145",
            "     1a4:\tadds\tr3, #255",
            "     1a6:\tstr\tr0, [r3, #4]",
        ]), [])

    def test_a_constant_address_is_still_followed(self):
        e = self.scan([
            "     100:\tmovs\tr3, #1",
            "     102:\tlsls\tr3, r3, #30",
            "     104:\tstr\tr0, [r3, #0]",
        ])
        self.assertTrue(any("0x40000000" in m for m in e), e)

if __name__ == "__main__":
    unittest.main()
