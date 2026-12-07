// X25519 (RFC 7748), for the package.
//
// Provenance: Mike Hamburg's compact X25519 from the STROBE project
// (https://sourceforge.net/p/strobe), as carried by wireguard-lwip
// (src/crypto/refc/x25519.c). Copyright (c) 2015-2016 Cryptography Research,
// Inc., released under the MIT License:
//
//   Permission is hereby granted, free of charge, to any person obtaining a copy
//   of this software and associated documentation files (the "Software"), to deal
//   in the Software without restriction, including without limitation the rights
//   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
//   copies of the Software, and to permit persons to whom the Software is
//   furnished to do so, subject to the following conditions:
//
//   The above copyright notice and this permission notice shall be included in
//   all copies or substantial portions of the Software.
//
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
//   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
//   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
//   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
//   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
//   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
//   SOFTWARE.
//
// Changes from that file: the signing half is gone; C++ (a variable named `xor`
// is an operator there); the input point is copied into an aligned local and
// used from there (the original copied it, then used the caller's pointer as
// words, which faults on a Cortex-M0+ when the point sits unaligned in a
// packet); the point's top bit is masked as RFC 7748 section 5 requires; and
// tn_x25519 reports an all-zero result.
#include "tn_crypto.h"
#include "tn_mul.h"

#include <string.h>

typedef uint32_t limb_t;
typedef uint64_t dlimb_t;
typedef int64_t  sdlimb_t;
#define WBITS  32
#define NLIMBS 8
typedef limb_t fe[NLIMBS];

static inline limb_t umaal(limb_t *carry, limb_t acc, limb_t mand, limb_t mier) {
    dlimb_t tmp = tn_mul64(mand, mier) + acc + *carry;
    *carry = (limb_t)(tmp >> WBITS);
    return (limb_t)tmp;
}
static inline limb_t adc(limb_t *carry, limb_t acc, limb_t mand) {
    dlimb_t total = (dlimb_t)*carry + acc + mand;
    *carry = (limb_t)(total >> WBITS);
    return (limb_t)total;
}
static inline limb_t adc0(limb_t *carry, limb_t acc) {
    dlimb_t total = (dlimb_t)*carry + acc;
    *carry = (limb_t)(total >> WBITS);
    return (limb_t)total;
}

// Precondition: carry is small. Result < 2^255 + 1 word, so always < 2p.
static void propagate(fe x, limb_t over) {
    over = x[NLIMBS - 1] >> (WBITS - 1) | over << 1;
    x[NLIMBS - 1] &= ~((limb_t)1 << (WBITS - 1));
    limb_t carry = over * 19;
    for (unsigned i = 0; i < NLIMBS; i++) x[i] = adc0(&carry, x[i]);
}

static void add(fe out, const fe a, const fe b) {
    limb_t carry = 0;
    for (unsigned i = 0; i < NLIMBS; i++) out[i] = adc(&carry, a[i], b[i]);
    propagate(out, carry);
}

static void sub(fe out, const fe a, const fe b) {
    sdlimb_t carry = -38;
    for (unsigned i = 0; i < NLIMBS; i++) {
        out[i] = (limb_t)(carry = carry + a[i] - b[i]);
        carry >>= WBITS;
    }
    propagate(out, (limb_t)(1 + carry));
}

static void mul(fe out, const fe a, const fe b, unsigned nb) {
    limb_t accum[2 * NLIMBS] = {0};
    limb_t carry2;
    unsigned i, j;
    for (i = 0; i < nb; i++) {
        carry2 = 0;
        limb_t mand = b[i];
        for (j = 0; j < NLIMBS; j++) accum[i + j] = umaal(&carry2, accum[i + j], mand, a[j]);
        accum[i + j] = carry2;
    }
    carry2 = 0;
    const limb_t mand = 38;
    for (j = 0; j < NLIMBS; j++) out[j] = umaal(&carry2, accum[j], mand, accum[j + NLIMBS]);
    propagate(out, carry2);
}

static void sqr(fe out, const fe a) { mul(out, a, a, NLIMBS); }
static void mul1(fe out, const fe a) { mul(out, a, out, NLIMBS); }
static void sqr1(fe a) { mul1(a, a); }

static void condswap(limb_t a[2 * NLIMBS], limb_t b[2 * NLIMBS], limb_t doswap) {
    for (unsigned i = 0; i < 2 * NLIMBS; i++) {
        limb_t x = (a[i] ^ b[i]) & doswap;
        a[i] ^= x; b[i] ^= x;
    }
}

// Reduce to the least residue mod 2^255-19. Returns all ones when it is zero.
static limb_t canon(fe x) {
    limb_t carry0 = 19;
    for (unsigned i = 0; i < NLIMBS; i++) x[i] = adc0(&carry0, x[i]);
    propagate(x, carry0);
    sdlimb_t carry = -19;
    limb_t res = 0;
    for (unsigned i = 0; i < NLIMBS; i++) {
        res |= x[i] = (limb_t)(carry += x[i]);
        carry >>= WBITS;
    }
    return (limb_t)(((dlimb_t)res - 1) >> WBITS);
}

static const limb_t a24[1] = { 121665 };

static void ladder_part1(fe xs[5]) {
    limb_t *x2 = xs[0], *z2 = xs[1], *x3 = xs[2], *z3 = xs[3], *t1 = xs[4];
    add(t1, x2, z2);   // A
    sub(z2, x2, z2);   // B
    add(x2, x3, z3);   // C
    sub(z3, x3, z3);   // D
    mul1(z3, t1);      // DA
    mul1(x2, z2);      // BC
    add(x3, z3, x2);   // DA+CB
    sub(z3, z3, x2);   // DA-CB
    sqr1(t1);          // AA
    sqr1(z2);          // BB
    sub(x2, t1, z2);   // E = AA-BB
    mul(z2, x2, a24, 1);
    add(z2, z2, t1);   // E*a24 + AA
}

static void ladder_part2(fe xs[5], const fe x1) {
    limb_t *x2 = xs[0], *z2 = xs[1], *x3 = xs[2], *z3 = xs[3], *t1 = xs[4];
    sqr1(z3);
    mul1(z3, x1);
    sqr1(x3);
    mul1(z2, x2);
    sub(x2, t1, x2);
    mul1(x2, t1);
}

static void x25519_core(fe xs[5], const uint8_t scalar[32], const fe x1) {
    limb_t swap = 0;
    limb_t *x2 = xs[0], *x3 = xs[2], *z3 = xs[3];
    memset(xs, 0, 4 * sizeof(fe));
    x2[0] = z3[0] = 1;
    memcpy(x3, x1, sizeof(fe));
    for (int i = 255; i >= 0; i--) {
        uint8_t bytei = scalar[i / 8];
        if (i / 8 == 0) bytei &= (uint8_t)~7;
        else if (i / 8 == 31) { bytei &= 0x7F; bytei |= 0x40; }
        limb_t doswap = (limb_t)(-(limb_t)((bytei >> (i % 8)) & 1));
        condswap(x2, x3, swap ^ doswap);
        swap = doswap;
        ladder_part1(xs);
        ladder_part2(xs, x1);
        // Sixteen times per operation (every 16 of the 256 steps), the caller
        // may serve its traffic: see tn_x25519_yield in tn_crypto.h.
        if (tn_x25519_yield && (i & 15) == 0) tn_x25519_yield(tn_x25519_yield_ctx);
    }
    condswap(x2, x3, swap);
}

void (*tn_x25519_yield)(void *) = nullptr;
void *tn_x25519_yield_ctx = nullptr;

int tn_x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]) {
    fe x1;
    uint8_t p[32];
    memcpy(p, point, 32);
    p[31] &= 0x7F;
    for (int i = 0; i < NLIMBS; i++)
        x1[i] = (limb_t)p[4 * i] | ((limb_t)p[4 * i + 1] << 8) |
                ((limb_t)p[4 * i + 2] << 16) | ((limb_t)p[4 * i + 3] << 24);
    fe xs[5];
    x25519_core(xs, scalar, x1);

    // z2^(p-2) by the precomputed chain, then x2 / z2.
    limb_t *x2 = xs[0], *z2 = xs[1], *z3 = xs[3];
    limb_t *prev = z2;
    static const struct { uint8_t a, c, n; } steps[13] = {
        {2, 1, 1}, {2, 1, 1}, {4, 2, 3}, {2, 4, 6}, {3, 1, 1}, {3, 2, 12}, {4, 3, 25},
        {2, 3, 25}, {2, 4, 50}, {3, 2, 125}, {3, 1, 2}, {3, 1, 2}, {3, 1, 1}
    };
    for (int i = 0; i < 13; i++) {
        limb_t *a = xs[steps[i].a];
        for (int j = steps[i].n; j > 0; j--) { sqr(a, prev); prev = a; }
        mul1(a, xs[steps[i].c]);
    }
    mul1(x2, z3);
    limb_t zero = canon(x2);
    for (int i = 0; i < NLIMBS; i++) {
        out[4 * i] = (uint8_t)x2[i];         out[4 * i + 1] = (uint8_t)(x2[i] >> 8);
        out[4 * i + 2] = (uint8_t)(x2[i] >> 16); out[4 * i + 3] = (uint8_t)(x2[i] >> 24);
    }
    tn_wipe(xs, sizeof xs);
    return zero ? -1 : 0;
}

void tn_x25519_base(uint8_t pub[32], const uint8_t priv[32]) {
    static const uint8_t base[32] = { 9 };
    tn_x25519(pub, priv, base);
}
