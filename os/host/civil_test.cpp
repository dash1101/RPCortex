// core/civil: the date arithmetic that replaced newlib's mktime and gmtime.
//
// Checked against the host C library's timegm and gmtime_r, which are the
// reference these stand in for: every day from 1900 to 2200 (leap years, the
// century rule, the ends of months), times of day across each, and the
// normalisation mktime did for the callers that relied on it.

#include "civil.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static int checks = 0, fails = 0;

static void ck(bool ok, const char *what) {
    checks++;
    if (!ok) { fails++; printf("  FAIL: %s\n", what); }
}

static bool same_tm(const struct tm &a, const struct tm &b) {
    return a.tm_year == b.tm_year && a.tm_mon == b.tm_mon && a.tm_mday == b.tm_mday &&
           a.tm_hour == b.tm_hour && a.tm_min == b.tm_min && a.tm_sec == b.tm_sec &&
           a.tm_wday == b.tm_wday && a.tm_yday == b.tm_yday;
}

int main(void) {
    // Every day, 1900..2200, both ways, at a time of day that moves.
    int bad_days = 0, bad_tm = 0, bad_epoch = 0;
    for (int64_t day = -25567; day <= 84006; day++) {
        int64_t e = day * 86400 + ((day * 7919) % 86400 + 86400) % 86400;
        time_t te = (time_t)e;
        struct tm want, got;
        gmtime_r(&te, &want);
        civil_tm(e, &got);
        if (!same_tm(got, want)) {
            if (bad_tm++ < 3) printf("    civil_tm(%lld) = %d-%d-%d wday %d yday %d\n", (long long)e,
                                     got.tm_year + 1900, got.tm_mon + 1, got.tm_mday, got.tm_wday, got.tm_yday);
        }
        if (civil_epoch(&want) != e) bad_epoch++;
        if (civil_days(want.tm_year + 1900, want.tm_mon + 1, want.tm_mday) != day) bad_days++;
        int64_t y; int m, d;
        civil_from_days(day, &y, &m, &d);
        if (y != want.tm_year + 1900 || m != want.tm_mon + 1 || d != want.tm_mday) bad_days++;
    }
    ck(bad_tm == 0, "civil_tm matches gmtime_r for every day 1900..2200");
    ck(bad_epoch == 0, "civil_epoch matches timegm for every day 1900..2200");
    ck(bad_days == 0, "civil_days and civil_from_days agree with the C library");

    // The epoch itself, and dates people type.
    struct tm t; memset(&t, 0, sizeof(t));
    t.tm_year = 70; t.tm_mon = 0; t.tm_mday = 1;
    ck(civil_epoch(&t) == 0, "1970-01-01 00:00:00 is 0");
    t.tm_year = 126; t.tm_mon = 11; t.tm_mday = 7; t.tm_hour = 10; t.tm_min = 14; t.tm_sec = 5;
    ck(civil_epoch(&t) == (int64_t)timegm(&t), "2026-12-07 10:14:05");
    t.tm_year = 124; t.tm_mon = 1; t.tm_mday = 29; t.tm_hour = 0; t.tm_min = 0; t.tm_sec = 0;
    ck(civil_epoch(&t) == 1709164800LL, "2024-02-29, a leap day");

    // mktime's normalisation, which `date` with a UTC offset leans on: a month
    // past December is next year's, a day past the month's end runs on, an hour
    // of 24 is the next day, a negative month is last year's.
    struct tm n; memset(&n, 0, sizeof(n));
    n.tm_year = 126; n.tm_mon = 12; n.tm_mday = 1;
    struct tm r; memset(&r, 0, sizeof(r));
    r.tm_year = 127; r.tm_mon = 0; r.tm_mday = 1;
    ck(civil_epoch(&n) == civil_epoch(&r), "month 12 is January of the next year");
    n.tm_mon = -1;
    r.tm_year = 125; r.tm_mon = 11;
    ck(civil_epoch(&n) == civil_epoch(&r), "month -1 is December of the year before");
    memset(&n, 0, sizeof(n));
    n.tm_year = 126; n.tm_mon = 1; n.tm_mday = 30;          // 2026-02-30
    memset(&r, 0, sizeof(r));
    r.tm_year = 126; r.tm_mon = 2; r.tm_mday = 2;           // 2026-03-02
    ck(civil_epoch(&n) == civil_epoch(&r), "February 30 runs on into March");
    memset(&n, 0, sizeof(n));
    n.tm_year = 126; n.tm_mon = 11; n.tm_mday = 31; n.tm_hour = 23 + 3;   // UTC+3 past midnight
    struct tm out;
    civil_tm(civil_epoch(&n), &out);
    ck(out.tm_year == 127 && out.tm_mon == 0 && out.tm_mday == 1 && out.tm_hour == 2,
       "an offset that rolls New Year's Eve over");

    // Before 1970, which a negative epoch must still give the right second of.
    civil_tm(-1, &out);
    ck(out.tm_year == 69 && out.tm_mon == 11 && out.tm_mday == 31 && out.tm_hour == 23 &&
       out.tm_min == 59 && out.tm_sec == 59 && out.tm_wday == 3, "one second before the epoch");

    printf("civil_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
