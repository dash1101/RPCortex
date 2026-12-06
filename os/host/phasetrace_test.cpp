// `time -v`'s checkpoint recorder (core/phasetrace.cpp).
//
// What matters: only the task that asked is recorded (a second session's
// package calls must not land in someone else's trace), repeats fold into one
// line, a full table counts what it dropped instead of writing past the end,
// and nothing is recorded once the trace has stopped.

#include "phasetrace.h"
#include <stdio.h>
#include <string.h>

static int checks = 0, fails = 0;
static void ck(bool c, const char *m) {
    checks++; if (!c) { fails++; printf("  FAIL: %s\n", m); }
}

static uint32_t g_now = 1000;
static int g_self = 3;
static uint32_t now_us(void) { return g_now; }
static int self(void) { return g_self; }

int main(void) {
    PtHooks h{now_us, self};
    pt_set_hooks(&h);

    pt_note("before any trace");                 // nothing to record into
    ck(pt_count() == 0, "a note with no trace running is dropped");

    ck(pt_start(), "a trace starts");
    ck(!pt_start(), "a second trace is refused while one runs");
    g_now += 100; pt_note("a");
    g_self = 4; g_now += 5; pt_note("another task's note");   // not ours
    g_self = 3;
    g_now += 200; pt_note("b");
    g_now += 10;  pt_note("b");
    g_now += 10;  pt_note("b");
    g_now += 50;  pt_note("c");
    ck(pt_count() == 3, "three distinct checkpoints, other tasks ignored");
    const PtEntry *e0 = pt_at(0), *e1 = pt_at(1), *e2 = pt_at(2);
    ck(e0 && !strcmp(e0->what, "a") && e0->t_us == 100, "first entry and its time from the start");
    ck(e1 && !strcmp(e1->what, "b") && e1->repeats == 3, "repeats fold into one entry");
    ck(e1 && e1->t_us == 305 && e1->last_us == 325, "a folded entry keeps its first and last time");
    ck(e2 && e2->t_us == 375, "the next entry follows");

    char longname[100];
    memset(longname, 'x', sizeof(longname) - 1); longname[99] = 0;
    pt_note(longname);
    ck(strlen(pt_at(3)->what) == PT_WHAT_MAX - 1, "a long name is cut, not overrun");

    // Fill the table: alternate so nothing folds.
    for (int i = 0; i < PT_MAX_ENTRIES + 10; i++) pt_note(i & 1 ? "odd" : "even");
    ck(pt_count() == PT_MAX_ENTRIES, "the table stops at its size");
    // 60 fit after the four above; of the 14 left, the "odd" ones fold into the
    // last entry (also "odd") and the 7 "even" ones are dropped and counted.
    ck(pt_dropped() == 7, "and counts what did not fit");

    g_self = 4; pt_stop();
    g_self = 3;
    ck(!pt_start(), "only the owner stops a trace");
    pt_stop();
    uint32_t n = pt_count();
    pt_note("after the stop");
    ck(pt_count() == n, "nothing is recorded after the stop");
    pt_free();
    ck(pt_count() == 0 && pt_at(0) == nullptr, "freed");
    ck(pt_start(), "a new trace can start after the last one is freed");
    pt_stop(); pt_free();

    printf("phasetrace_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
