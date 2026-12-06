// The heap trace's ring (core/heaptrace): events come out in order and whole, a
// block that lives only a few events never comes out at all (both halves go),
// a mark sees everything before it, a full ring drops and counts rather than
// overwriting, and the time is carried by TICK events.
#include "../core/heaptrace.h"

#include <stdio.h>
#include <string.h>

static int checks, fails;
static void ck(bool c, const char *w) {
    checks++;
    if (!c) { printf("  FAIL: %s\n", w); fails++; }
}

static HtEvent store[256];
static HtEvent out[256];

static uint32_t drain(HtRing *r) {
    uint32_t n = ht_peek(r, out, 256);
    ht_consume(r, n);
    return n;
}

static uint32_t op(const HtEvent &e) { return e.w0 & 0xFF; }

int main(void) {
    printf("heaptrace_test - the heap trace's ring\n");
    static HtRing r;
    memset(&r, 0, sizeof(r));
    ck(ht_put(&r, 0, HT_ALLOC, 8, 1, 2, 3) == false, "a ring with no storage drops, never writes");
    ht_init(&r, store, 256);
    ck(ht_pending(&r) == 0, "a new ring is empty");

    // An event waits in the staging window, then comes out whole.
    ht_put(&r, 100, HT_ALLOC, 40, 0x20001000, 0x10000123, 0x10000456);
    ck(ht_pending(&r) == 0, "a new event waits in the staging window");
    ht_flush(&r);
    uint32_t n = drain(&r);
    ck(n == 2 && op(out[0]) == HT_TICK && out[0].w1 == 100, "flushed, with a TICK before it carrying the time");
    ck(op(out[1]) == HT_ALLOC && (out[1].w0 >> 8) == 40 && out[1].w1 == 0x20001000
       && out[1].w2 == 0x10000123 && out[1].w3 == 0x10000456, "the event is whole: op, size, block, callers");

    // A block allocated and freed inside the window: neither comes out.
    ht_put(&r, 101, HT_ALLOC, 16, 0x20002000, 0, 0);
    ht_put(&r, 101, HT_ALLOC, 24, 0x20003000, 0, 0);      // between them, and kept
    ht_put(&r, 101, HT_FREE, 0, 0x20002000, 0, 0);
    ck(r.elided == 1 && r.staged == 1, "a short-lived block's allocation and free both go");
    ht_flush(&r);
    n = drain(&r);
    ck(n == 1 && out[0].w1 == 0x20003000, "the block allocated between them is still recorded");
    // A free of a block already out of the window is recorded.
    ht_put(&r, 102, HT_FREE, 0, 0x20003000, 0, 0);
    ht_flush(&r);
    n = drain(&r);
    ck(n == 1 && op(out[0]) == HT_FREE && out[0].w1 == 0x20003000, "a free of a recorded block is recorded");
    // A realloc's new block, freed at once, keeps both: the realloc also
    // released a block that was recorded.
    ht_put(&r, 103, HT_REALLOC, 64, 0x20004000, 0x20003000, 0);
    ht_put(&r, 103, HT_FREE, 0, 0x20004000, 0, 0);
    ht_flush(&r);
    n = drain(&r);
    ck(n == 2 && op(out[0]) == HT_REALLOC && op(out[1]) == HT_FREE, "a realloc and its free are both kept");

    // A mark flushes the window first, and nothing after it is elided against
    // what came before.
    ht_put(&r, 104, HT_ALLOC, 16, 0x20005000, 0, 0);
    ht_put(&r, 104, HT_MARK, 1, 100, 50, 0);
    n = drain(&r);
    ck(n == 2 && op(out[0]) == HT_ALLOC && op(out[1]) == HT_MARK, "a mark comes out at once, after what came before it");
    ht_put(&r, 104, HT_FREE, 0, 0x20005000, 0, 0);
    ht_flush(&r);
    n = drain(&r);
    ck(n == 1 && op(out[0]) == HT_FREE, "so a free after it is never paired with an allocation before it");

    // The window fills: the oldest goes into the ring, in order.
    for (uint32_t i = 0; i < HT_STAGE + 10; i++) ht_put(&r, 104, HT_ALLOC, 8, 0x21000000 + i, 0, 0);
    ck(ht_pending(&r) == 10 && r.staged == HT_STAGE, "a full window passes its oldest on");
    ht_flush(&r);
    n = drain(&r);
    bool order = n == HT_STAGE + 10;
    for (uint32_t i = 0; order && i < n; i++) if (out[i].w1 != 0x21000000 + i) order = false;
    ck(order, "in the order they happened");

    // A full ring drops and counts; what is in it stays as it was.
    static HtEvent small[16];
    static HtRing s;
    ht_init(&s, small, 16);
    uint32_t refused = 0;
    for (uint32_t i = 0; i < HT_STAGE + 20; i++)
        if (!ht_put(&s, 50, HT_ALLOC, 8, i, 0, 0)) refused++;
    ck(s.dropped > 0 && refused > 0, "a full ring takes no more, and counts what it dropped");
    n = ht_peek(&s, out, 16);
    order = n == 16 && op(out[0]) == HT_TICK;
    for (uint32_t i = 1; order && i < n; i++) if (out[i].w1 != i - 1) order = false;
    ck(order, "what is in it is the first events, in order, not overwritten");
    ht_consume(&s, n);
    uint32_t lost = s.dropped;
    s.staged = 0;
    ht_put(&s, 55, HT_MARK, 2, 0, 0, 0);
    n = ht_peek(&s, out, 16);
    ck(n == 2 && op(out[0]) == HT_TICK && out[0].w3 == lost,
       "the next event is preceded by a tick that says how many were lost");
    ht_consume(&s, n);

    // Wrapping: head and tail run past the slot count and keep working.
    bool wrap_ok = true;
    for (uint32_t i = 0; i < 100; i++) {
        ht_put(&s, 56, HT_MARK, 3, 1000 + i, 0, 0);
        n = ht_peek(&s, out, 16);
        if (n < 1 || out[n - 1].w1 != 1000 + i) wrap_ok = false;
        ht_consume(&s, n);
    }
    ck(wrap_ok, "a ring used past its size many times over keeps its order");

    printf("heaptrace_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
