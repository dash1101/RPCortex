// Calendar dates and Unix time, both ways, in UTC.
//
// newlib's mktime and localtime carry the time-zone machinery with them (tzset,
// its limits table, and through tzset the integer scanf engine): about 9 KB of
// every image for a board whose clock is kept in UTC and offset by hand
// (System.TZ_Offset). These are the two conversions the OS actually needs,
// in a few hundred bytes. Howard Hinnant's days-from-civil algorithms, exact for
// every date the proleptic Gregorian calendar has.
//
// Pure, so os/host/civil_test.cpp checks them against the host's own timegm and
// gmtime_r across centuries, leap years and the ends of months.
#ifndef RPC_CIVIL_H
#define RPC_CIVIL_H

#include <stdint.h>
#include <time.h>

// Days since 1970-01-01 of a date. `m` is 1..12 and `d` 1..31; a day past the
// end of the month runs on into the next one, as mktime would have it.
int64_t civil_days(int64_t y, int m, int d);

// The date `days` days after 1970-01-01 (negative before it).
void civil_from_days(int64_t days, int64_t *y, int *m, int *d);

// timegm: `t` read as UTC. A month outside 0..11 moves the year (mktime's
// normalisation); seconds, minutes, hours and days out of range simply add up.
// tm_wday, tm_yday and tm_isdst are not read.
int64_t civil_epoch(const struct tm *t);

// gmtime_r: every field of `out`, tm_wday and tm_yday included; tm_isdst is 0.
void civil_tm(int64_t epoch, struct tm *out);

#endif  // RPC_CIVIL_H
