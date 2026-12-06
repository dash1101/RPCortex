// The disk-activity arithmetic: busy share, rates and the rolling window,
// driven by a clock the test holds.
#include "iostat.h"

#include <stdio.h>
#include <string.h>

static int checks = 0, fails = 0;
static void ck(bool c, const char *what) {
    checks++;
    if (!c) { printf("    FAIL %s\n", what); fails++; }
}

#define MS 1000u

int main(void) {
    printf("  iostat\n");

    // --- nothing happened ---------------------------------------------------------
    {
        IoAcct a; ioacct_init(&a);
        IoRates r;
        ioacct_rates(&a, 5 * MS, &r);
        ck(r.busy_permille == 0 && r.read_bps == 0 && r.ops_ps == 0, "idle reads as zero");
        ioacct_rates(&a, 3000 * MS, &r);
        ck(r.busy_permille == 0, "still zero later");
        ck(r.window_ms >= 1000 && r.window_ms <= 1250, "the window is a second and up to a bucket more");
    }

    // --- one busy second -----------------------------------------------------------
    {
        IoAcct a; ioacct_init(&a);
        IoRates r;
        ioacct_rates(&a, 0, &r);                 // starts the ring at t=0
        // 10 erases of 36 ms and 100 KB written in 100 programs, all inside 1 s.
        uint32_t t = 10 * MS;
        for (int i = 0; i < 10; i++) { t += 40 * MS; ioacct_note(&a, IO_ERASE, 4096, 36 * MS, t); }
        for (int i = 0; i < 100; i++) { t += 5 * MS; ioacct_note(&a, IO_WRITE, 1024, 2 * MS, t); }
        // t = 910 ms. Busy: 360 + 200 = 560 ms.
        ioacct_rates(&a, 1000 * MS, &r);
        ck(r.window_ms == 1000, "window at exactly one second");
        ck(r.busy_permille == 560, "busy is the time spent over the window");
        ck(r.write_bps == 100 * 1024, "write rate");
        ck(r.read_bps == 0, "nothing read");
        ck(r.ops_ps == 110, "operations per second");
        IoAcct t2 = a;
        ck(t2.erases == 10 && t2.writes == 100 && t2.wr_kb_total == 100, "totals since boot");

        // Two seconds later with nothing new: the busy second has left the window.
        ioacct_rates(&a, 2600 * MS, &r);
        ck(r.busy_permille == 0 && r.write_bps == 0, "activity leaves the window");
        ck(a.wr_kb_total == 100, "but stays in the totals");
    }

    // --- several readers do not steal each other's window ----------------------------
    {
        IoAcct a; ioacct_init(&a);
        IoRates r1, r2;
        ioacct_rates(&a, 0, &r1);
        ioacct_note(&a, IO_READ, 4096, 300 * MS, 500 * MS);
        ioacct_rates(&a, 800 * MS, &r1);
        ioacct_rates(&a, 801 * MS, &r2);
        ck(r1.read_bps > 0 && r2.read_bps > 0, "a second reader sees the same activity");
        ck(r1.busy_permille == r2.busy_permille || r1.busy_permille - r2.busy_permille <= 1,
           "and the same busy share");
    }

    // --- read often, as the tab bar does: the burst leaves after a second --------------
    {
        IoAcct a; ioacct_init(&a);
        IoRates r;
        ioacct_rates(&a, 0, &r);
        ioacct_note(&a, IO_ERASE, 4096, 36 * MS, 100 * MS);
        bool seen_early = false, seen_late = false;
        for (uint32_t t = 200; t <= 3000; t += 100) {
            ioacct_rates(&a, t * MS, &r);
            if (t <= 1000 && r.busy_permille > 0) seen_early = true;
            if (t >= 1500 && r.busy_permille > 0) seen_late = true;
        }
        ck(seen_early, "a burst shows while it is in the last second");
        ck(!seen_late, "and is gone once the second has passed");
    }

    // --- the clamp ---------------------------------------------------------------
    {
        IoAcct a; ioacct_init(&a);
        IoRates r;
        ioacct_rates(&a, 0, &r);
        // An operation that began long before the window ends inside it.
        ioacct_note(&a, IO_ERASE, 4096, 3000 * MS, 5000 * MS);
        ioacct_rates(&a, 5100 * MS, &r);
        ck(r.busy_permille == 1000, "busy never above 100%");
    }

    // --- an operation across a bucket edge counts once -------------------------------
    {
        IoAcct a; ioacct_init(&a);
        IoRates r;
        ioacct_rates(&a, 0, &r);
        ioacct_note(&a, IO_WRITE, 2048, 100 * MS, 300 * MS);   // 200..300 ms: across 250
        ioacct_rates(&a, 900 * MS, &r);
        ck(r.write_bps > 2000 && r.write_bps < 2400, "counted in full, once");
    }

    // --- the microsecond timer wraps every 71 minutes -------------------------------
    {
        IoAcct a; ioacct_init(&a);
        IoRates r;
        uint32_t t0 = 0xFFFFFFFFu - 500 * MS;     // half a second before the wrap
        ioacct_rates(&a, t0 - 2000 * MS, &r);     // the ring began two seconds before that
        ioacct_note(&a, IO_WRITE, 10240, 50 * MS, t0 + 300 * MS);
        ioacct_note(&a, IO_WRITE, 10240, 50 * MS, t0 + 700 * MS);   // after the wrap
        ioacct_rates(&a, t0 + 750 * MS, &r);
        ck(r.window_ms == 1000, "a whole window across the wrap");
        ck(r.write_bps == 20480, "rates right across the wrap");
        ck(r.busy_permille == 100, "busy right across the wrap");
    }

    // --- a long silence --------------------------------------------------------------
    {
        IoAcct a; ioacct_init(&a);
        IoRates r;
        ioacct_rates(&a, 0, &r);
        ioacct_note(&a, IO_WRITE, 4096, 10 * MS, 100 * MS);
        ioacct_rates(&a, 3600000u * MS / 1000 * 1000, &r);  // an hour later
        ck(r.write_bps == 0 && r.busy_permille == 0, "an hour of nothing reads as nothing");
        ck(r.window_ms >= 1000 && r.window_ms <= 1250, "and the window is still a second");
    }

    // --- formatting ------------------------------------------------------------------
    {
        char b[24];
        iostat_fmt_rate(980, b, sizeof(b));       ck(!strcmp(b, "980 B/s"), "bytes");
        iostat_fmt_rate(12 * 1024 + 307, b, sizeof(b)); ck(!strcmp(b, "12.2 KB/s"), "kilobytes");
        iostat_fmt_rate(3 * 1024 * 1024 / 2, b, sizeof(b)); ck(!strcmp(b, "1.5 MB/s"), "megabytes");
    }

    printf("  iostat: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
