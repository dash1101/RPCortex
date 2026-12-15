#!/usr/bin/env python3
"""pkgwasm: a native package's sources, built as a WebAssembly app.

    tools/pkgwasm.py os/apps/calc                      calc/build/wasm/calc.wasm
    tools/pkgwasm.py os/apps/gzip -o gzip.wasm --c-src gzcore.c uzlib/crc32.c ...
    tools/pkgwasm.py --have-compiler                   exit 0 when a wasm32 clang is found

The package is compiled exactly as written, against os/include/rpc_app.h, and
linked with wasm-sdk/c/rpc_app_wasm.cpp, which implements the fw_* calls it makes
on top of the WebAssembly import module (wasm-sdk/c/rpc_app_wasm.h lists what
maps and what does not). The result is an ordinary WebAssembly app: `pkgbuild`
carries it in a fat package as the slice for boards that run no native code,
and tools/wasmcheck.py checks it the way the package index does.

Read from the source, so nothing is written twice:

  * the app's name and version from RPC_APP_VER_FLAGS / RPC_APP_VER / RPC_APP;
  * the fw_malloc arena from RPC_APP_HEAP_KB(n) (12 KB when it asks for none);
  * its help line from the first rpc_register_command (cut to 47 characters).

The compiler is wasi-sdk's clang (WASI_SDK_PATH), or a clang and wasm-ld on the
PATH, as for wasm-sdk/c/build.sh. Only plain C library functions come from the
wasi-sdk sysroot (memcpy, strlen, ...); printf-style formatting is the layer's
own, so the module imports nothing but "rpc".
"""
import argparse
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TREE = os.path.dirname(HERE)
SDK_C = os.path.join(TREE, "wasm-sdk", "c")
SHIM = os.path.join(SDK_C, "rpc_app_wasm.cpp")
INCLUDE = os.path.join(TREE, "os", "include")

# The same instruction set and start-up as wasm-sdk/c/build.sh (it explains each),
# and the native package flags (tools/pkgbuild.py CXX_FLAGS) that change meaning:
# no exceptions, no RTTI, no atexit, and no guards on function-local statics.
COMMON = ["--target=wasm32-wasip1", "-mcpu=lime1", "-Os", "-ffunction-sections",
          "-fdata-sections", "-fno-common"]
CXX_ONLY = ["-std=c++17", "-fno-exceptions", "-fno-rtti", "-fno-use-cxa-atexit",
            "-fno-threadsafe-statics"]
C_ONLY = ["-std=gnu11"]
# A native package has an 11 KB stack; most of that is the firmware's own
# reserve, so 8 KB of the app's memory is its C stack here.
STACK = 8192
LINK = ["-nostartfiles", "-Wl,--no-entry", "-Wl,--gc-sections", "-Wl,-z,stack-size=%d" % STACK,
        "-Wl,--export=__heap_base", "-Wl,--export=__data_end", "-Wl,--strip-all"]

HELP_MAX = 47


class BuildError(Exception):
    pass


def compiler():
    """(clang, [sysroot flag]) or None."""
    sdk = os.environ.get("WASI_SDK_PATH")
    if sdk:
        cc = os.path.join(sdk, "bin", "clang")
        if os.path.exists(cc):
            return cc, ["--sysroot=" + os.path.join(sdk, "share", "wasi-sysroot")]
        return None
    if shutil.which("clang") and shutil.which("wasm-ld"):
        return "clang", []
    return None


def _c_string(s):
    return '"' + s + '"'


def scrape(sources):
    """name, version, heap KB and help line, from the package's own source."""
    name = version = help_line = None
    heap = 12
    for path in sorted(sources):
        text = open(path, encoding="utf-8", errors="replace").read()
        if name is None:
            m = (re.search(r'^\s*RPC_APP_VER_FLAGS\(\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,(.*?)\)\s*;',
                           text, re.M | re.S)
                 or re.search(r'^\s*RPC_APP_VER\(\s*"([^"]+)"\s*,\s*"([^"]+)"\s*\)', text, re.M)
                 or re.search(r'^\s*RPC_APP\(\s*"([^"]+)"\s*\)', text, re.M))
            if m:
                name = m.group(1)
                version = m.group(2) if m.re.groups >= 2 else "1.0"
                flags = m.group(3) if m.re.groups >= 3 else ""
                h = re.search(r"RPC_APP_HEAP_KB\(\s*(\d+)\s*\)", flags or "")
                if h:
                    heap = int(h.group(1))
        if help_line is None:
            m = re.search(r'rpc_register_command\(\s*"[^"]*"\s*,\s*"((?:[^"\\]|\\.)*)"', text)
            if m:
                help_line = m.group(1)
    if not name:
        raise BuildError("no RPC_APP / RPC_APP_VER / RPC_APP_VER_FLAGS line names the package")
    help_line = (help_line or name).replace('\\"', "'").replace("\\", "").replace('"', "'")
    if len(help_line) > HELP_MAX:
        help_line = help_line[:HELP_MAX - 3].rstrip() + "..."
    return name, version, heap, help_line


def build_wasm(name, sources, out, c_sources=(), flags=(), heap_kb=None, help_line=None,
               version=None, objdir=None):
    """Compile the package and the layer into `out`. Returns `out`."""
    cc = compiler()
    if not cc:
        raise BuildError("no wasm32 clang: install wasi-sdk and set WASI_SDK_PATH "
                         "(PACKAGES.md, \"WebAssembly apps\")")
    clang, sysroot = cc
    s_name, s_version, s_heap, s_help = scrape(sources)
    name = name or s_name
    version = version or s_version
    heap_kb = heap_kb or s_heap
    help_line = help_line or s_help
    base = [clang] + sysroot + COMMON + ["-I" + INCLUDE, "-I" + SDK_C] + list(flags)
    d = objdir or os.path.splitext(out)[0] + ".wasm.d"
    os.makedirs(d, exist_ok=True)
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    objs = []

    def compile_one(src, extra, stem):
        o = os.path.join(d, stem + ".o")
        _run(base + extra + ["-c", src, "-o", o])
        objs.append(o)

    for src in sorted(sources):
        compile_one(src, CXX_ONLY, "cxx_" + os.path.splitext(os.path.basename(src))[0])
    for src in c_sources:
        rel = os.path.relpath(src, os.path.dirname(sorted(sources)[0]))
        compile_one(src, C_ONLY, "c_" + rel.replace("/", "_").replace(".", "_"))
    compile_one(SHIM, CXX_ONLY + ["-DRPCW_NAME=" + _c_string(name),
                                "-DRPCW_VERSION=" + _c_string(version),
                                "-DRPCW_HELP=" + _c_string(help_line),
                                "-DRPCW_HEAP_KB=%d" % heap_kb], "rpc_app_wasm")
    _run([clang] + sysroot + COMMON + LINK + ["-o", out] + objs)
    return out


def _run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise BuildError("%s\n%s%s" % (" ".join(cmd), r.stdout, r.stderr))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("app", nargs="?", help="the package's directory (every *.cpp in it)")
    ap.add_argument("-o", "--out", help="the .wasm to write")
    ap.add_argument("--src", nargs="+", help="the C++ sources, instead of the directory's *.cpp")
    ap.add_argument("--c-src", nargs="+", default=[], help="C sources (relative to the app directory)")
    ap.add_argument("--flags", nargs="+", default=[],
                    help="extra compiler flags; write each as =FLAG (=-DX=1) so it is not read as an option")
    ap.add_argument("--name", help="the app's name (default: from RPC_APP)")
    ap.add_argument("--have-compiler", action="store_true", help="exit 0 when a wasm32 clang is found")
    a = ap.parse_args(argv)
    if a.have_compiler:
        return 0 if compiler() else 1
    if not a.app and not a.src:
        ap.error("an app directory, or --src")
    app_dir = a.app or os.path.dirname(a.src[0])
    srcs = a.src or sorted(os.path.join(app_dir, f) for f in os.listdir(app_dir) if f.endswith(".cpp"))
    c_srcs = [c if os.path.isabs(c) else os.path.join(app_dir, c) for c in a.c_src]
    flags = [f[1:] if f.startswith("=") else f for f in a.flags]
    try:
        name = a.name or scrape(srcs)[0]
        out = a.out or os.path.join(app_dir, "build", "wasm", name + ".wasm")
        build_wasm(a.name, srcs, out, c_sources=c_srcs, flags=flags)
    except BuildError as e:
        print("pkgwasm: %s" % e, file=sys.stderr)
        return 1
    print("%s: %d bytes" % (out, os.path.getsize(out)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
