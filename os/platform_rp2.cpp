// Per-target glue that the pure cores need. On the RP2350/RP2040 these are
// backed by SDK hardware; the host tests provide their own.
#include <stdio.h>
#include <stdarg.h>
#include "pico/rand.h"
#include "pico/aon_timer.h"
#include "registry.h"
#include "civil.h"

#include <stdint.h>
#include <time.h>

extern "C" uint32_t rpc_rand32(void) { return get_rand_32(); }

// Wall-clock time for file timestamps, or 0 when it is not trustworthy.
//
// kboot starts the always-on clock at a fixed date so `date` works from boot,
// which means the clock is always RUNNING but is not always RIGHT. Stamping
// files with that placeholder would fill a listing with one identical wrong
// date and make `ls` look broken. So a timestamp is only claimed once someone
// has actually set the clock — System.Clock_Set, written by `date set` — and
// until then files are left unstamped and show "-".
extern "C" uint32_t rpc_now_epoch(void) {
    const char *set = reg_get("System.Clock_Set", "false");
    if (!set || set[0] != 't') return 0;
    struct tm t;
    if (!aon_timer_get_time_calendar(&t)) return 0;
    int64_t e = civil_epoch(&t);
    return (e <= 0) ? 0 : (uint32_t)e;
}

// --- newlib's second printf ----------------------------------------------------
//
// mallinfo() (kernel.cpp's memory figures) lives in newlib's mstats.o beside
// malloc_stats(), and malloc_stats prints with fiprintf. Linking mallinfo
// therefore dragged in newlib's whole integer printf engine (_vfiprintf_r,
// __sprint_r, __sbprintf: about 3 KB) for a function nothing here calls. The
// firmware prints through the SDK's printf everywhere else; this fiprintf
// forwards there, so newlib's never links. It matters on the Pico, whose image
// had come within 4 KB of its slot's warning line.
extern "C" int fiprintf(FILE *f, const char *fmt, ...) {
    (void)f;                      // stdout and stderr are the same console here
    va_list ap;
    va_start(ap, fmt);
    int n = vprintf(fmt, ap);
    va_end(ap);
    return n;
}

// --- newlib's time zones ----------------------------------------------------------
//
// The SDK's calendar functions (aon_timer_*_calendar, through pico_util's
// datetime.c) convert with pico_localtime_r and pico_mktime, which it defines
// weak over newlib's localtime_r and mktime. Those carry newlib's whole
// time-zone layer (tzset, its limits table, and through tzset the integer scanf
// engine): about 9 KB of every image. The board's clock is UTC, and with no TZ
// set newlib's local time IS UTC, so these give the same answers through
// core/civil.h (whose host test checks them against the C library's).
extern "C" struct tm *pico_localtime_r(const time_t *time, struct tm *tm) {
    civil_tm((int64_t)*time, tm);
    return tm;
}
extern "C" time_t pico_mktime(struct tm *tm) {
    // mktime also normalises the fields it was given; the SDK reads them back
    // only on the RP2040's RTC path, after this, so they are written back too.
    int64_t e = civil_epoch(tm);
    civil_tm(e, tm);
    return (time_t)e;
}

// --- newlib's strstr -----------------------------------------------------------------
//
// newlib's is the two-way algorithm, 1.5 KB, for searches of a few hundred bytes at
// most (an HTTP header, a line of `grep`). It is also exported to packages (api.cpp),
// so it has to exist; this one is the plain loop.
extern "C" char *strstr(const char *h, const char *n) {
    if (!*n) return (char *)h;
    for (; *h; h++) {
        const char *a = h, *b = n;
        while (*a && *a == *b) { a++; b++; }
        if (!*b) return (char *)h;
    }
    return nullptr;
}
