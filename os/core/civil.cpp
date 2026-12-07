#include "civil.h"

#include <string.h>

// Hinnant, "chrono-Compatible Low-Level Date Algorithms": the year is counted
// from March, so the leap day is the last day of its year and every era of 400
// years is 146097 days.
int64_t civil_days(int64_t y, int m, int d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;                                    // [0, 399]
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;   // [0, 365]
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;            // [0, 146096]
    return era * 146097 + doe - 719468;
}

void civil_from_days(int64_t z, int64_t *y, int *m, int *d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = yoe + era * 400 + (*m <= 2);
}

int64_t civil_epoch(const struct tm *t) {
    int64_t y = (int64_t)t->tm_year + 1900;
    int64_t mon = t->tm_mon;
    y += mon / 12;
    mon %= 12;
    if (mon < 0) { mon += 12; y--; }
    int64_t days = civil_days(y, (int)mon + 1, 1) + (t->tm_mday - 1);
    return days * 86400 + (int64_t)t->tm_hour * 3600 + (int64_t)t->tm_min * 60 + t->tm_sec;
}

void civil_tm(int64_t epoch, struct tm *out) {
    int64_t days = epoch / 86400, secs = epoch % 86400;
    if (secs < 0) { secs += 86400; days--; }
    int64_t y; int m, d;
    civil_from_days(days, &y, &m, &d);
    memset(out, 0, sizeof(*out));
    out->tm_year = (int)(y - 1900);
    out->tm_mon  = m - 1;
    out->tm_mday = d;
    out->tm_hour = (int)(secs / 3600);
    out->tm_min  = (int)(secs / 60 % 60);
    out->tm_sec  = (int)(secs % 60);
    int64_t w = (days + 4) % 7;                 // 1970-01-01 was a Thursday
    out->tm_wday = (int)(w < 0 ? w + 7 : w);
    out->tm_yday = (int)(days - civil_days(y, 1, 1));
}
