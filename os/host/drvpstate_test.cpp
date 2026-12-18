// core/drvpstate: the scope a download may stop drivers in, and what it stopped.
#include "drvpstate.h"

#include <stdio.h>
#include <string.h>

static int g_checks, g_failed;
static void ck(bool ok, const char *what) {
    g_checks++;
    if (!ok) { g_failed++; printf("  FAIL: %s\n", what); }
}

int main(void) {
    DrvPauseState s;
    dps_init(&s);
    ck(!dps_may_pause(&s, 3), "no scope, no pausing");
    ck(!dps_end(&s, 3), "an end with nothing open does nothing");

    dps_begin(&s, 3);
    ck(dps_may_pause(&s, 3), "the owner may pause");
    ck(!dps_may_pause(&s, 4), "another task may not (a package's own download)");
    dps_begin(&s, 4);
    ck(!dps_end(&s, 4), "another task's begin and end leave the scope alone");
    ck(dps_may_pause(&s, 3), "...still open for the owner");

    ck(dps_add(&s, "oled kind=sh1106 sda=4 scl=5"), "a driver with words");
    ck(dps_has(&s, "oled") && !dps_has(&s, "ole") && !dps_has(&s, "oled2"), "by name, not prefix");
    ck(dps_add(&s, "oled2"), "a second driver");
    ck(dps_has(&s, "oled2"), "a bare name");

    dps_begin(&s, 3);                                // nested: `update` running `pkg`
    ck(!dps_end(&s, 3), "the inner end restarts nothing");
    ck(s.n == 2 && dps_may_pause(&s, 3), "the outer scope keeps its list");
    ck(dps_end(&s, 3), "the outer end does");
    ck(s.n == 2 && !strcmp(s.entry[0], "oled kind=sh1106 sda=4 scl=5"), "the entries to start again");
    ck(!dps_may_pause(&s, 3), "closed");
    dps_clear(&s);

    dps_begin(&s, 4);
    ck(s.n == 0 && dps_may_pause(&s, 4), "a new scope, any task, starts empty");
    for (int i = 0; i < DPS_MAX; i++) ck(dps_add(&s, "d"), "room");
    ck(!dps_may_pause(&s, 4) && !dps_add(&s, "e"), "full: nothing more is stopped");
    char big[DPS_ENTRY + 8];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = 0;
    dps_end(&s, 4);
    dps_clear(&s);
    dps_begin(&s, 4);
    ck(!dps_add(&s, big), "an entry too long is refused, not cut");
    ck(dps_end(&s, 4), "and the scope still closes");

    printf("drvpstate_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
