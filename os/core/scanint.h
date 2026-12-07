// Numbers out of short fixed-format text: "2026-12-07 10:14:00", "aa:bb:cc:dd:ee:ff".
//
// The firmware used siscanf for these, newlib's integer scanf, which costs about
// 5 KB of every image (the engine, its character classes and ungetc). It was
// "free" only while mktime's time-zone code linked it anyway; core/civil.h took
// that away. Five call sites, all integers separated by punctuation, need this
// much and no more.
//
// Pure; os/host/scanint_test.cpp checks it against the host's sscanf.
#ifndef RPC_SCANINT_H
#define RPC_SCANINT_H

#include <stdint.h>

// Read integers from `s` following `pat`, the way sscanf would for the matching
// format:
//
//   'd'  a decimal number, optionally signed           (%d, %ld)
//   'u'  an unsigned decimal number                    (%u, %lu)
//   'x'  a hexadecimal number, with or without 0x      (%x)
//   ' '  any run of white space, including none
//   anything else matches itself
//
// White space before a number is skipped, as scanf does. Returns how many numbers
// were read before the first mismatch (at most `max`, into `out`), and leaves
// *end, when given, just past the last thing matched.
int scan_ints(const char *s, const char *pat, int64_t *out, int max, const char **end);

#endif  // RPC_SCANINT_H
