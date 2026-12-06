#!/usr/bin/env python3
"""Read and analyse a heap trace from a measuring build (cmake -DRPC_HEAPTRACE=ON).

    heaptrace.py capture <port> <out.bin>        read the network port until Ctrl+C,
                                                 reopening it across a restart
    heaptrace.py report <trace.bin> <elf> [--at N] [--top K]
                                                 sizes, callers, lifetimes, and the
                                                 blocks splitting the free space at
                                                 mark N (default: the last)
    heaptrace.py replay <trace.bin> <out.txt> [--short]
                                                 the trace as a replay script for
                                                 os/host/heapsim (ids, not pointers;
                                                 --short leaves out callers and times,
                                                 which the replay does not read)

The port is the board's USB network port (the -if05 one on Linux). The event
format is core/heaptrace.h. The "before" layout is the real one: every pointer in
the trace is where newlib's allocator put the block, so free space at any point is
the gaps between the live blocks, and that is checked against what meminfo printed
at each mark.
"""
import bisect
import collections
import os
import struct
import subprocess
import sys
import time

ALLOC, CALLOC, FREE, REALLOC, MEMALIGN, TICK, HELLO, MARK, SBRK = 1, 2, 3, 4, 5, 6, 7, 8, 9
MAGIC_HELLO = HELLO


def capture(port, out):
    import serial
    total = 0
    with open(out, 'ab') as f:
        while True:
            try:
                s = serial.Serial(port, 115200, timeout=0.2)
                s.dtr = True
                sys.stderr.write('open %s\n' % port)
                while True:
                    d = s.read(65536)
                    if d:
                        f.write(d)
                        total += len(d)
                        f.flush()
            except KeyboardInterrupt:
                sys.stderr.write('%d bytes\n' % total)
                return
            except Exception as e:  # the board restarted, or is not there yet
                sys.stderr.write('waiting (%s)\n' % e.__class__.__name__)
                time.sleep(0.2)


def events(path):
    """Yield (op, size, w1, w2, w3) for each event, starting at a HELLO."""
    data = open(path, 'rb').read()
    n = len(data) // 16
    for i in range(n):
        w0, w1, w2, w3 = struct.unpack_from('<IIII', data, i * 16)
        yield w0 & 0xFF, w0 >> 8, w1, w2, w3


WHOSE = [0]       # 0 newlib, 1 core/rheap: from the HELLO


def chunk(ptr, size):
    """The block holding an allocation. newlib's chunk starts 8 bytes before the
    pointer, core/rheap's block 4; both are the request + 4 rounded to 8, at least 16."""
    c = max(16, (size + 4 + 7) & ~7)
    return (ptr - 4, c) if WHOSE[0] == 1 else (ptr - 8, c)


class Heap:
    """The heap as the trace says it is: live blocks by address."""

    def __init__(self):
        self.lo = self.hi = 0
        self.brk = None       # newlib's break, when the trace says (SBRK events)
        self.live = {}        # ptr -> (size, c1, c2, t, seq)
        self.t = 0
        self.dropped = 0
        self.elided = 0
        self.seq = 0
        self.marks = []       # (seq, t, dev_free, dev_largest, layout)
        self.allocs = []      # (seq, t, size, c1, c2, ptr) for every allocation
        self.frees = {}       # alloc seq -> free time
        self.alloc_seq = {}   # ptr -> alloc seq
        self.fails = []
        self.boots = 0

    def gaps(self):
        spans = sorted(chunk(p, v[0]) for p, v in self.live.items())
        out = []
        at = (self.lo + 7) & ~7
        for a, n in spans:
            if a > at:
                out.append((at, a - at))
            at = max(at, a + n)
        if self.hi > at:
            out.append((at, self.hi - at))
        return spans, out

    def usable(self, gaps):
        """The largest block newlib could hand out: the gap holding the break is
        two pieces, the part below it (the top chunk) and the part above, of which
        sbrk must supply a whole request, rounded to a 4 KB page."""
        best = 0
        for a, n in gaps:
            if self.brk is not None and a < self.brk < a + n:
                best = max(best, self.brk - a - 4, ((a + n - self.brk) & ~4095) - 20)
            else:
                best = max(best, n - 4)
        return best

    def _alloc(self, ptr, size, c1, c2):
        self.seq += 1
        self.live[ptr] = (size, c1, c2, self.t, self.seq)
        self.alloc_seq[ptr] = self.seq
        self.allocs.append((self.seq, self.t, size, c1, c2, ptr))

    def _free(self, ptr):
        v = self.live.pop(ptr, None)
        s = self.alloc_seq.pop(ptr, None)
        if s is not None:
            self.frees[s] = self.t

    def feed(self, ev):
        op, size, w1, w2, w3 = ev
        if op == HELLO:
            self.lo, self.hi = w1, w2
            WHOSE[0] = size
            self.boots += 1
        elif op == TICK:
            if w1 < self.t:          # time went backwards: the board restarted
                self.live.clear(); self.alloc_seq.clear()
            self.t = w1
            self.elided = w2
            self.dropped = w3
        elif op in (ALLOC, CALLOC, MEMALIGN):
            if w1:
                self._alloc(w1, size, w2, w3)
            else:
                self.fails.append((self.t, size, w2))
        elif op == FREE:
            self._free(w1)
        elif op == REALLOC:
            new, old = w1, w2
            prev = None
            if old and (new or size == 0):
                prev = self.live.get(old)
                self._free(old)
            if new:
                self._alloc(new, size, w3, prev[1] if prev else 0)
            elif size:
                self.fails.append((self.t, size, w3))
        elif op == SBRK:
            self.brk = (w1 + (w2 if w2 < 0x80000000 else w2 - (1 << 32))) & 0xFFFFFFFF
        elif op == MARK:
            spans, gaps = self.gaps()
            self.marks.append((self.seq, self.t, w1, w2, size, dict(self.live), gaps, self.usable(gaps)))


def load(path):
    h = Heap()
    for ev in events(path):
        h.feed(ev)
    return h


class Syms:
    def __init__(self, elf):
        self.elf = elf
        self.cache = {}

    def resolve(self, addrs):
        want = sorted({a for a in addrs if a and a not in self.cache})
        for i in range(0, len(want), 500):
            part = want[i:i + 500]
            out = subprocess.run(['arm-none-eabi-addr2line', '-f', '-C', '-s', '-e', self.elf] +
                                 ['0x%x' % ((a & ~1) - 2) for a in part],
                                 capture_output=True, text=True).stdout.split('\n')
            for j, a in enumerate(part):
                fn = out[2 * j] if 2 * j < len(out) else '?'
                loc = out[2 * j + 1] if 2 * j + 1 < len(out) else '?'
                fn = fn.split('(')[0]
                self.cache[a] = '%s %s' % (fn, loc.split(' ')[0])

    def name(self, a):
        return self.cache.get(a, '0x%x' % a) if a else '-'


def bucket(n):
    for b in (16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536):
        if n <= b:
            return b
    return 1 << 30


def report(path, elf, at=None, top=25):
    h = load(path)
    sy = Syms(elf)
    sy.resolve([a[3] for a in h.allocs] + [a[4] for a in h.allocs] +
               [f[2] for f in h.fails])
    print('events: %d allocations, %d failed, dropped %d, %d short-lived pairs elided on the board, '
          '%d connection(s); heap 0x%x-0x%x (%d KB)'
          % (len(h.allocs), len(h.fails), h.dropped, h.elided, h.boots, h.lo, h.hi, (h.hi - h.lo) // 1024))
    end_t = h.t

    # Sizes.
    print('\nallocation sizes (all allocations, and those still live at the end):')
    hist = collections.Counter(bucket(a[2]) for a in h.allocs)
    livehist = collections.Counter(bucket(v[0]) for v in h.live.values())
    livebytes = collections.Counter()
    for v in h.live.values():
        livebytes[bucket(v[0])] += v[0]
    print('  %8s %9s %7s %9s' % ('<= B', 'allocs', 'live', 'live KB'))
    for b in sorted(hist):
        print('  %8s %9d %7d %9.1f' % (b if b < 1 << 30 else 'more', hist[b], livehist[b], livebytes[b] / 1024))

    # Callers.
    by = collections.defaultdict(lambda: [0, 0, 1 << 30, 0, [], 0])
    for seq, t, size, c1, c2, ptr in h.allocs:
        r = by[c1]
        r[0] += 1; r[1] += size; r[2] = min(r[2], size); r[3] = max(r[3], size)
        ft = h.frees.get(seq)
        r[4].append((ft if ft is not None else end_t) - t)
        if ft is None:
            r[5] += 1
    print('\ncallers by allocations (count, bytes, sizes, median/max lifetime ms, live at end):')
    for c1, r in sorted(by.items(), key=lambda kv: -kv[1][0])[:top]:
        lt = sorted(r[4])
        print('  %7d %9d %6d-%-6d %7d/%-8d %4d  %s' % (r[0], r[1], r[2], r[3], lt[len(lt) // 2], lt[-1], r[5], sy.name(c1)))

    if h.fails:
        print('\nfailed allocations:')
        for t, size, c in h.fails[:top]:
            print('  t=%d ms  %d B  %s' % (t, size, sy.name(c)))

    if not h.marks:
        print('\nno marks (run meminfo on the board to place one)')
        return
    print('\nmarks: the trace\'s picture of the heap against what meminfo printed')
    for i, (seq, t, dfree, dbig, n, live, gaps, usable) in enumerate(h.marks):
        free = sum(g[1] for g in gaps)
        big = max((g[1] for g in gaps), default=0)
        print('  mark %d at %d s: trace free %d KB, largest gap %d KB, usable by newlib %d KB (%.0f%%) | meminfo free %d KB largest %d KB (%.0f%%)'
              % (i, t // 1000, free // 1024, big // 1024, usable // 1024, 100.0 * usable / free if free else 0,
                 dfree // 1024, dbig // 1024, 100.0 * dbig / dfree if dfree else 0))

    idx = at if at is not None else len(h.marks) - 1
    seq, t, dfree, dbig, n, live, gaps, usable = h.marks[idx]
    sy.resolve([v[1] for v in live.values()] + [v[2] for v in live.values()])
    print('\nat mark %d (%d s): free gaps >= 1 KB, low to high, and what separates them:' % (idx, t // 1000))
    spans = sorted((chunk(p, v[0])[0], p, v) for p, v in live.items())
    starts = [s[0] for s in spans]
    big_gaps = [g for g in gaps if g[1] >= 1024]
    prev_end = None
    for g in big_gaps:
        if prev_end is not None:
            # the live blocks between the previous big gap and this one
            i0 = bisect.bisect_left(starts, prev_end)
            i1 = bisect.bisect_left(starts, g[0])
            run = spans[i0:i1]
            nb = sum(chunk(p, v[0])[1] for _, p, v in run)
            desc = ', '.join('%dB %s (%ds old)' % (v[0], sy.name(v[1]).split(' ')[0], (t - v[3]) // 1000)
                             for _, p, v in run[:4])
            more = ' +%d more' % (len(run) - 4) if len(run) > 4 else ''
            print('      [%d blocks, %d B] %s%s' % (len(run), nb, desc, more))
        print('  gap 0x%08x %7d B' % g)
        prev_end = g[0] + g[1]

    # The fragmenters: runs of live blocks that, if they were somewhere else,
    # would join two big gaps. Scored by the gap they would make, against the
    # largest there is.
    print('\nfragmenters at that mark: the separating runs whose removal would make the biggest block')
    cand = []
    for k in range(1, len(big_gaps)):
        a, b = big_gaps[k - 1], big_gaps[k]
        i0 = bisect.bisect_left(starts, a[0] + a[1])
        i1 = bisect.bisect_left(starts, b[0])
        run = spans[i0:i1]
        nb = sum(chunk(p, v[0])[1] for _, p, v in run)
        cand.append((a[1] + b[1] + nb + (b[0] - (a[0] + a[1]) - nb), nb, run))
    cand.sort(key=lambda c: -c[0])
    biggest = max((g[1] for g in gaps), default=0)
    sites = collections.Counter()
    for merged, nb, run in cand[:top]:
        for _, p, v in run:
            sites[sy.name(v[1]).split(' ')[0]] += 1
        print('  would join to %6d B (largest now %d): %d live B in %d blocks: %s'
              % (merged, biggest, nb, len(run),
                 ', '.join('%dB %s' % (v[0], sy.name(v[1]).split(' ')[0]) for _, p, v in run[:6])))
    print('\nsites among the separating blocks:')
    for s, k in sites.most_common(top):
        print('  %4d  %s' % (k, s))


def replay(path, out, short=False):
    """The trace with pointers replaced by ids, for os/host/heapsim."""
    h_ids = {}
    nxt = [0]
    lines = []
    lo = hi = 0
    t = 0
    for op, size, w1, w2, w3 in events(path):
        if op == HELLO:
            lo, hi = w1, w2
        elif op == TICK:
            if w1 < t:
                lines.append('reboot')
                h_ids.clear()
            t = w1
        elif op in (ALLOC, CALLOC, MEMALIGN):
            if not w1:
                lines.append('x %d' % size if short else 'x %d %x' % (size, w2))
                continue
            nxt[0] += 1
            h_ids[w1] = nxt[0]
            lines.append('a %d %d' % (nxt[0], size) if short else 'a %d %d %x %d' % (nxt[0], size, w2, t))
        elif op == FREE:
            i = h_ids.pop(w1, None)
            if i is not None:
                lines.append('f %d' % i if short else 'f %d %d' % (i, t))
        elif op == REALLOC:
            new, old = w1, w2
            oi = h_ids.pop(old, None) if old else None
            if new:
                nxt[0] += 1
                h_ids[new] = nxt[0]
                lines.append('r %d %d %d' % (oi or 0, nxt[0], size) if short
                             else 'r %d %d %d %x %d' % (oi or 0, nxt[0], size, w3, t))
            elif oi is not None and size == 0:
                lines.append('f %d' % oi if short else 'f %d %d' % (oi, t))
            elif size:
                lines.append('x %d' % size if short else 'x %d %x' % (size, w3))
        elif op == MARK:
            lines.append('m %d %d' % (w1, w2))
    with open(out, 'w') as f:
        f.write('heap %d\n' % (hi - ((lo + 7) & ~7)))
        f.write('\n'.join(lines) + '\n')
    print('%d lines, heap %d B' % (len(lines), hi - lo))


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    cmd = argv[1]
    if cmd == 'capture' and len(argv) == 4:
        capture(argv[2], argv[3])
    elif cmd == 'report' and len(argv) >= 4:
        at = None
        top = 25
        if '--at' in argv:
            at = int(argv[argv.index('--at') + 1])
        if '--top' in argv:
            top = int(argv[argv.index('--top') + 1])
        report(argv[2], argv[3], at, top)
    elif cmd == 'replay' and len(argv) >= 4:
        replay(argv[2], argv[3], '--short' in argv)
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
