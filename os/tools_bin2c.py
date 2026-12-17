#!/usr/bin/env python3
"""Turn a built .app into a C array so the firmware can carry it.

Used for the packages that ship installed: the bytes live in flash, and the OS
writes them into /pkg on a first boot. That is what makes them real packages —
removable like any other — rather than built-in commands pretending to be.

With --deflate the array holds the file as raw deflate (no header, which is what
uzlib reads with a null dictionary), <name>_len is the packed size and
<name>_raw_len the size it unpacks to. The round trip is checked here, so a
build never carries bytes that do not come back.
"""
import sys, os, zlib
args = [a for a in sys.argv[1:] if a != '--deflate']
deflate = len(args) != len(sys.argv) - 1
src, dst, name = args[0], args[1], args[2]
raw = open(src, 'rb').read()
data = raw
if deflate:
    c = zlib.compressobj(9, zlib.DEFLATED, -15, 9)
    data = c.compress(raw) + c.flush()
    if zlib.decompress(data, -15) != raw:
        sys.exit('bin2c: %s does not survive deflate' % src)
with open(dst, 'w') as f:
    f.write('// Generated from %s. Do not edit.\n' % os.path.basename(src))
    f.write('#include <stdint.h>\n\n')
    f.write('extern "C" const unsigned char %s_data[] = {\n' % name)
    for i in range(0, len(data), 16):
        f.write('    ' + ''.join('0x%02x, ' % b for b in data[i:i+16]).rstrip() + '\n')
    f.write('};\n')
    f.write('extern "C" const unsigned int %s_len = %d;\n' % (name, len(data)))
    if deflate:
        f.write('extern "C" const unsigned int %s_raw_len = %d;\n' % (name, len(raw)))
if deflate:
    print('%s -> %s (%d bytes, deflated from %d)' % (os.path.basename(src), os.path.basename(dst), len(data), len(raw)))
else:
    print('%s -> %s (%d bytes)' % (os.path.basename(src), os.path.basename(dst), len(data)))
