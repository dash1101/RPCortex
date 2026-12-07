#!/usr/bin/env python3
"""pkgcheck: refuse a package that reaches past the ABI.

    tools/pkgcheck.py build/apps/greet.app [more.app ...]
    tools/pkgcheck.py build/apps/fat/greet.app  a fat package: every slice in it
    tools/pkgcheck.py --json x.app             one JSON object per package
    tools/pkgcheck.py --warnings-fail x.app    warnings fail it too

A package is a relocatable ARM object (.app) that the OS loads and links against its
ABI by name. On the RP2350 it then runs unprivileged inside a memory-protection
sandbox, so a stray write faults the package and nothing else. The RP2040 has no
such hardware: a package there runs with the OS's own privileges, and one write to
the watchdog, the flash controller or the interrupt controller can stop the board or
leave it unable to boot. This tool is the check before that can happen. The build
runs it on every package, and the package index refuses one that fails.

Both targets are checked (tools/pkgbuild.py builds armv6m and armv8m), and a fat
package (tools/fatapp.py) is checked slice by slice: each one must match its hash,
be the target the table says, and pass on its own. A WebAssembly slice goes to
tools/wasmcheck.py.

What it refuses (errors):
  * a header that names another processor than the code is built for;
  * undefined symbols that are not in the ABI (os/abi_symbols.txt);
  * relocation types the loader does not apply;
  * instructions no package needs: cpsid/cpsie (interrupts off for the whole board),
    msr (core registers), svc (supervisor calls are the loader's to build), bkpt;
    and in armv8m code, the coprocessor instructions (mcr, mrc, mcrr, mrrc, cdp, ldc,
    stc: the RP2350's GPIO, double-precision and redundancy coprocessors answer an
    unprivileged package, and the memory protection does not cover them), the
    Security Extension's sg, bxns and blxns, and vmsr (the FPU's modes, which are
    not kept per task);
  * a fixed address used as an address: a constant built or loaded into a register
    and then read, written or called through, when it points into the peripherals,
    the core's private registers, the flash controller, the OS's RAM or the boot ROM.
    A package gets every address it needs from the ABI or from its own relocations,
    so a hard-coded one is either a mistake or an attempt.

What it warns about: reads of peripheral registers and flash, udf (a deliberate trap),
wfi/wfe (putting the core to sleep), an indirect call through a computed pointer.

WHAT IT CANNOT DO, and nobody can: prove that native code never writes outside its
memory. An address can be computed at run time from anything (arithmetic, data read
from a file), and no static check follows every such path. This stops mistakes and
the plain kind of malice; a determined author can get past it. On the RP2040 the only
complete answer is not running untrusted native code at all (see PACKAGES.md,
"Untrusted packages"). The RP2350's sandbox is enforced by hardware and does not
depend on this tool.
"""
import argparse
import json
import os
import re
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
ABI_FILE = os.path.join(ROOT, "os", "abi_symbols.txt")
OBJDUMP = os.environ.get("OBJDUMP", "arm-none-eabi-objdump")   # the build passes its own

# What loader.cpp applies (loader-spike/firmware/loader.cpp, apply_one).
RELOCS = {0: "R_ARM_NONE", 2: "R_ARM_ABS32", 3: "R_ARM_REL32", 5: "R_ARM_ABS16",
          8: "R_ARM_ABS8", 10: "R_ARM_THM_CALL", 26: "R_ARM_GOT_BREL", 30: "R_ARM_THM_JUMP24",
          38: "R_ARM_TARGET1", 42: "R_ARM_PREL31", 47: "R_ARM_THM_MOVW_ABS_NC",
          48: "R_ARM_THM_MOVT_ABS", 102: "R_ARM_THM_JUMP11"}

# Fixed addresses, by what lives there on the RP2040 and RP2350. (lo, hi, name, how a
# read is treated, how a write or call is treated)
REGIONS = (
    (0x00000000, 0x00008000, "the boot ROM", "ok", "error"),
    (0x10000000, 0x14000000, "the flash (XIP)", "warn", "error"),
    (0x14000000, 0x20000000, "the flash controller", "error", "error"),
    (0x20000000, 0x20090000, "the OS's RAM", "error", "error"),
    (0x40000000, 0x60000000, "the peripherals", "warn", "error"),
    (0xD0000000, 0xD0001000, "the SIO block (core-to-core FIFO, spinlocks)", "warn", "error"),
    (0xE0000000, 0xE0100000, "the core's private registers (interrupts, MPU, reset)", "error", "error"),
)

FORBIDDEN = {
    "cpsid": "turns interrupts off for the whole board",
    "cpsie": "turns interrupts on behind the OS's back",
    "msr": "writes a core register (stack pointers, interrupt masks)",
    "svc": "makes a supervisor call; the loader builds the ones a package needs",
    "bkpt": "stops the core (a hard fault without a debugger attached)",
}
_COPRO = ("reaches a coprocessor: on the RP2350 the GPIO, double-precision and redundancy "
          "coprocessors answer unprivileged code and the sandbox does not cover them")
for _op in ("mcr", "mcr2", "mrc", "mrc2", "mcrr", "mcrr2", "mrrc", "mrrc2", "cdp", "cdp2",
            "ldc", "ldc2", "ldcl", "ldc2l", "stc", "stc2", "stcl", "stc2l"):
    FORBIDDEN[_op] = _COPRO
FORBIDDEN.update({
    "sg": "is a Secure Gateway: an entry point for code outside the OS",
    "bxns": "branches to the Non-secure state, which nothing on these boards runs",
    "blxns": "calls into the Non-secure state, which nothing on these boards runs",
    "vmsr": "changes the FPU's rounding and flush modes, which are not kept per task",
})
# Packages that do these things on purpose, by name, with the reason. Their findings
# are still printed; they do not fail. Nothing else gets in this way.
DELIBERATE = {
    "havoc": "fault injection: it writes to flash on purpose, to test what the OS does "
             "about it. A development package, never installed on a device in use.",
}

WARN_INSNS = {
    "udf": "a deliberate trap: the package stops with a fault when it gets there",
    "wfi": "puts the core to sleep; use fw_task_sleep_ms",
    "wfe": "puts the core to sleep; use fw_task_sleep_ms",
}


# --- a small ELF32 reader ------------------------------------------------------------

class Elf:
    def __init__(self, data):
        self.data = data
        if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
            raise ValueError("not a 32-bit little-endian ELF file")
        (self.type, self.machine, _v, _e, _ph, shoff, self.flags, _eh, _phes, _phn,
         shentsize, shnum, shstrndx) = struct.unpack_from("<HHIIIIIHHHHHH", data, 16)
        self.sections = []
        for i in range(shnum):
            name, typ, flags, addr, off, size, link, info, align, entsize = \
                struct.unpack_from("<IIIIIIIIII", data, shoff + i * shentsize)
            self.sections.append(dict(i=i, name_off=name, type=typ, flags=flags, off=off,
                                      size=size, link=link, info=info, entsize=entsize))
        strtab = self.sections[shstrndx]
        for s in self.sections:
            s["name"] = self.cstr(strtab["off"] + s["name_off"])

    def cstr(self, off):
        end = self.data.index(b"\0", off)
        return self.data[off:end].decode(errors="replace")

    def section(self, name):
        for s in self.sections:
            if s["name"] == name:
                return s
        return None

    def symbols(self):
        out = []
        for s in self.sections:
            if s["type"] != 2:                      # SHT_SYMTAB
                continue
            strtab = self.sections[s["link"]]
            for k in range(s["size"] // 16):
                name, value, size, info, other, shndx = struct.unpack_from(
                    "<IIIBBH", self.data, s["off"] + k * 16)
                out.append(dict(name=self.cstr(strtab["off"] + name) if name else "",
                                value=value, bind=info >> 4, type=info & 15, shndx=shndx))
        return out

    def relocations(self):
        """{section index: {offset: (type, symbol index)}} for every REL section."""
        out = {}
        for s in self.sections:
            if s["type"] != 9:                      # SHT_REL
                continue
            table = out.setdefault(s["info"], {})
            for k in range(s["size"] // 8):
                off, info = struct.unpack_from("<II", self.data, s["off"] + k * 8)
                table[off] = (info & 0xFF, info >> 8)
        return out

    def word(self, sec, off):
        if off + 4 > sec["size"] or sec["type"] == 8:          # NOBITS
            return None
        return struct.unpack_from("<I", self.data, sec["off"] + off)[0]


def load_abi(path=ABI_FILE):
    return {l.strip() for l in open(path) if l.strip() and not l.startswith("#")}


def region_of(value):
    for lo, hi, name, rd, wr in REGIONS:
        if lo <= value < hi:
            return name, rd, wr
    return None


# --- the disassembly pass --------------------------------------------------------------

INSN = re.compile(r"^\s*([0-9a-f]+):\s+([a-z][a-z0-9.]*)\s*(.*?)\s*(?:@.*)?$")
FUNC = re.compile(r"^[0-9a-f]+ <(.+)>:$")
REG = r"(r\d+|ip|lr|sp|fp|sl)"
NAMES = {"ip": "r12", "lr": "r14", "sp": "r13", "fp": "r11", "sl": "r10"}


def reg(r):
    return NAMES.get(r, r)


def disassemble(path, section):
    """The section's disassembly. Raises when objdump cannot be run or fails: an empty
    listing would pass every instruction check without having made one."""
    try:
        out = subprocess.run([OBJDUMP, "-d", "-M", "force-thumb", "--no-show-raw-insn",
                              "-j", section, path], capture_output=True, text=True)
    except OSError as e:
        raise RuntimeError("could not run %s (%s); the code was not checked" % (OBJDUMP, e))
    if out.returncode != 0:
        raise RuntimeError("%s failed on %s (%s); the code was not checked"
                           % (OBJDUMP, section, out.stderr.strip()[:200]))
    return out.stdout.splitlines()


BRANCH = re.compile(r"^(?:b|bl|beq|bne|bcs|bcc|bmi|bpl|bvs|bvc|bhi|bls|bge|blt|bgt|ble|bhs|blo|cbz|cbnz)$")


def where_of(func, at):
    return "%s+%#x" % (func, at)


def scan_code(path, elf, sec, relocs, findings):
    """Follow constants through registers, a function at a time and conservatively: any
    instruction that writes a register this does not model forgets what was in it, and
    everything is forgotten wherever a branch can land."""
    lines = disassemble(path, sec["name"])

    # First pass. Packages are built without ARM mapping symbols, so the disassembler
    # reads constant pools and tables inside the code as if they were instructions
    # (a pool word can decode as `svc`). The words the code loads as constants, and
    # every word the loader relocates, are data: skipped below.
    data, targets = set(), set()
    for off, (typ, _sym) in relocs.items():
        if typ in (2, 3, 26, 38, 42):                      # 32-bit data relocations
            data.update(range(off, off + 4))
    for line in lines:
        m = INSN.match(line)
        if not m:
            continue
        at, op, args = int(m.group(1), 16), m.group(2), m.group(3)
        lm = re.match(REG + r",\s*\[pc,\s*#(\d+)\]", args)
        if op.split(".")[0] == "ldr" and lm:
            lit = ((at + 4) & ~3) + int(lm.group(2))
            data.update(range(lit, lit + 4))
        # Thumb-2 loads its pool other ways too: a float or double constant with
        # vldr, a 64-bit one with ldrd, and with a negative offset. Missed, those
        # words read as instructions (cdp2, svc) in a package with its symbols
        # stripped, which is how the index sees it.
        pm = re.search(r"\[pc,\s*#(-?\d+)\]", args)
        base = op.split(".")[0]
        if pm and not lm and base in ("vldr", "ldrd", "ldr", "ldrh", "ldrb", "ldrsh", "ldrsb"):
            lit = ((at + 4) & ~3) + int(pm.group(1))
            wide = base == "ldrd" or (base == "vldr" and re.match(r"d\d+", args))
            data.update(range(lit, lit + (8 if wide else 4)))
        # And by address: `add rN, pc, #imm` (adr) points at a constant that is
        # then read through the register, typically a double with ldrd or vldr.
        am_ = re.match(REG + r",\s*pc,\s*#(\d+)$", args)
        if base in ("add", "addw", "adr") and am_:
            lit = ((at + 4) & ~3) + int(am_.group(2))
            data.update(range(lit, lit + 8))
        if BRANCH.match(op.split(".")[0]):
            tm = re.match(r"([0-9a-f]+)\b", args)
            if tm:
                targets.add(int(tm.group(1), 16))

    known = {}          # register -> constant value, only for values with no relocation
    func = "?"
    for line in lines:
        m = FUNC.match(line.strip())
        if m:
            func, known = m.group(1), {}
            continue
        und = re.match(r"^\s*([0-9a-f]+):.*UNDEFINED> instruction: 0x([0-9a-f]{8})\b", line)
        if und and int(und.group(1), 16) not in data:
            at = int(und.group(1), 16)
            # objdump does not decode coprocessors 0-7 for these cores and prints
            # them as UNDEFINED, which the next test would skip as data. An RP2350
            # executes them (whichever target the package was built for), so the
            # encoding is read here: a 32-bit coprocessor instruction is 111x11xx
            # in its first halfword, with the coprocessor in bits 8-11 of the
            # second; 10 and 11 are the FPU.
            v = int(und.group(2), 16)
            hw1, hw2 = v >> 16, v & 0xFFFF
            if (hw1 & 0xEC00) == 0xEC00 and ((hw2 >> 8) & 0xF) not in (10, 11):
                findings.append(("error", where_of(func, at),
                                 "a coprocessor instruction (p%d, %#010x): %s"
                                 % ((hw2 >> 8) & 0xF, v, _COPRO)))
        m = INSN.match(line)
        if not m:
            if "UNDEFINED" in line:
                known = {}
            continue
        at, op, args = int(m.group(1), 16), m.group(2), m.group(3)
        if at in data or "UNDEFINED" in line:
            # Forgetting is always safe. A word taken for data can be a real
            # instruction that happens to sit where a misread pool entry points (no
            # mapping symbols to tell them apart); skipped, it would leave what it
            # loads into a register looking like the constant from before it, and
            # that has refused a correct package (a stack store read as 0x195).
            known = {}
            continue
        if at in targets:
            known = {}
        base = op.split(".")[0]
        where = "%s+%#x" % (func, at)

        if base in FORBIDDEN:
            findings.append(("error", where, "%s: %s" % (op, FORBIDDEN[base])))
            continue
        if base in WARN_INSNS:
            findings.append(("warn", where, "%s: %s" % (op, WARN_INSNS[base])))
            continue

        # Constants into registers: a PC-relative literal load with no relocation on
        # the literal, a move of an immediate, and the shifts and adds that build a
        # larger one (movs r3, #1; lsls r3, r3, #30 is 0x40000000).
        lm = re.match(REG + r",\s*\[pc,\s*#(\d+)\]", args)
        if base == "ldr" and lm:
            lit = ((at + 4) & ~3) + int(lm.group(2))
            r = reg(lm.group(1))
            v = elf.word(sec, lit)
            if v is None or lit in relocs:
                known.pop(r, None)
            else:
                known[r] = v
            continue
        mm = re.match(REG + r",\s*#(-?\d+)$", args)
        if base in ("movs", "mov") and mm:
            known[reg(mm.group(1))] = int(mm.group(2)) & 0xFFFFFFFF
            continue
        # Thumb-2 (armv8m) builds a 32-bit constant in two halves: movw sets the low
        # 16 bits and clears the rest, movt replaces the top 16. A half the loader
        # relocates is an address of the package's own, not a constant.
        if base in ("movw", "movt") and mm:
            r, v = reg(mm.group(1)), int(mm.group(2)) & 0xFFFF
            if at in relocs:
                known.pop(r, None)
            elif base == "movw":
                known[r] = v
            elif r in known:
                known[r] = (known[r] & 0xFFFF) | (v << 16)
            else:
                known.pop(r, None)
            continue
        sm = re.match(REG + r",\s*" + REG + r",\s*#(\d+)$", args)
        if base in ("lsls", "lsl", "adds", "add", "subs", "sub", "orrs") and sm:
            d, s, imm = reg(sm.group(1)), reg(sm.group(2)), int(sm.group(3))
            if s in known:
                v = known[s]
                v = {"lsls": v << imm, "lsl": v << imm, "adds": v + imm, "add": v + imm,
                     "subs": v - imm, "sub": v - imm, "orrs": v | imm}[base] & 0xFFFFFFFF
                known[d] = v
            else:
                known.pop(d, None)
            continue
        tm = re.match(REG + r",\s*#(\d+)$", args)
        if base in ("adds", "subs") and tm:
            d = reg(tm.group(1))
            if d in known:
                v = known[d] + (int(tm.group(2)) if base == "adds" else -int(tm.group(2)))
                known[d] = v & 0xFFFFFFFF
            continue

        # Uses as an address.
        am = re.match(REG + r",\s*\[" + REG + r"(?:,\s*(?:#(-?\d+)|" + REG + r"))?\]", args)
        if am and base[:3] in ("ldr", "str"):
            b, idx = reg(am.group(2)), am.group(4)
            # [base, index]: an address only when both are known.
            if b in known and (idx is None or reg(idx) in known):
                off = known[reg(idx)] if idx else int(am.group(3) or 0)
                addr = (known[b] + off) & 0xFFFFFFFF
                hit = region_of(addr)
                if hit:
                    name, rd, wr = hit
                    sev = wr if base.startswith("str") else rd
                    if sev != "ok":
                        findings.append((sev, where, "%s %#010x, a fixed address in %s"
                                         % ("writes" if base.startswith("str") else "reads",
                                            addr, name)))
        dm = re.match(REG + r",\s*" + REG + r",\s*\[" + REG + r"(?:,\s*#(-?\d+))?\]", args)
        if dm and base in ("ldrd", "strd") and reg(dm.group(3)) in known:
            addr = (known[reg(dm.group(3))] + int(dm.group(4) or 0)) & 0xFFFFFFFF
            hit = region_of(addr)
            if hit:
                name, rd, wr = hit
                sev = wr if base == "strd" else rd
                if sev != "ok":
                    findings.append((sev, where, "%s %#010x, a fixed address in %s"
                                     % ("writes" if base == "strd" else "reads", addr, name)))
        if base in ("ldm", "ldmia", "stm", "stmia"):
            bm = re.match(REG, args)
            if bm and reg(bm.group(1)) in known:
                addr = known[reg(bm.group(1))]
                hit = region_of(addr)
                if hit:
                    findings.append((hit[2] if base.startswith("st") else hit[1], where,
                                     "%s at %#010x, a fixed address in %s" % (base, addr, hit[0])))
        if base in ("blx", "bx"):
            rm = re.match(REG + "$", args)
            if rm:
                r = reg(rm.group(1))
                if r in known:
                    addr = known[r] & ~1
                    hit = region_of(addr)
                    findings.append(("error", where, "calls %#010x, a fixed address%s"
                                     % (addr, " in " + hit[0] if hit else "")))
                elif base == "blx":
                    findings.append(("info", where, "calls through a pointer"))

        # A call may change r0-r3, r12 and lr (the AAPCS's caller-saved registers).
        if base in ("bl", "blx"):
            for r in ("r0", "r1", "r2", "r3", "r12", "r14"):
                known.pop(r, None)
        # Anything else that writes its first register forgets it; a branch out of
        # the straight line forgets everything, since the next instruction may be
        # reached from elsewhere.
        first = re.match(REG + r"\b", args)
        if first and not base.startswith(("str", "cmp", "cmn", "tst", "push")):
            known.pop(reg(first.group(1)), None)
        if base in ("b", "bx", "pop") or base.startswith(("b", "cb")) and base not in ("bic", "bics", "bl"):
            known = {}


# The processor the code was compiled for, from the build attributes (Tag_CPU_name,
# compared without regard to case: GCC writes "6S-M" for cortex-m0plus and "8-M.MAIN"
# for cortex-m33), against the target its header claims.
CODE_ARCH = ((b"8-M.MAIN", "armv8m"), (b"8-M.BASE", None), (b"7E-M", None), (b"7-M", None),
             (b"6S-M", "armv6m"), (b"6-M", "armv6m"))


def code_target(elf):
    s = elf.section(".ARM.attributes")
    if not s:
        return "unknown"
    blob = elf.data[s["off"]:s["off"] + s["size"]].upper()
    for tag, target in CODE_ARCH:
        if tag in blob:
            return target or tag.decode()
    return "unknown"


def header_target(elf):
    s = elf.section(".rpc_app_header")
    if not s or s["size"] < 48:
        return None
    flags, = struct.unpack_from("<I", elf.data, s["off"] + 44)
    return {0: "armv6m", 1: "armv8m"}.get((flags >> 16) & 0xF, "unknown")


def check(path, abi=None):
    abi = abi if abi is not None else load_abi()
    data = open(path, "rb").read()
    if data[:4] == b"RPCF":
        return check_fat(path, data, abi)
    findings = []
    try:
        elf = Elf(data)
    except ValueError as e:
        return [("error", "-", str(e))]
    if elf.type != 1:
        findings.append(("error", "-", "not a relocatable object (ELF type %d); a package is "
                         "built with rpc_add_app" % elf.type))
    if elf.machine != 40:
        findings.append(("error", "-", "not ARM code (machine %d)" % elf.machine))
    if not elf.section(".rpc_app_header"):
        findings.append(("error", "-", "no .rpc_app_header: not built with RPC_APP_VER"))
    else:
        # The loader decides from the header which boards may run it; the code has
        # to be what the header says, or an RP2040 loads Thumb-2 it cannot execute.
        claimed, built = header_target(elf), code_target(elf)
        if claimed != built:
            findings.append(("error", "-", "the header says %s but the code is built for %s"
                             % (claimed, built)))

    syms = elf.symbols()
    for s in syms:
        if s["shndx"] == 0 and s["name"] and s["bind"] in (1, 2):   # UND, GLOBAL or WEAK
            if s["name"] not in abi:
                findings.append(("error", "-", "uses %s, which is not in the ABI "
                                 "(os/abi_symbols.txt)" % s["name"]))

    rels = elf.relocations()
    for secidx, table in rels.items():
        for off, (typ, _sym) in table.items():
            if typ not in RELOCS:
                findings.append(("error", "%s+%#x" % (elf.sections[secidx]["name"], off),
                                 "relocation type %d, which the loader does not apply" % typ))

    for s in elf.sections:
        if s["type"] == 1 and s["flags"] & 0x4 and s["size"]:        # PROGBITS, EXECINSTR
            try:
                scan_code(path, elf, s, rels.get(s["i"], {}), findings)
            except RuntimeError as e:
                findings.append(("error", s["name"], str(e)))
    return findings


def check_fat(path, data, abi):
    """Every slice of a fat package, each named by its target."""
    sys.path.insert(0, HERE)
    import fatapp
    import tempfile
    try:
        slices = fatapp.parse(data)
    except fatapp.FatError as e:
        return [("error", "-", str(e))]
    findings = []
    for target, off, size, _digest in slices:
        try:
            blob = fatapp.slice_bytes(data, target)
        except fatapp.FatError as e:
            findings.append(("error", target, str(e)))
            continue
        got = fatapp.thin_target(blob)
        if got != target:
            findings.append(("error", target, "the slice listed as %s is %s" % (target, got or "neither an .app nor a module")))
            continue
        if target == "wasm":
            import wasmcheck
            with tempfile.NamedTemporaryFile(suffix=".wasm", delete=False) as t:
                t.write(blob)
            try:
                res = wasmcheck.check(t.name, wasmcheck.load_api())
            finally:
                os.remove(t.name)
            findings += [("error", "wasm", m) for m in res["errors"]]
            findings += [("warn", "wasm", m) for m in res["warnings"]]
            continue
        # objdump reads a file; the slice keeps the fat file's name so DELIBERATE
        # still knows it.
        d = tempfile.mkdtemp()
        p = os.path.join(d, os.path.basename(path))
        try:
            open(p, "wb").write(blob)
            findings += [(sev, "%s:%s" % (target, w), m) for sev, w, m in check(p, abi)]
        finally:
            os.remove(p)
            os.rmdir(d)
    return findings


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("apps", nargs="+")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--warnings-fail", action="store_true")
    ap.add_argument("--quiet", action="store_true", help="say nothing about a package that passes")
    a = ap.parse_args(argv)
    abi = load_abi()
    bad = False
    for path in a.apps:
        f = check(path, abi)
        errors = [x for x in f if x[0] == "error"]
        warns = [x for x in f if x[0] == "warn"]
        fails = bool(errors) or (a.warnings_fail and bool(warns))
        stem = os.path.splitext(os.path.basename(path))[0]
        if fails and stem in DELIBERATE:
            if not a.json:
                print("%s: allowed (%s)" % (os.path.basename(path), DELIBERATE[stem]))
                for sev, where, msg in f:
                    if sev != "info":
                        print("  %-5s %-28s %s" % (sev, where, msg))
            continue
        bad |= fails
        if a.json:
            print(json.dumps({"package": path, "ok": not fails,
                              "findings": [dict(severity=s, where=w, what=m) for s, w, m in f]}))
            continue
        name = os.path.basename(path)
        if not errors and not warns:
            if not a.quiet:
                print("%s: ok" % name)
            continue
        print("%s: %s" % (name, "REFUSED" if fails else "ok, with warnings"))
        for sev, where, msg in f:
            if sev == "info":
                continue
            print("  %-5s %-28s %s" % (sev, where, msg))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
