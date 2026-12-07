#!/usr/bin/env python3
"""Fat packages: one .app file that carries a build for every kind of board.

    tools/fatapp.py info x.app                       what is inside
    tools/fatapp.py pack -o x.app armv6m=a.app armv8m=b.app [wasm=c.wasm]
    tools/fatapp.py extract x.app --board pico2_w -o thin.app
    tools/fatapp.py extract x.app --target armv6m -o thin.app

A package is built once per target (tools/pkgbuild.py). The repository lists each
build on its own and a board downloads only the one it runs best. A fat file is
for handing a package to somebody directly: every build in one file, and the
installer (`pkg install`, `rpc install`, the browser tool) keeps only the slice
the board uses.

THE FORMAT (version 1), little-endian:

    0   4   magic   b"RPCF"
    4   2   format  1
    6   2   count   slices, 1 to 8
    8   52 bytes per slice:
            0   12  target, ASCII, NUL-padded: armv6m, armv8m, wasm, xtensa
            12   4  offset of the slice from the start of the file, 4-aligned
            16   4  size of the slice in bytes
            20  32  SHA-256 of the slice
    then the slices, each on a 4-byte boundary, the gaps zero.

Each slice is a complete thin package (a relocatable .app, or a .wasm module),
byte for byte the file the repository would publish for that target, so the two
hash the same.

The magic is neither "\\x7fELF" nor "\\0asm" on purpose. Firmware from before fat
packages reads a file it is asked to install as one of those two and stops at
"not an ELF file", rather than loading something it cannot run.

WHICH SLICE A BOARD TAKES: the build for exactly its processor; on an RP2350
(armv8m) the portable armv6m build next, which runs there too; then WebAssembly,
which runs on every board through the `wasm` package. os/core/fatapp.cpp is the
same rule on the device; keep the two in step.

RPCortex Studio carries a copy of this file (rpctool/fatapp.py).
"""
import argparse
import hashlib
import os
import struct
import sys

MAGIC = b"RPCF"
FORMAT = 1
MAX_SLICES = 8
ENTRY = struct.Struct("<12sII32s")         # 52 bytes
HEAD = struct.Struct("<4sHH")              # 8 bytes

# The processor each board is, as the package system names it.
BOARD_ARCH = {
    "pico": "armv6m", "pico_w": "armv6m",
    "pico2": "armv8m", "pico2_w": "armv8m",
    "esp32s3": "xtensa",
}
TARGETS = ("armv6m", "armv8m", "wasm", "xtensa")

RPC_APP_MAGIC = 0x52504341                 # 'RPCA', the thin package's own header
TARGET_SHIFT = 16                          # RPC_APP_TARGET bits in RpcAppHeader.flags
TARGET_BY_BITS = {0: "armv6m", 1: "armv8m"}


class FatError(ValueError):
    pass


def is_fat(data):
    return data[:4] == MAGIC


def parse(data):
    """[(target, offset, size, sha256 bytes)] for a fat file. Raises FatError on
    anything a device would refuse."""
    if len(data) < HEAD.size or data[:4] != MAGIC:
        raise FatError("not a fat package (no RPCF magic)")
    magic, fmt, count = HEAD.unpack_from(data, 0)
    if fmt != FORMAT:
        raise FatError("fat package format %d; this reads %d" % (fmt, FORMAT))
    if not 1 <= count <= MAX_SLICES:
        raise FatError("fat package with %d slices" % count)
    if len(data) < HEAD.size + count * ENTRY.size:
        raise FatError("fat package header is cut short")
    out, seen = [], set()
    for i in range(count):
        raw, off, size, digest = ENTRY.unpack_from(data, HEAD.size + i * ENTRY.size)
        target = raw.split(b"\0")[0].decode("ascii", "replace")
        if not target or target in seen:
            raise FatError("slice %d: missing or repeated target %r" % (i, target))
        if off % 4 or off < HEAD.size + count * ENTRY.size or size == 0 or off + size > len(data):
            raise FatError("slice %s: outside the file" % target)
        seen.add(target)
        out.append((target, off, size, digest))
    return out


def slice_bytes(data, target):
    """The slice for `target`, checked against its hash."""
    for t, off, size, digest in parse(data):
        if t == target:
            blob = data[off:off + size]
            if hashlib.sha256(blob).digest() != digest:
                raise FatError("slice %s does not match its SHA-256" % t)
            return blob
    raise FatError("no %s slice" % target)


def pack(slices):
    """`slices` is [(target, bytes)]: the fat file's bytes."""
    if not 1 <= len(slices) <= MAX_SLICES:
        raise FatError("a fat package holds 1 to %d slices" % MAX_SLICES)
    targets = [t for t, _ in slices]
    if len(set(targets)) != len(targets):
        raise FatError("a target appears twice")
    for t, blob in slices:
        if not t or len(t.encode()) > 11:
            raise FatError("bad target name %r" % t)
        if not blob:
            raise FatError("slice %s is empty" % t)
        if is_fat(blob):
            raise FatError("slice %s is itself a fat package" % t)
    pos = HEAD.size + len(slices) * ENTRY.size
    head = HEAD.pack(MAGIC, FORMAT, len(slices))
    entries, body = b"", b""
    for t, blob in slices:
        pos = (pos + 3) & ~3
        pad = pos - (HEAD.size + len(slices) * ENTRY.size + len(body))
        body += b"\0" * pad
        entries += ENTRY.pack(t.encode(), pos, len(blob), hashlib.sha256(blob).digest())
        body += blob
        pos += len(blob)
    return head + entries + body


def rank(target, board_arch):
    """How good a build for `target` is on a board with `board_arch`: 0 is "cannot
    run it". The device's fatapp_rank (os/core/fatapp.cpp) is the same table."""
    if target == board_arch:
        return 3
    if target == "armv6m" and board_arch == "armv8m":
        return 2                                  # ARMv6-M runs on an ARMv8-M core
    if target == "wasm":
        return 1                                  # everywhere, through the wasm package
    return 0


def pick(targets, board_arch):
    """The best of `targets` for the board, or None when it runs none of them."""
    best, score = None, 0
    for t in targets:
        r = rank(t, board_arch)
        if r > score:
            best, score = t, r
    return best


def thin_target(data):
    """The target of a thin package: armv6m or armv8m from an .app's header, wasm for a
    module. None when it is neither."""
    if data[:4] == b"\0asm":
        return "wasm"
    if data[:4] != b"\x7fELF" or len(data) < 52:
        return None
    shoff, = struct.unpack_from("<I", data, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 0x2E)
    secs = [struct.unpack_from("<IIIIII", data, shoff + i * shentsize) for i in range(shnum)]
    stroff = secs[shstrndx][4]
    for name, _t, _f, _a, off, size in secs:
        end = data.index(b"\0", stroff + name)
        if data[stroff + name:end] == b".rpc_app_header" and size >= 48:
            magic, = struct.unpack_from("<I", data, off)
            if magic != RPC_APP_MAGIC:
                return None
            flags, = struct.unpack_from("<I", data, off + 44)
            return TARGET_BY_BITS.get((flags >> TARGET_SHIFT) & 0xF)
    return None


def _main(argv=None):
    ap = argparse.ArgumentParser(description="Fat RPCortex packages: pack, inspect, extract.")
    sub = ap.add_subparsers(dest="cmd", required=True)
    i = sub.add_parser("info")
    i.add_argument("file")
    p = sub.add_parser("pack")
    p.add_argument("-o", "--out", required=True)
    p.add_argument("slices", nargs="+", help="target=file")
    e = sub.add_parser("extract")
    e.add_argument("file")
    e.add_argument("-o", "--out", required=True)
    g = e.add_mutually_exclusive_group(required=True)
    g.add_argument("--target", choices=TARGETS)
    g.add_argument("--board", choices=sorted(BOARD_ARCH))
    a = ap.parse_args(argv)
    try:
        if a.cmd == "info":
            data = open(a.file, "rb").read()
            for t, off, size, digest in parse(data):
                print("%-8s %7d bytes  sha256 %s" % (t, size, digest.hex()))
            return 0
        if a.cmd == "pack":
            slices = []
            for s in a.slices:
                t, _, path = s.partition("=")
                if not path:
                    ap.error("a slice is target=file: %s" % s)
                slices.append((t, open(path, "rb").read()))
            open(a.out, "wb").write(pack(slices))
            return 0
        data = open(a.file, "rb").read()
        target = a.target
        if a.board:
            target = pick([t for t, *_ in parse(data)], BOARD_ARCH[a.board])
            if not target:
                print("%s has no build a %s runs" % (a.file, a.board), file=sys.stderr)
                return 1
        open(a.out, "wb").write(slice_bytes(data, target))
        print(target)
        return 0
    except (FatError, OSError) as err:
        print("fatapp: %s" % err, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(_main())
