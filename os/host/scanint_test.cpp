// core/scanint: what replaced siscanf at the firmware's five call sites.
//
// Each case is run through the host's sscanf with the matching format as well,
// so "the way sscanf would" is checked rather than asserted: the count, every
// number read, and (for the record update.cpp reads) where the scan stopped.

#include "scanint.h"

#include <stdio.h>
#include <string.h>

static int checks = 0, fails = 0;

static void ck(bool ok, const char *what) {
    checks++;
    if (!ok) { fails++; printf("  FAIL: %s\n", what); }
}

// The pattern for scan_ints and the format for sscanf, side by side.
static void same(const char *s, const char *pat, const char *fmt, int nums, bool hex = false) {
    int64_t got[8] = {0};
    int n = scan_ints(s, pat, got, 8, nullptr);
    long want[8] = {0};
    unsigned uwant[8] = {0};
    int wn = hex ? sscanf(s, fmt, &uwant[0], &uwant[1], &uwant[2], &uwant[3], &uwant[4], &uwant[5])
                 : sscanf(s, fmt, &want[0], &want[1], &want[2], &want[3], &want[4], &want[5]);
    if (wn < 0) wn = 0;
    char what[120];
    snprintf(what, sizeof(what), "'%s' by '%s': %d read, sscanf read %d", s, pat, n, wn);
    bool ok = n == wn && n <= nums;
    for (int i = 0; ok && i < n; i++) ok = got[i] == (hex ? (int64_t)uwant[i] : (int64_t)want[i]);
    ck(ok, what);
}

int main(void) {
    // date set YYYY-MM-DD, then HH:MM:SS (sys.cpp), and the saved clock (kernel.cpp).
    same("2026-12-07", "d-d-d", "%ld-%ld-%ld", 3);
    same("2026-1-7", "d-d-d", "%ld-%ld-%ld", 3);
    same("10:14:05", "d:d:d", "%ld:%ld:%ld", 3);
    same("10:14", "d:d:d", "%ld:%ld:%ld", 3);
    same("2026-12-07 10:14:05", "d-d-d d:d:d", "%ld-%ld-%ld %ld:%ld:%ld", 6);
    same("2026-12-07   10:14:05", "d-d-d d:d:d", "%ld-%ld-%ld %ld:%ld:%ld", 6);
    same("2026-12-0710:14:05", "d-d-d d:d:d", "%ld-%ld-%ld %ld:%ld:%ld", 6);
    same("2026/12/07", "d-d-d", "%ld-%ld-%ld", 3);
    same("", "d-d-d", "%ld-%ld-%ld", 3);
    same("today", "d-d-d", "%ld-%ld-%ld", 3);
    same("-5-+3-07", "d-d-d", "%ld-%ld-%ld", 3);
    same(" 2026-12-07", "d-d-d", "%ld-%ld-%ld", 3);
    same("2026- 12-07", "d-d-d", "%ld-%ld-%ld", 3);
    same("2026 -12-07", "d-d-d", "%ld-%ld-%ld", 3);

    // A Bluetooth address (btaudio.cpp).
    same("04:E4:B6:15:7E:EB", "x:x:x:x:x:x", "%x:%x:%x:%x:%x:%x", 6, true);
    same("4:e4:b6:15:7e:eb", "x:x:x:x:x:x", "%x:%x:%x:%x:%x:%x", 6, true);
    same("04:E4:B6:15:7E", "x:x:x:x:x:x", "%x:%x:%x:%x:%x:%x", 6, true);
    same("04-E4-B6-15-7E-EB", "x:x:x:x:x:x", "%x:%x:%x:%x:%x:%x", 6, true);
    same("0x04:0x1f:2:3:4:5", "x:x:x:x:x:x", "%x:%x:%x:%x:%x:%x", 6, true);
    same("zz:00:00:00:00:00", "x:x:x:x:x:x", "%x:%x:%x:%x:%x:%x", 6, true);
    same("100:0:0:0:0:0", "x:x:x:x:x:x", "%x:%x:%x:%x:%x:%x", 6, true);

    // The A/B record (update.cpp): "part,len," then the hash and the version by
    // hand, from where the numbers stopped.
    {
        const char *rec = "1,1018232,489722529910cb43,v2.0.884-beta";
        int64_t v[2];
        const char *end = nullptr;
        int n = scan_ints(rec, "d,u,", v, 2, &end);
        ck(n == 2 && v[0] == 1 && v[1] == 1018232, "the A/B record's two numbers");
        ck(end && !strcmp(end, "489722529910cb43,v2.0.884-beta"), "and the scan stops after the second comma");
        n = scan_ints("x,5,", "d,u,", v, 2, &end);
        ck(n == 0 && end && *end == 'x', "a record that starts wrong reads nothing");
        n = scan_ints("1,5", "d,u,", v, 2, &end);
        ck(n == 2 && end && *end == 0, "a record that ends early: both numbers, stopped at the end");
    }

    // max is a ceiling, never overrun.
    {
        int64_t v[2] = {0, 0};
        int n = scan_ints("1-2-3", "d-d-d", v, 2, nullptr);
        ck(n == 2 && v[0] == 1 && v[1] == 2, "no more than max numbers are stored");
    }

    printf("scanint_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
