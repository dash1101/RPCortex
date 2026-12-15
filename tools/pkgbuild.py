#!/usr/bin/env python3
"""Build a package for every kind of board, from one source.

    tools/pkgbuild.py path/to/myapp            every target, and a fat file
    tools/pkgbuild.py myapp --targets armv6m   one target only
    tools/pkgbuild.py myapp --wasm myapp.wasm  put a WebAssembly build in the fat file too
    tools/pkgbuild.py targets                  the targets this tool knows

A package is C++ (and optionally C) written against os/include/rpc_app.h. This
compiles it once per processor, checks each build the way the package index does,
and writes:

    myapp/build/armv6m/<name>.app   Cortex-M0+: runs on every Pico (RP2040 and RP2350)
    myapp/build/armv8m/<name>.app   Cortex-M33: the RP2350 boards, faster there
    myapp/build/<name>.app          the fat file: both of the above in one
                                    (tools/fatapp.py), for `rpc install` or
                                    `pkg install` on any board

and beside each build a <name>.dbg, the same object with its symbol names, for
objdump and addr2line. The targets build at the same time, so two cost about
what one does.

The app directory holds the sources: every *.cpp in it is compiled. Settings that
belong to the app go in pkgbuild.json there, so they travel with it:

    {
      "name": "myapp",              default: the directory's name
      "targets": ["armv6m"],        opt out of a target (default: all of them)
      "pic": false,                 position-independent, for the RP2350's flash slot
      "gc": false,                  drop what nothing reaches (for a bundled library)
      "c_sources": ["lib/x.c"],     C files, relative to the app directory
      "fast": ["lib/x.c"],          of those, the ones compiled at -O2
      "flags": ["-DFOO=1"],         extra compiler flags for every file
      "wasm": "myapp.wasm"          a WebAssembly build to carry in the fat file,
                                    or true: build one from these sources
                                    (tools/pkgwasm.py; needs wasi-sdk)
    }

Command-line options override the file. The firmware's own packages are built by
this same tool, from rpc_add_app in os/CMakeLists.txt, one target per make job.

WHAT IT NEEDS: arm-none-eabi-gcc on the PATH (or --toolchain DIR, or
PICO_TOOLCHAIN_PATH), Python 3, and an RPCortex-v2 checkout, which is where this
file lives: the headers in os/include, the ABI list and the checkers. Nothing else
of the firmware is used.

The target table below is the only place the per-target compiler flags are
written down.
"""
import argparse
import concurrent.futures as cf
import glob
import json
import os
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
TREE = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import fatapp  # noqa: E402

# --- the targets ----------------------------------------------------------------------
#
# armv6m first: it is the portable build (the RP2350's ARMv8-M runs ARMv6-M code),
# the one the repository lists as the package's own URL, and the one older firmware
# installs. Its flags are exactly what every package was built with before there was
# a second target, so its bytes are unchanged.
#
# armv8m is the same source for the Cortex-M33: Thumb-2, hardware divide, the long
# multiplies and the DSP instructions inline instead of a supervisor call to a
# firmware helper for each, and the single-precision FPU. -mfloat-abi=softfp, not
# hard: the FPU does the arithmetic, but every call passes floats in core registers,
# which is what the firmware (Pico SDK default for the RP2350) and the compiler's
# helper functions expect. Nothing in the ABI changes meaning.
#
# -fno-jump-tables stays on both. On ARMv6-M a switch table needs a libgcc helper
# the firmware does not export; on ARMv8-M it would be a tbb/tbh table inline in the
# code, which tools/pkgcheck.py would then read as instructions.
TARGETS = {
    "armv6m": {
        "cpu": ["-mthumb", "-mcpu=cortex-m0plus"],
        "boards": "every Pico (RP2040 and RP2350)",
    },
    "armv8m": {
        "cpu": ["-mthumb", "-mcpu=cortex-m33", "-mfloat-abi=softfp"],
        "boards": "Pico 2 and Pico 2 W (RP2350)",
    },
}
ORDER = ["armv6m", "armv8m"]

CXX_FLAGS = ["-Os", "-std=c++17", "-fno-exceptions", "-fno-rtti", "-fno-common",
             "-fno-jump-tables", "-fno-use-cxa-atexit"]
C_FLAGS = ["-Os", "-std=gnu11", "-fno-common", "-fno-jump-tables"]
PIC_FLAGS = ["-fPIC", "-msingle-pic-base", "-mno-pic-data-is-text-relative"]
GC_FLAGS = ["-ffunction-sections", "-fdata-sections"]


class BuildError(Exception):
    pass


class Tools:
    """Where the compiler and the checkers are."""

    def __init__(self, toolchain=None, cxx=None, cc=None, ld=None, nm=None,
                 objdump=None, objcopy=None, tree=TREE):
        def find(name, given):
            if given:
                return given
            for d in (toolchain, os.path.join(os.environ.get("PICO_TOOLCHAIN_PATH", ""), "bin")):
                if d and os.path.exists(os.path.join(d, name)):
                    return os.path.join(d, name)
            return shutil.which(name) or name
        self.cxx = find("arm-none-eabi-g++", cxx)
        self.cc = find("arm-none-eabi-gcc", cc)
        self.ld = find("arm-none-eabi-ld", ld)
        self.nm = find("arm-none-eabi-nm", nm)
        self.objdump = find("arm-none-eabi-objdump", objdump)
        self.objcopy = find("arm-none-eabi-objcopy", objcopy)
        os_dir = os.path.join(tree, "os")
        self.include = os.path.join(os_dir, "include")
        self.partial_ld = os.path.join(os_dir, "apps_partial.ld")
        self.gc_ld = os.path.join(os_dir, "apps_gc.ld")
        api = os.path.join(os_dir, "api.cpp")
        self.exports = api if os.path.exists(api) else os.path.join(os_dir, "abi_symbols.txt")
        self.checkapp = os.path.join(os_dir, "tools_checkapp.py")
        self.checkuniq = os.path.join(os_dir, "tools_checkuniq.py")
        self.packapp = os.path.join(os_dir, "tools_packapp.py")
        self.pkgcheck = os.path.join(tree, "tools", "pkgcheck.py")

    def missing(self):
        out = [p for p in (self.include, self.partial_ld, self.exports, self.checkapp,
                           self.packapp, self.pkgcheck) if not os.path.exists(p)]
        if not shutil.which(self.cxx) and not os.path.exists(self.cxx):
            out.append(self.cxx + " (the ARM compiler; install arm-none-eabi-gcc or pass --toolchain)")
        return out


def run(cmd, env=None):
    r = subprocess.run(cmd, capture_output=True, text=True, env=env)
    if r.returncode != 0:
        raise BuildError("%s\n%s%s" % (" ".join(cmd), r.stdout, r.stderr))
    return r.stdout


def build_target(target, name, sources, out, tools, pic=False, gc=False, c_sources=(),
                 fast=(), flags=(), checkuniq=False, jobs=1, objdir=None):
    """Build one target into `out` (the packed .app) and `out` with .dbg (full symbols).

    The steps are the ones rpc_add_app always ran, in the same order and with the
    same flags, so the armv6m build is byte for byte what it was."""
    if target not in TARGETS:
        raise BuildError("unknown target %s (known: %s)" % (target, ", ".join(ORDER)))
    cpu = TARGETS[target]["cpu"]
    inc = "-I" + tools.include
    cxxflags = cpu + CXX_FLAGS + [inc] + (PIC_FLAGS if pic else []) + (GC_FLAGS if gc else []) + list(flags)
    cflags = cpu + C_FLAGS + [inc] + (GC_FLAGS if gc else []) + list(flags)
    sources = sorted(sources)
    if not sources:
        raise BuildError("%s: no .cpp files" % name)
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    # The unpacked object is written where the package goes, checked there, and
    # replaced by the packed one: the checkers name the file they read, and
    # pkgcheck's DELIBERATE list goes by that name.
    raw = out
    if len(sources) == 1 and not c_sources and not gc:
        run([tools.cxx] + cxxflags + ["-c", sources[0], "-o", raw])
    else:
        # Each file into <name>.d/, then folded into one object (ld -r). The object
        # list is in the same order every time, so the package is reproducible.
        d = objdir or os.path.splitext(out)[0] + ".d"
        os.makedirs(d, exist_ok=True)
        jobs_list = []
        for src in sources:
            stem = os.path.splitext(os.path.basename(src))[0]
            jobs_list.append(([tools.cxx] + cxxflags + ["-c", src, "-o", os.path.join(d, stem + ".o")],
                              os.path.join(d, stem + ".o")))
        for src, rel in c_sources:
            # C sources keep their directory in the object's name: a library has
            # files of the same name in different directories.
            stem = rel.replace("/", "_").replace(".", "_")
            opt = ["-O2"] if src in fast else []
            o = os.path.join(d, "c_" + stem + ".o")
            jobs_list.append(([tools.cc] + cflags + opt + ["-c", src, "-o", o], o))
        if jobs > 1:
            with cf.ThreadPoolExecutor(jobs) as ex:
                for f in [ex.submit(run, cmd) for cmd, _ in jobs_list]:
                    f.result()
        else:
            for cmd, _ in jobs_list:
                run(cmd)
        objs = [o for _, o in jobs_list]
        if gc:
            gc_obj = os.path.join(d, "gc.o")
            run([tools.ld, "-r", "--gc-sections", "-u", "app_main", "--force-group-allocation",
                 "-T", tools.gc_ld, "-o", gc_obj] + objs)
            objs = [gc_obj]
        run([tools.ld, "-r", "--force-group-allocation", "-T", tools.partial_ld, "-o", raw] + objs)

    # Every symbol resolves against the ABI, and no constructor needs running.
    run([sys.executable, tools.checkapp, raw, tools.exports, tools.nm])
    if checkuniq and os.path.exists(tools.checkuniq):
        run([sys.executable, tools.checkuniq])
    # It reaches the hardware only through the ABI (tools/pkgcheck.py).
    env = dict(os.environ, OBJDUMP=tools.objdump)
    run([sys.executable, tools.pkgcheck, "--quiet", raw], env=env)
    # Then smaller: names the loader never reads are dropped (tools_packapp.py).
    dbg = os.path.splitext(out)[0] + ".dbg"
    shutil.copyfile(raw, dbg)
    run([sys.executable, tools.packapp, dbg, out, tools.objcopy])
    return out


def make_fat(out, slices):
    """`slices` is {target: path}. Every build must be the same package."""
    blobs, who = [], set()
    for t in ORDER + sorted(set(slices) - set(ORDER)):
        if t not in slices:
            continue
        data = open(slices[t], "rb").read()
        blobs.append((t, data))
        got = fatapp.thin_target(data)
        if got != t:
            raise BuildError("%s is a %s build, not %s" % (slices[t], got or "unknown", t))
        if t != "wasm":
            who.add(_app_name_version(data))
    if len(who) > 1:
        raise BuildError("the builds are of different packages: %s" % sorted(who))
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    tmp = out + ".tmp"
    open(tmp, "wb").write(fatapp.pack(blobs))
    os.replace(tmp, out)
    return out


def _app_name_version(data):
    import struct
    shoff, = struct.unpack_from("<I", data, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 0x2E)
    secs = [struct.unpack_from("<IIIIII", data, shoff + i * shentsize) for i in range(shnum)]
    stroff = secs[shstrndx][4]
    for nm, _t, _f, _a, off, size in secs:
        if data[stroff + nm:data.index(b"\0", stroff + nm)] == b".rpc_app_header":
            return (data[off + 8:off + 32].split(b"\0")[0].decode(),
                    data[off + 32:off + 44].split(b"\0")[0].decode())
    return ("?", "?")


def text_size(path, tools):
    """Code and read-only data, from the section table (what `size` calls text)."""
    import struct
    data = open(path, "rb").read()
    shoff, = struct.unpack_from("<I", data, 0x20)
    shentsize, shnum, _ = struct.unpack_from("<HHH", data, 0x2E)
    total = 0
    for i in range(shnum):
        _n, typ, flags, _a, _o, size = struct.unpack_from("<IIIIII", data, shoff + i * shentsize)
        if typ == 1 and flags & 2 and not flags & 1:          # PROGBITS, ALLOC, not WRITE
            total += size
    return total


def footprint(path):
    """What a package costs in RAM while it runs, from its sections and header flags:
    {"data", "bss", "stack", "heap", "total"} in bytes. data and bss are the writable
    sections (the GOT included). The stack is the 3 KB task stack plus the 8 KB the
    firmware reserves under a package call, as apps.cpp sizes it. The heap is the
    sandbox arena: 12 KB by default, RPC_APP_HEAP_KB when asked for, a token 256 bytes
    with RPC_APP_F_NO_HEAP (and an RP2040 shares the ordinary heap, so this is what it
    could take, not what it holds)."""
    import struct
    data = open(path, "rb").read()
    shoff, = struct.unpack_from("<I", data, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 0x2E)
    secs = [struct.unpack_from("<IIIIII", data, shoff + i * shentsize) for i in range(shnum)]
    stroff = secs[shstrndx][4]
    init = bss = 0
    flags = 0
    for nm, typ, fl, _a, off, size in secs:
        name = data[stroff + nm:data.index(b"\0", stroff + nm)]
        if name == b".rpc_app_header":
            flags, = struct.unpack_from("<I", data, off + 44)
        if fl & 2 and fl & 1:                                  # ALLOC and WRITE
            if typ == 8:
                bss += size                                    # NOBITS
            else:
                init += size
    kb = (flags >> 8) & 0xFF
    heap = 256 if flags & 4 else (kb * 1024 if kb else 12 * 1024)
    stack = 3072 + 8192
    return {"data": init, "bss": bss, "stack": stack, "heap": heap, "total": init + bss + stack + heap}


# Advisory: what one package may take before it crowds the board. A Pico W has about
# 71 KB of heap free once the network is up (measured, see AGENTS.md notes), and the OS
# needs most of that; the RP2350 boards carve a sandbox block per call.
FOOTPRINT_WARN = {"armv6m": 40 * 1024, "armv8m": 96 * 1024}


def footprint_warning(target, fp):
    limit = FOOTPRINT_WARN.get(target)
    if limit and fp["total"] > limit:
        return "%s: %d KB of RAM while running; over the %d KB this target is advised to stay under" % (
            target, (fp["total"] + 1023) // 1024, limit // 1024)
    return None


# --- the standalone command -------------------------------------------------------------

def load_settings(app_dir):
    path = os.path.join(app_dir, "pkgbuild.json")
    if not os.path.exists(path):
        return {}
    try:
        cfg = json.load(open(path))
    except ValueError as e:
        raise BuildError("%s: %s" % (path, e))
    known = {"name", "targets", "pic", "gc", "c_sources", "fast", "flags", "wasm"}
    extra = set(cfg) - known
    if extra:
        raise BuildError("%s: unknown settings %s (known: %s)"
                         % (path, ", ".join(sorted(extra)), ", ".join(sorted(known))))
    return cfg


def build_app(app_dir, out_dir=None, targets=None, wasm=None, jobs=None, fat=True,
              tools=None, quiet=False, **over):
    """Every target of the app in `app_dir`, in parallel, then the fat file. Returns
    {target: path, "fat": path}."""
    app_dir = os.path.abspath(app_dir)
    cfg = load_settings(app_dir)
    cfg.update({k: v for k, v in over.items() if v is not None})
    name = cfg.get("name") or os.path.basename(app_dir.rstrip("/"))
    want = targets or cfg.get("targets") or ORDER
    for t in want:
        if t not in TARGETS:
            raise BuildError("unknown target %s (known: %s)" % (t, ", ".join(ORDER)))
    tools = tools or Tools()
    gone = tools.missing()
    if gone:
        raise BuildError("missing: " + "; ".join(gone))
    sources = sorted(glob.glob(os.path.join(app_dir, "*.cpp")))
    c_sources = [(os.path.join(app_dir, c), c) for c in cfg.get("c_sources", [])]
    fast = {os.path.join(app_dir, c) for c in cfg.get("fast", [])}
    out_dir = os.path.abspath(out_dir or os.path.join(app_dir, "build"))
    jobs = jobs or os.cpu_count() or 2
    per = max(1, jobs // len(want))
    results = {}
    t0 = time.time()
    with cf.ThreadPoolExecutor(len(want)) as ex:
        futs = {t: ex.submit(build_target, t, name, sources,
                             os.path.join(out_dir, t, name + ".app"), tools,
                             pic=bool(cfg.get("pic")), gc=bool(cfg.get("gc")),
                             c_sources=c_sources, fast=fast, flags=cfg.get("flags", []),
                             jobs=per)
                for t in want}
        for t, f in futs.items():
            results[t] = f.result()
    wasm = wasm or cfg.get("wasm")
    if wasm is True:
        import pkgwasm
        try:
            wasm = pkgwasm.build_wasm(None, sources, os.path.join(out_dir, "wasm", name + ".wasm"),
                                      c_sources=[p for p, _ in c_sources], flags=cfg.get("flags", []))
        except pkgwasm.BuildError as e:
            raise BuildError(str(e))
    if wasm:
        wasm = os.path.join(app_dir, wasm) if not os.path.isabs(wasm) else wasm
        if open(wasm, "rb").read(4) != b"\0asm":
            raise BuildError("%s is not a WebAssembly module" % wasm)
        results["wasm"] = wasm
    if fat:
        results["fat"] = make_fat(os.path.join(out_dir, name + ".app"),
                                  {t: p for t, p in results.items()})
    if not quiet:
        print("%s, built in %.1f s:" % (name, time.time() - t0))
        for t in want:
            p = results[t]
            print("  %-7s %7d bytes  (%d of code)  %s" % (t, os.path.getsize(p), text_size(p, tools),
                                                         os.path.relpath(p)))
            fp = footprint(p)
            print("          RAM while running: %d bytes (data %d, bss %d, stack %d, heap %d)"
                  % (fp["total"], fp["data"], fp["bss"], fp["stack"], fp["heap"]))
            w = footprint_warning(t, fp)
            if w:
                print("          warning: " + w)
        if "wasm" in results:
            print("  %-7s %7d bytes  %s" % ("wasm", os.path.getsize(results["wasm"]),
                                           os.path.relpath(results["wasm"])))
        if fat:
            print("  %-7s %7d bytes  %s   <- install this one on any board"
                  % ("fat", os.path.getsize(results["fat"]), os.path.relpath(results["fat"])))
    return results


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv[:1] == ["targets"]:
        for t in ORDER:
            print(t)
        return 0
    if argv[:1] == ["build-target"]:
        # One target, as os/CMakeLists.txt's rpc_add_app calls it.
        ap = argparse.ArgumentParser(prog="pkgbuild.py build-target")
        ap.add_argument("--target", required=True)
        ap.add_argument("--name", required=True)
        ap.add_argument("--out", required=True)
        ap.add_argument("--objdir")
        ap.add_argument("--src", nargs="*", default=[])
        ap.add_argument("--c-src", nargs="*", default=[], help="file=relative name")
        ap.add_argument("--fast", nargs="*", default=[])
        ap.add_argument("--flags", nargs="*", default=[])
        ap.add_argument("--pic", action="store_true")
        ap.add_argument("--gc", action="store_true")
        ap.add_argument("--checkuniq", action="store_true")
        ap.add_argument("--jobs", type=int, default=1)
        for t in ("cxx", "cc", "ld", "nm", "objdump", "objcopy"):
            ap.add_argument("--" + t)
        a = ap.parse_args(argv[1:])
        tools = Tools(cxx=a.cxx, cc=a.cc, ld=a.ld, nm=a.nm, objdump=a.objdump, objcopy=a.objcopy)
        # Flags arrive as one argument each, prefixed by = so that argparse does not
        # take "-DX" for an option of its own.
        flags = [f[1:] if f.startswith("=") else f for f in a.flags]
        c_sources = [tuple(s.split("=", 1)) for s in a.c_src]
        try:
            build_target(a.target, a.name, a.src, a.out, tools, pic=a.pic, gc=a.gc,
                         c_sources=c_sources, fast=set(a.fast), flags=flags,
                         checkuniq=a.checkuniq, jobs=a.jobs, objdir=a.objdir)
        except BuildError as e:
            print("pkgbuild: %s (%s): %s" % (a.name, a.target, e), file=sys.stderr)
            return 1
        return 0
    if argv[:1] == ["fat"]:
        ap = argparse.ArgumentParser(prog="pkgbuild.py fat")
        ap.add_argument("-o", "--out", required=True)
        ap.add_argument("slices", nargs="+", help="target=file")
        a = ap.parse_args(argv[1:])
        try:
            make_fat(a.out, dict(s.split("=", 1) for s in a.slices))
        except (BuildError, fatapp.FatError, OSError) as e:
            print("pkgbuild: %s" % e, file=sys.stderr)
            return 1
        return 0

    ap = argparse.ArgumentParser(
        description="Build an RPCortex package for every board from one source.",
        epilog="Settings that belong to the app go in pkgbuild.json in its directory.")
    ap.add_argument("app", help="the app's directory (its *.cpp files are the package)")
    ap.add_argument("-o", "--out", help="where the builds go (default: <app>/build)")
    ap.add_argument("--name", help="the package's file name (default: the directory's)")
    ap.add_argument("--targets", help="comma-separated, from: " + ", ".join(ORDER))
    ap.add_argument("--wasm", help="a WebAssembly build of the same app, carried in the fat file")
    ap.add_argument("--pic", action="store_true", default=None)
    ap.add_argument("--gc", action="store_true", default=None)
    ap.add_argument("--no-fat", action="store_true", help="the per-target builds only")
    ap.add_argument("--toolchain", help="the directory holding arm-none-eabi-gcc")
    ap.add_argument("-j", "--jobs", type=int)
    a = ap.parse_args(argv)
    try:
        build_app(a.app, out_dir=a.out, targets=a.targets.split(",") if a.targets else None,
                  wasm=a.wasm, jobs=a.jobs, fat=not a.no_fat, tools=Tools(toolchain=a.toolchain),
                  name=a.name, pic=a.pic, gc=a.gc)
    except (BuildError, fatapp.FatError, OSError) as e:
        print("pkgbuild: %s" % e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
