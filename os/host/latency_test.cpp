// ps -s's record of long slices and long waits (core/latency.cpp).
//
// What matters: the longest are kept, longest first; one task that is always
// slow keeps one line (its longest), so it cannot push every other culprit off
// the list; nothing outside the list's size is written; and the two kinds are
// separate.

#include "latency.h"
#include <stdio.h>
#include <string.h>

static int checks = 0, fails = 0;
static void ck(bool c, const char *m) {
    checks++; if (!c) { fails++; printf("  FAIL: %s\n", m); }
}

int main(void) {
    lat_reset();
    ck(lat_at(LAT_SLICE, 0) == nullptr, "empty after a reset");

    lat_note(LAT_SLICE, 0, "shell", nullptr, "persist: saving the registry", 140000, 10);
    lat_note(LAT_SLICE, 1, "ssh-dash", nullptr, "entered fw_millis", 9000, 11);
    lat_note(LAT_SLICE, 0, "usb", nullptr, "", 30000, 12);
    const LatEvent *e = lat_at(LAT_SLICE, 0);
    ck(e && !strcmp(e->who, "shell") && e->us == 140000, "the longest first");
    ck(e && !strcmp(e->what, "persist: saving the registry"), "with the checkpoint it was at");
    e = lat_at(LAT_SLICE, 1);
    ck(e && !strcmp(e->who, "usb"), "then the next longest");
    ck(lat_at(LAT_SLICE, 2) && lat_at(LAT_SLICE, 3) == nullptr, "three kept, nothing invented");

    // One task, many times: one line, its longest.
    for (int i = 0; i < 20; i++) lat_note(LAT_SLICE, 1, "bench", nullptr, "x", 50000 + i, 20);
    int benches = 0;
    for (unsigned i = 0; i < LAT_KEEP; i++)
        if (lat_at(LAT_SLICE, i) && !strcmp(lat_at(LAT_SLICE, i)->who, "bench")) benches++;
    ck(benches == 1, "a task appears once however often it is slow");
    ck(lat_at(LAT_SLICE, 1) && lat_at(LAT_SLICE, 1)->us == 50019, "and that once is its longest");
    lat_note(LAT_SLICE, 1, "bench", nullptr, "x", 1000, 21);
    ck(lat_at(LAT_SLICE, 1)->us == 50019, "a shorter repeat does not replace it");
    lat_note(LAT_SLICE, 1, "bench", nullptr, "y", 200000, 22);
    ck(!strcmp(lat_at(LAT_SLICE, 0)->who, "bench") && lat_at(LAT_SLICE, 0)->us == 200000,
       "a longer repeat moves it up");
    int n = 0;
    for (unsigned i = 0; i < LAT_KEEP; i++) if (lat_at(LAT_SLICE, i)) n++;
    ck(n == 4, "and the list still holds each task once");

    // Overflow: more names than slots keeps the longest LAT_KEEP.
    char name[16];
    for (int i = 0; i < 20; i++) {
        snprintf(name, sizeof(name), "t%d", i);
        lat_note(LAT_SLICE, 0, name, nullptr, "", 100000 + i * 1000, 30);
    }
    ck(lat_at(LAT_SLICE, 0)->us == 200000, "the longest stays");
    ck(lat_at(LAT_SLICE, LAT_KEEP - 1) && lat_at(LAT_SLICE, LAT_KEEP - 1)->us == 100000 + 16 * 1000,   // bench, shell, t19..t16
       "the list keeps the longest LAT_KEEP and drops the rest");
    ck(lat_at(LAT_SLICE, LAT_KEEP) == nullptr, "and never reads past its end");

    // Waits are their own list, with who held the core.
    lat_note(LAT_WAIT, 0, "ssh-dash", "shell", "persist: saving the registry", 120000, 40);
    e = lat_at(LAT_WAIT, 0);
    ck(e && !strcmp(e->other, "shell") && e->core == 0, "a wait names the task that held the core");
    ck(lat_at(LAT_WAIT, 1) == nullptr, "and does not land in the slice list");

    char longname[64]; memset(longname, 'n', 63); longname[63] = 0;
    lat_note(LAT_WAIT, 1, longname, longname, longname, 7000, 41);
    e = lat_at(LAT_WAIT, 1);
    ck(e && strlen(e->who) == LAT_NAME_MAX - 1 && strlen(e->what) == LAT_WHAT_MAX - 1,
       "long names are cut, not overrun");

    lat_reset();
    ck(lat_at(LAT_WAIT, 0) == nullptr && lat_at(LAT_SLICE, 0) == nullptr, "reset clears both");

    printf("latency_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
