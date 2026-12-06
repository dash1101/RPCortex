// A board's heap, replayed: the allocations a Pico 2 W made through an SSH
// session with htop, three benches, a package update, HTTPS and a soak of
// fresh logins, recorded with the heap trace (tools/heaptrace.py replay) and
// played again through core/rheap.
//
// The board's own figures at each mark are newlib's allocator, which it was
// running then: the "before". The replay's figures at the same points are this
// heap: the "after". The trace is checked first: its free memory must match the
// board's at every mark, or nothing else here means anything.
//
// WHAT THE REPLAY CANNOT SEE. The board drops a block that was allocated and
// freed within 64 trace events (mbedTLS's bignum temporaries, mostly) to keep
// the trace from overflowing; the replay never makes those. They live for less
// than a millisecond, but while they live they can push a long-lived block to a
// different place. So the replay is a regression test and a way to compare
// placements, not the proof: the proof is the same stress on a board running
// this heap (the commit message has those numbers).
#include "heapsim.h"

static int checks, fails;
static void ck(bool c, const char *w) {
    checks++;
    if (!c) { printf("  FAIL: %s\n", w); fails++; }
}

static unsigned pct(uint32_t a, uint32_t b) { return b ? (unsigned)((uint64_t)a * 100 / b) : 100; }

int main(void) {
    printf("heapsim_test - a board's heap trace, replayed\n");
    const char *trace = "fixtures/heaptrace-pico2w.txt";

    SimResult r = heapsim_run(trace, RHEAP_LARGE_MIN_DEFAULT);
    ck(!r.broken, r.broken ? r.broken : "the heap's invariants hold through the whole replay");
    ck(r.marks.size() >= 10, "the trace has its marks");
    ck(r.allocs > 1000, "and thousands of allocations");

    // The trace is whole: free memory here equals the board's at every mark,
    // to within the 1 KB meminfo rounds to.
    bool same_free = true;
    for (const SimMark &m : r.marks) {
        uint32_t d = m.free > m.dev_free ? m.free - m.dev_free : m.dev_free - m.free;
        if (d > 1024) same_free = false;
    }
    ck(same_free, "the replay holds exactly what the board held at every mark");

    // Nothing the board could allocate is refused here.
    ck(r.refused == 0, "no allocation that succeeded on the board fails here");
    ck(r.dev_failed_now_ok == r.dev_failed, "and every one the board refused fits here");

    // The bar: the largest block is 90% or more of free at every mark, and never
    // worse than the board was.
    bool never_worse = true;
    unsigned board_worst = 100;
    for (const SimMark &m : r.marks) {
        if (pct(m.largest, m.free) + 1 < pct(m.dev_largest, m.dev_free)) never_worse = false;
        if (pct(m.dev_largest, m.dev_free) < board_worst) board_worst = pct(m.dev_largest, m.dev_free);
    }
    ck(never_worse, "the largest block is never a smaller share of free than on the board");
    ck(r.worst_ratio_pct >= 90, "the largest block is at least 90% of free at every mark");
    printf("  %zu marks: largest/free at worst %u%% on the board (newlib), %u%% here\n",
           r.marks.size(), board_worst, r.worst_ratio_pct);

    // The placement is what does it. With every block taken from the bottom
    // (no top side) the same trace ends up in pieces: this is the check that
    // the test above can fail.
    SimResult one = heapsim_run(trace, 0x7FFFFFFFu);
    ck(!one.broken, "the replay with one side also keeps the invariants");
    ck(one.worst_ratio_pct < r.worst_ratio_pct,
       "taking large blocks from the top does better than taking everything from the bottom");
    printf("  everything from the bottom instead: %u%% at worst\n", one.worst_ratio_pct);

    printf("heapsim_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
