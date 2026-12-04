#!/usr/bin/env python3
"""Where an image's flash goes, from the linker map: by component, then the largest
objects.

    tools/flashuse.py pico_w            os/build_pico_w/rpcortex_v2.elf.map
    tools/flashuse.py pico_w 40         and the 40 largest objects (default 25)
    tools/flashuse.py path/to/x.map

One thing to read past: every string literal in the OS is merged into one section,
which the map credits to the first object that had one (main.cpp.o, about 100 KB on
a Pico W). That figure is the OS's text strings, not main.cpp.
"""
import collections
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
LINE = re.compile(r'^\s*(\S+)?\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(\S+\.(?:o|obj)\)?|\S+\.a\(\S+\))\s*$')
GROUPS = (('btstack', 'btstack'), ('mbedtls', 'mbedtls'), ('lwip', 'lwip'), ('cyw43_fw', 'cyw43 firmware'),
          ('cyw43', 'cyw43 driver'), ('tinyusb', 'tinyusb'), ('littlefs', 'littlefs'),
          ('stock_cacerts', 'trusted roots'), ('libc.a', 'newlib'), ('libm.a', 'libm'),
          ('libgcc', 'libgcc'), ('libstdc++', 'libstdc++'), ('libsupc', 'libstdc++'),
          ('/apps/', 'built-in packages'), ('/pico-sdk/', 'sdk'), ('/sdk/', 'sdk'),
          ('rpcortex_v2.dir', 'the OS'))


def main():
    if len(sys.argv) < 2:
        print(__doc__.strip())
        return 2
    arg = sys.argv[1]
    path = arg if arg.endswith(".map") else os.path.join(HERE, "..", "os", "build_" + arg, "rpcortex_v2.elf.map")
    top = int(sys.argv[2]) if len(sys.argv) > 2 else 25
    entries = []
    with open(path) as fh:
        for line in fh:
            m = LINE.match(line)
            if not m:
                continue
            addr, size, obj = int(m.group(2), 16), int(m.group(3), 16), m.group(4)
            if size and 0x10000000 <= addr < 0x11000000:                 # flash only
                entries.append((addr, size, obj))
    # The map lists merged string sections twice: once as the merged whole, credited to
    # the first object, and again per object inside that same range. Count each byte of
    # flash once, in address order.
    by, objs = collections.Counter(), collections.Counter()
    end = 0
    for addr, size, obj in sorted(entries):
        new = addr + size - max(addr, end)
        if new <= 0:
            continue
        end = max(end, addr + size)
        group = next((name for key, name in GROUPS if key in obj), "other")
        by[group] += new
        objs[re.sub(r'.*[/(]', '', obj).rstrip(')')] += new
    total = sum(by.values())
    print("flash used: %d KB" % (total // 1024))
    for k, v in by.most_common():
        print("  %7d KB  %s" % (v // 1024, k))
    print("largest objects:")
    for k, v in objs.most_common(top):
        print("  %7d B   %s" % (v, k))
    return 0


if __name__ == "__main__":
    sys.exit(main())
