// The heap trace: every allocation and free, recorded for a computer to read.
//
// A measuring build only (cmake -DRPC_HEAPTRACE=ON). What breaks a heap into
// pieces is a question about which blocks live how long and where they land, and
// neither is visible from the free and largest figures: a long-lived 64-byte
// block in the middle of 100 KB of free space looks like nothing at all, and it
// is the whole reason the largest block is half of what is free. The trace says
// who asked for every block, how big, when, and when it went back, so the heap
// can be replayed on a computer, block by block, and the ones that split it
// named.
//
// The events go into a fixed ring, never into anything that allocates (it is
// recorded from inside the allocator). The USB network port drains it to the
// computer (tools/heaptrace.py capture). A ring that fills drops events rather
// than waiting, and says how many: a trace with a gap is a trace that cannot be
// replayed, and the reader has to know.
//
// Pure: the caller serialises ht_put (the allocator's lock) and supplies the
// time; the reader side is one consumer (the usb task).
#ifndef RPC_HEAPTRACE_H
#define RPC_HEAPTRACE_H

#include <stdint.h>

// One event, 16 bytes, little-endian on the wire as in memory.
//
//   w0  op in the low 8 bits, size (or a count) in the upper 24
//   w1  the block (the new block, for a realloc)
//   w2  ALLOC/CALLOC/MEMALIGN: the caller; REALLOC: the old block; FREE: caller
//   w3  ALLOC/CALLOC/MEMALIGN/REALLOC: the caller's caller (REALLOC: caller)
//
// TICK carries the time (w1 = ms since boot), the allocation-and-free pairs
// elided so far (w2) and the events dropped so far (w3). HELLO starts every connection: w1 is
// the start of the heap, w2 its end, w3 the events dropped so far, and w0's size
// field which allocator it is (0 newlib, 1 core/rheap). MARK is a
// point the device chose to label (meminfo): w0's size is the mark number, w1
// the free bytes, w2 the largest block, w3 the allocator's own count of blocks.
struct HtEvent {
    uint32_t w0, w1, w2, w3;
};

enum HtOp {
    HT_ALLOC    = 1,
    HT_CALLOC   = 2,
    HT_FREE     = 3,
    HT_REALLOC  = 4,
    HT_MEMALIGN = 5,
    HT_TICK     = 6,
    HT_HELLO    = 7,
    HT_MARK     = 8,
    HT_SBRK     = 9,    // newlib's allocator moved the break: w1 the old break, w2 the change
};

#define HT_MAGIC 0x43525448u          // "HTRC"

// The last events wait here before they go into the ring. A free whose
// allocation is still waiting removes both: a block that lived for less than
// HT_STAGE events (mbedTLS's bignum temporaries are thousands of these per
// handshake) never reaches the computer, which is what keeps a boot or a TLS
// handshake from overflowing the ring. Counted in `elided`. Every pointer that
// IS recorded is still the real one, so the layout the computer reconstructs is
// exact; a replay through another allocator misses only those blocks.
#define HT_STAGE 64

// The ring. `slots` must be a power of two. Zeroed memory is a valid empty
// ring, so it works from the very first allocation, before main.
struct HtRing {
    HtEvent            stage[HT_STAGE];
    uint32_t           stage_ms[HT_STAGE];    // when each happened
    uint32_t           staged;
    uint32_t           elided;        // allocation-and-free pairs removed
    HtEvent           *ev;
    uint32_t           slots;
    volatile uint32_t  head;          // produced (never wraps in practice)
    volatile uint32_t  tail;          // consumed
    uint32_t           dropped;
    uint32_t           last_tick_ms;
    bool               tick_due;      // a drop happened: say so at the next room
};

void ht_init(HtRing *r, HtEvent *storage, uint32_t slots);

// Record one event (through the staging window). A TICK is put first when
// `now_ms` has moved 20 ms or more since the last one, or after drops. Returns
// false when it had to drop one.
bool ht_put(HtRing *r, uint32_t now_ms, uint32_t op, uint32_t size,
            uint32_t w1, uint32_t w2, uint32_t w3);

// Move every staged event into the ring (the reader does, when the ring is empty).
void     ht_flush(HtRing *r);

// How many events are waiting, and copy up to `max` of them out without
// consuming them; ht_consume then lets them go. Two steps so a writer that
// accepts part of what it is given keeps the rest.
uint32_t ht_pending(const HtRing *r);
uint32_t ht_peek(const HtRing *r, HtEvent *out, uint32_t max);
void     ht_consume(HtRing *r, uint32_t n);

#endif  // RPC_HEAPTRACE_H
