// 32 x 32 -> 64-bit multiplication without the C library.
//
// A Cortex-M0+ multiplies 32 x 32 -> 32 only, so the compiler turns every
// widening multiply into a call to __aeabi_lmul. In a package that call is
// patched to the firmware's copy, and on an RP2350 a package's call into the
// firmware is a supervisor call: Poly1305 makes 25 of them per 16 bytes and
// X25519 about 180,000. Four 16-bit products done here cost a few cycles each
// instead. TN_SOFT_MUL forces this version on the PC so the host tests exercise
// the code the device runs.
#ifndef TN_MUL_H
#define TN_MUL_H

#include <stdint.h>

#if defined(__ARM_ARCH_6M__) || defined(TN_SOFT_MUL)
static inline uint64_t tn_mul64(uint32_t a, uint32_t b) {
    uint32_t al = a & 0xffff, ah = a >> 16, bl = b & 0xffff, bh = b >> 16;
    uint32_t ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
    uint32_t mid = (ll >> 16) + (lh & 0xffff) + (hl & 0xffff);
    uint32_t lo = (ll & 0xffff) | (mid << 16);
    uint32_t hi = hh + (lh >> 16) + (hl >> 16) + (mid >> 16);
    return ((uint64_t)hi << 32) | lo;
}
#else
static inline uint64_t tn_mul64(uint32_t a, uint32_t b) { return (uint64_t)a * b; }
#endif

#endif
