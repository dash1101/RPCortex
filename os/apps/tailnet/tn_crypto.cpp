// ChaCha20, Poly1305, BLAKE2s, Salsa20 and the constructions built on them.
// See tn_crypto.h for which protocol uses what. Each primitive follows the
// document named above it; os/host/tailnet_crypto_test.cpp holds it to that
// document's test vectors and to PyNaCl / Python's hashlib for the rest.
#include "tn_crypto.h"
#include "rpc_app.h"

// No loop turned into a memcpy or memset call: in a package those are calls into
// the firmware (a supervisor call each, on an RP2350), and the copies here are
// 16 to 64 bytes inside the per-block loops.
#pragma GCC optimize("no-tree-loop-distribute-patterns")
#include "tn_mul.h"

#include <string.h>

static inline uint32_t ld32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void st32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline uint32_t rotl(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }
static inline uint32_t rotr(uint32_t v, int n) { return (v >> n) | (v << (32 - n)); }

int tn_ct_eq(const void *a, const void *b, uint32_t n) {
    const volatile uint8_t *x = (const volatile uint8_t *)a, *y = (const volatile uint8_t *)b;
    uint8_t d = 0;
    for (uint32_t i = 0; i < n; i++) d |= x[i] ^ y[i];
    return d == 0;
}

void tn_wipe(void *p, uint32_t n) {
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (n--) *v++ = 0;
}

// --- ChaCha20 (RFC 8439 section 2.3) ---------------------------------------------

#define QR(a, b, c, d)                                   \
    a += b; d ^= a; d = rotl(d, 16);                     \
    c += d; b ^= c; b = rotl(b, 12);                     \
    a += b; d ^= a; d = rotl(d, 8);                      \
    c += d; b ^= c; b = rotl(b, 7)

static void chacha_block(uint8_t out[64], const uint8_t key[32], uint32_t counter,
                         const uint8_t nonce[12]) {
    uint32_t s[16], x[16];
    s[0] = 0x61707865; s[1] = 0x3320646e; s[2] = 0x79622d32; s[3] = 0x6b206574;
    for (int i = 0; i < 8; i++) s[4 + i] = ld32(key + 4 * i);
    s[12] = counter;
    s[13] = ld32(nonce); s[14] = ld32(nonce + 4); s[15] = ld32(nonce + 8);
    // A loop, not memcpy: in a package memcpy is a call into the firmware, and on
    // an RP2350 every such call is a supervisor call, once per 64 bytes here.
    for (int i = 0; i < 16; i++) x[i] = s[i];
    for (int i = 0; i < 10; i++) {
        QR(x[0], x[4], x[8], x[12]);  QR(x[1], x[5], x[9], x[13]);
        QR(x[2], x[6], x[10], x[14]); QR(x[3], x[7], x[11], x[15]);
        QR(x[0], x[5], x[10], x[15]); QR(x[1], x[6], x[11], x[12]);
        QR(x[2], x[7], x[8], x[13]);  QR(x[3], x[4], x[9], x[14]);
    }
    for (int i = 0; i < 16; i++) st32(out + 4 * i, x[i] + s[i]);
}

static void chacha_xor(uint8_t *out, const uint8_t *in, uint32_t n, const uint8_t key[32],
                       uint32_t counter, const uint8_t nonce[12]) {
    uint8_t ks[64];
    while (n) {
        chacha_block(ks, key, counter++, nonce);
        uint32_t k = n < 64 ? n : 64;
        for (uint32_t i = 0; i < k; i++) out[i] = in[i] ^ ks[i];
        out += k; in += k; n -= k;
    }
    tn_wipe(ks, sizeof ks);
}

// --- Poly1305 (RFC 8439 section 2.5), 26-bit limbs --------------------------------
//
// The limb layout of poly1305-donna-32 (Andrew Moon): five 26-bit limbs so every
// product fits 64 bits. On a Cortex-M0+ each 32x32->64 multiply is a call to
// the firmware's __aeabi_lmul, 25 per 16-byte block.

struct Poly {
    uint32_t r[5], h[5], pad[4];
    uint8_t  buf[16];
    uint32_t left;
};

static void poly_init(Poly *p, const uint8_t key[32]) {
    p->r[0] = (ld32(key + 0)) & 0x3ffffff;
    p->r[1] = (ld32(key + 3) >> 2) & 0x3ffff03;
    p->r[2] = (ld32(key + 6) >> 4) & 0x3ffc0ff;
    p->r[3] = (ld32(key + 9) >> 6) & 0x3f03fff;
    p->r[4] = (ld32(key + 12) >> 8) & 0x00fffff;
    for (int i = 0; i < 5; i++) p->h[i] = 0;
    for (int i = 0; i < 4; i++) p->pad[i] = ld32(key + 16 + 4 * i);
    p->left = 0;
}

static void poly_blocks(Poly *p, const uint8_t *m, uint32_t n, uint32_t hibit) {
    const uint32_t r0 = p->r[0], r1 = p->r[1], r2 = p->r[2], r3 = p->r[3], r4 = p->r[4];
    const uint32_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    uint32_t h0 = p->h[0], h1 = p->h[1], h2 = p->h[2], h3 = p->h[3], h4 = p->h[4];
    while (n >= 16) {
        h0 += (ld32(m + 0)) & 0x3ffffff;
        h1 += (ld32(m + 3) >> 2) & 0x3ffffff;
        h2 += (ld32(m + 6) >> 4) & 0x3ffffff;
        h3 += (ld32(m + 9) >> 6) & 0x3ffffff;
        h4 += (ld32(m + 12) >> 8) | hibit;
        uint64_t d0 = tn_mul64(h0, r0) + tn_mul64(h1, s4) + tn_mul64(h2, s3) + tn_mul64(h3, s2) + tn_mul64(h4, s1);
        uint64_t d1 = tn_mul64(h0, r1) + tn_mul64(h1, r0) + tn_mul64(h2, s4) + tn_mul64(h3, s3) + tn_mul64(h4, s2);
        uint64_t d2 = tn_mul64(h0, r2) + tn_mul64(h1, r1) + tn_mul64(h2, r0) + tn_mul64(h3, s4) + tn_mul64(h4, s3);
        uint64_t d3 = tn_mul64(h0, r3) + tn_mul64(h1, r2) + tn_mul64(h2, r1) + tn_mul64(h3, r0) + tn_mul64(h4, s4);
        uint64_t d4 = tn_mul64(h0, r4) + tn_mul64(h1, r3) + tn_mul64(h2, r2) + tn_mul64(h3, r1) + tn_mul64(h4, r0);
        uint32_t c;
        c = (uint32_t)(d0 >> 26); h0 = (uint32_t)d0 & 0x3ffffff;
        d1 += c; c = (uint32_t)(d1 >> 26); h1 = (uint32_t)d1 & 0x3ffffff;
        d2 += c; c = (uint32_t)(d2 >> 26); h2 = (uint32_t)d2 & 0x3ffffff;
        d3 += c; c = (uint32_t)(d3 >> 26); h3 = (uint32_t)d3 & 0x3ffffff;
        d4 += c; c = (uint32_t)(d4 >> 26); h4 = (uint32_t)d4 & 0x3ffffff;
        h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffff;
        h1 += c;
        m += 16; n -= 16;
    }
    p->h[0] = h0; p->h[1] = h1; p->h[2] = h2; p->h[3] = h3; p->h[4] = h4;
}

static void poly_update(Poly *p, const uint8_t *m, uint32_t n) {
    if (p->left) {
        uint32_t want = 16 - p->left;
        if (want > n) want = n;
        memcpy(p->buf + p->left, m, want);
        p->left += want; m += want; n -= want;
        if (p->left < 16) return;
        poly_blocks(p, p->buf, 16, 1u << 24);
        p->left = 0;
    }
    uint32_t whole = n & ~15u;
    if (whole) { poly_blocks(p, m, whole, 1u << 24); m += whole; n -= whole; }
    if (n) { memcpy(p->buf, m, n); p->left = n; }
}

static void poly_finish(Poly *p, uint8_t mac[16]) {
    if (p->left) {
        p->buf[p->left] = 1;
        for (uint32_t i = p->left + 1; i < 16; i++) p->buf[i] = 0;
        poly_blocks(p, p->buf, 16, 0);
    }
    uint32_t h0 = p->h[0], h1 = p->h[1], h2 = p->h[2], h3 = p->h[3], h4 = p->h[4], c;
    c = h1 >> 26; h1 &= 0x3ffffff;
    h2 += c; c = h2 >> 26; h2 &= 0x3ffffff;
    h3 += c; c = h3 >> 26; h3 &= 0x3ffffff;
    h4 += c; c = h4 >> 26; h4 &= 0x3ffffff;
    h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffff;
    h1 += c;
    // h + -p, kept if it did not go negative (h >= p).
    uint32_t g0 = h0 + 5; c = g0 >> 26; g0 &= 0x3ffffff;
    uint32_t g1 = h1 + c; c = g1 >> 26; g1 &= 0x3ffffff;
    uint32_t g2 = h2 + c; c = g2 >> 26; g2 &= 0x3ffffff;
    uint32_t g3 = h3 + c; c = g3 >> 26; g3 &= 0x3ffffff;
    uint32_t g4 = h4 + c - (1u << 26);
    uint32_t mask = (g4 >> 31) - 1;     // all ones when g4 did not borrow
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0; h1 = (h1 & mask) | g1; h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3; h4 = (h4 & mask) | g4;
    // To 4 x 32 bits, then add the pad modulo 2^128.
    h0 = (h0) | (h1 << 26);
    h1 = (h1 >> 6) | (h2 << 20);
    h2 = (h2 >> 12) | (h3 << 14);
    h3 = (h3 >> 18) | (h4 << 8);
    uint64_t f;
    f = (uint64_t)h0 + p->pad[0];             h0 = (uint32_t)f;
    f = (uint64_t)h1 + p->pad[1] + (f >> 32); h1 = (uint32_t)f;
    f = (uint64_t)h2 + p->pad[2] + (f >> 32); h2 = (uint32_t)f;
    f = (uint64_t)h3 + p->pad[3] + (f >> 32); h3 = (uint32_t)f;
    st32(mac, h0); st32(mac + 4, h1); st32(mac + 8, h2); st32(mac + 12, h3);
    tn_wipe(p, sizeof *p);
}

// --- ChaCha20-Poly1305 AEAD (RFC 8439 section 2.8) ---------------------------------

static const uint8_t kZero16[16] = {0};

static void aead_tag(uint8_t tag[16], const uint8_t key[32], const uint8_t nonce[12],
                     const uint8_t *ad, uint32_t adlen, const uint8_t *ct, uint32_t n) {
    uint8_t otk[64];
    chacha_block(otk, key, 0, nonce);
    Poly p;
    poly_init(&p, otk);
    tn_wipe(otk, sizeof otk);
    if (adlen) { poly_update(&p, ad, adlen); if (adlen & 15) poly_update(&p, kZero16, 16 - (adlen & 15)); }
    if (n)     { poly_update(&p, ct, n);     if (n & 15)     poly_update(&p, kZero16, 16 - (n & 15)); }
    uint8_t lens[16];
    st32(lens, adlen); st32(lens + 4, 0); st32(lens + 8, n); st32(lens + 12, 0);
    poly_update(&p, lens, 16);
    poly_finish(&p, tag);
}

void tn_aead_seal(uint8_t *out, const uint8_t key[32], const uint8_t nonce[12],
                  const uint8_t *in, uint32_t n, const uint8_t *ad, uint32_t adlen) {
    chacha_xor(out, in, n, key, 1, nonce);
    aead_tag(out + n, key, nonce, ad, adlen, out, n);
}

int tn_aead_open(uint8_t *out, const uint8_t key[32], const uint8_t nonce[12],
                 const uint8_t *in, uint32_t nt, const uint8_t *ad, uint32_t adlen) {
    if (nt < 16) return -1;
    uint32_t n = nt - 16;
    uint8_t tag[16];
    aead_tag(tag, key, nonce, ad, adlen, in, n);
    if (!tn_ct_eq(tag, in + n, 16)) return -1;
    chacha_xor(out, in, n, key, 1, nonce);
    return 0;
}

void tn_nonce_be(uint8_t nonce[12], uint64_t c) {
    memset(nonce, 0, 4);
    for (int i = 0; i < 8; i++) nonce[4 + i] = (uint8_t)(c >> (56 - 8 * i));
}

void tn_nonce_le(uint8_t nonce[12], uint64_t c) {
    memset(nonce, 0, 4);
    for (int i = 0; i < 8; i++) nonce[4 + i] = (uint8_t)(c >> (8 * i));
}

// --- BLAKE2s (RFC 7693) --------------------------------------------------------------

static const uint32_t kB2sIV[8] = {
    0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A,
    0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19,
};

static const uint8_t kSigma[10][16] = {
    { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
    { 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
    { 11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4 },
    { 7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8 },
    { 9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13 },
    { 2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9 },
    { 12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11 },
    { 13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10 },
    { 6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5 },
    { 10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0 },
};

static void b2s_g(uint32_t *v, int a, int b, int c, int d, uint32_t x, uint32_t y) {
    v[a] = v[a] + v[b] + x; v[d] = rotr(v[d] ^ v[a], 16);
    v[c] = v[c] + v[d];     v[b] = rotr(v[b] ^ v[c], 12);
    v[a] = v[a] + v[b] + y; v[d] = rotr(v[d] ^ v[a], 8);
    v[c] = v[c] + v[d];     v[b] = rotr(v[b] ^ v[c], 7);
}

static void b2s_compress(TnBlake2s *s, const uint8_t *block, bool last) {
    uint32_t m[16], v[16];
    for (int i = 0; i < 16; i++) m[i] = ld32(block + 4 * i);
    for (int i = 0; i < 8; i++) { v[i] = s->h[i]; v[i + 8] = kB2sIV[i]; }
    v[12] ^= s->t[0];
    v[13] ^= s->t[1];
    if (last) v[14] = ~v[14];
    for (int r = 0; r < 10; r++) {
        const uint8_t *z = kSigma[r];
        b2s_g(v, 0, 4, 8, 12, m[z[0]], m[z[1]]);
        b2s_g(v, 1, 5, 9, 13, m[z[2]], m[z[3]]);
        b2s_g(v, 2, 6, 10, 14, m[z[4]], m[z[5]]);
        b2s_g(v, 3, 7, 11, 15, m[z[6]], m[z[7]]);
        b2s_g(v, 0, 5, 10, 15, m[z[8]], m[z[9]]);
        b2s_g(v, 1, 6, 11, 12, m[z[10]], m[z[11]]);
        b2s_g(v, 2, 7, 8, 13, m[z[12]], m[z[13]]);
        b2s_g(v, 3, 4, 9, 14, m[z[14]], m[z[15]]);
    }
    for (int i = 0; i < 8; i++) s->h[i] ^= v[i] ^ v[i + 8];
}

static void b2s_count(TnBlake2s *s, uint32_t n) {
    s->t[0] += n;
    if (s->t[0] < n) s->t[1]++;
}

void tn_blake2s_init(TnBlake2s *s, uint32_t outlen, const uint8_t *key, uint32_t keylen) {
    for (int i = 0; i < 8; i++) s->h[i] = kB2sIV[i];
    s->h[0] ^= 0x01010000u ^ (keylen << 8) ^ outlen;
    s->t[0] = s->t[1] = 0;
    s->buflen = 0;
    s->outlen = outlen;
    if (keylen) {
        memset(s->buf, 0, 64);
        memcpy(s->buf, key, keylen);
        s->buflen = 64;     // the key block is compressed when more input arrives, or at final
    }
}

void tn_blake2s_update(TnBlake2s *s, const void *inv, uint32_t n) {
    const uint8_t *in = (const uint8_t *)inv;
    while (n) {
        if (s->buflen == 64) {          // a full block and more to come: it is not the last
            b2s_count(s, 64);
            b2s_compress(s, s->buf, false);
            s->buflen = 0;
        }
        uint32_t k = 64 - s->buflen;
        if (k > n) k = n;
        memcpy(s->buf + s->buflen, in, k);
        s->buflen += k; in += k; n -= k;
    }
}

void tn_blake2s_final(TnBlake2s *s, uint8_t *out) {
    b2s_count(s, s->buflen);
    memset(s->buf + s->buflen, 0, 64 - s->buflen);
    b2s_compress(s, s->buf, true);
    uint8_t full[32];
    for (int i = 0; i < 8; i++) st32(full + 4 * i, s->h[i]);
    memcpy(out, full, s->outlen);
    tn_wipe(full, sizeof full);
    tn_wipe(s, sizeof *s);
}

void tn_blake2s(uint8_t *out, uint32_t outlen, const uint8_t *key, uint32_t keylen,
                const void *in, uint32_t n) {
    TnBlake2s s;
    tn_blake2s_init(&s, outlen, key, keylen);
    tn_blake2s_update(&s, in, n);
    tn_blake2s_final(&s, out);
}

// HMAC (RFC 2104). Keys longer than the block are hashed first; none here is.
static void hmac_parts(uint8_t out[32], const uint8_t *key, uint32_t keylen,
                       const uint8_t *a, uint32_t an, const uint8_t *b, uint32_t bn) {
    uint8_t k[64], tmp[32];
    memset(k, 0, 64);
    if (keylen > 64) tn_blake2s(k, 32, nullptr, 0, key, keylen);
    else memcpy(k, key, keylen);
    TnBlake2s s;
    for (int i = 0; i < 64; i++) k[i] ^= 0x36;
    tn_blake2s_init(&s, 32, nullptr, 0);
    tn_blake2s_update(&s, k, 64);
    if (an) tn_blake2s_update(&s, a, an);
    if (bn) tn_blake2s_update(&s, b, bn);
    tn_blake2s_final(&s, tmp);
    for (int i = 0; i < 64; i++) k[i] ^= 0x36 ^ 0x5c;
    tn_blake2s_init(&s, 32, nullptr, 0);
    tn_blake2s_update(&s, k, 64);
    tn_blake2s_update(&s, tmp, 32);
    tn_blake2s_final(&s, out);
    tn_wipe(k, sizeof k);
    tn_wipe(tmp, sizeof tmp);
}

void tn_hmac_blake2s(uint8_t out[32], const uint8_t *key, uint32_t keylen,
                     const void *in, uint32_t n) {
    hmac_parts(out, key, keylen, (const uint8_t *)in, n, nullptr, 0);
}

void tn_hkdf(uint8_t *o1, uint8_t *o2, uint8_t *o3, const uint8_t ck[32],
             const uint8_t *ikm, uint32_t ikmlen) {
    uint8_t prk[32], t[32], c;
    hmac_parts(prk, ck, 32, ikm, ikmlen, nullptr, 0);
    c = 1;
    hmac_parts(t, prk, 32, &c, 1, nullptr, 0);
    if (o1) memcpy(o1, t, 32);
    if (o2 || o3) {
        c = 2;
        hmac_parts(t, prk, 32, t, 32, &c, 1);
        if (o2) memcpy(o2, t, 32);
        if (o3) {
            c = 3;
            hmac_parts(t, prk, 32, t, 32, &c, 1);
            memcpy(o3, t, 32);
        }
    }
    tn_wipe(prk, sizeof prk);
    tn_wipe(t, sizeof t);
}

// --- Salsa20, HSalsa20, XSalsa20 (Bernstein, "Extending the Salsa20 nonce") ---------

static void salsa_rounds(uint32_t x[16]) {
    for (int i = 0; i < 10; i++) {
        x[4]  ^= rotl(x[0] + x[12], 7);   x[8]  ^= rotl(x[4] + x[0], 9);
        x[12] ^= rotl(x[8] + x[4], 13);   x[0]  ^= rotl(x[12] + x[8], 18);
        x[9]  ^= rotl(x[5] + x[1], 7);    x[13] ^= rotl(x[9] + x[5], 9);
        x[1]  ^= rotl(x[13] + x[9], 13);  x[5]  ^= rotl(x[1] + x[13], 18);
        x[14] ^= rotl(x[10] + x[6], 7);   x[2]  ^= rotl(x[14] + x[10], 9);
        x[6]  ^= rotl(x[2] + x[14], 13);  x[10] ^= rotl(x[6] + x[2], 18);
        x[3]  ^= rotl(x[15] + x[11], 7);  x[7]  ^= rotl(x[3] + x[15], 9);
        x[11] ^= rotl(x[7] + x[3], 13);   x[15] ^= rotl(x[11] + x[7], 18);
        x[1]  ^= rotl(x[0] + x[3], 7);    x[2]  ^= rotl(x[1] + x[0], 9);
        x[3]  ^= rotl(x[2] + x[1], 13);   x[0]  ^= rotl(x[3] + x[2], 18);
        x[6]  ^= rotl(x[5] + x[4], 7);    x[7]  ^= rotl(x[6] + x[5], 9);
        x[4]  ^= rotl(x[7] + x[6], 13);   x[5]  ^= rotl(x[4] + x[7], 18);
        x[11] ^= rotl(x[10] + x[9], 7);   x[8]  ^= rotl(x[11] + x[10], 9);
        x[9]  ^= rotl(x[8] + x[11], 13);  x[10] ^= rotl(x[9] + x[8], 18);
        x[12] ^= rotl(x[15] + x[14], 7);  x[13] ^= rotl(x[12] + x[15], 9);
        x[14] ^= rotl(x[13] + x[12], 13); x[15] ^= rotl(x[14] + x[13], 18);
    }
}

static void salsa_setup(uint32_t s[16], const uint8_t key[32], const uint8_t in16[16]) {
    s[0] = 0x61707865; s[5] = 0x3320646e; s[10] = 0x79622d32; s[15] = 0x6b206574;
    for (int i = 0; i < 4; i++) { s[1 + i] = ld32(key + 4 * i); s[11 + i] = ld32(key + 16 + 4 * i); }
    for (int i = 0; i < 4; i++) s[6 + i] = ld32(in16 + 4 * i);
}

static void hsalsa20(uint8_t out[32], const uint8_t key[32], const uint8_t in16[16]) {
    uint32_t x[16];
    salsa_setup(x, key, in16);
    salsa_rounds(x);
    static const uint8_t idx[8] = { 0, 5, 10, 15, 6, 7, 8, 9 };
    for (int i = 0; i < 8; i++) st32(out + 4 * i, x[idx[i]]);
    tn_wipe(x, sizeof x);
}

static void salsa_block(uint8_t out[64], const uint8_t key[32], const uint8_t nonce8[8], uint64_t ctr) {
    uint8_t in[16];
    memcpy(in, nonce8, 8);
    for (int i = 0; i < 8; i++) in[8 + i] = (uint8_t)(ctr >> (8 * i));
    uint32_t s[16], x[16];
    salsa_setup(s, key, in);
    for (int i = 0; i < 16; i++) x[i] = s[i];
    salsa_rounds(x);
    for (int i = 0; i < 16; i++) st32(out + 4 * i, x[i] + s[i]);
    tn_wipe(x, sizeof x);
    tn_wipe(s, sizeof s);
}

int tn_box_beforenm(uint8_t k[32], const uint8_t pub[32], const uint8_t priv[32]) {
    uint8_t s[32];
    int r = tn_x25519(s, priv, pub);
    hsalsa20(k, s, kZero16);
    tn_wipe(s, sizeof s);
    return r;
}

// XSalsa20 keystream from byte 32 on XORed over `in`; the first 32 bytes of the
// stream are the Poly1305 key (NaCl crypto_secretbox).
static void xsalsa_xor(uint8_t *out, const uint8_t *in, uint32_t n, const uint8_t nonce[24],
                       const uint8_t k[32], uint8_t polykey[32]) {
    uint8_t sub[32], ks[64];
    hsalsa20(sub, k, nonce);
    uint64_t ctr = 0;
    salsa_block(ks, sub, nonce + 16, ctr++);
    memcpy(polykey, ks, 32);
    uint32_t off = 32;
    while (n) {
        if (off == 64) { salsa_block(ks, sub, nonce + 16, ctr++); off = 0; }
        uint32_t take = 64 - off;
        if (take > n) take = n;
        for (uint32_t i = 0; i < take; i++) out[i] = in[i] ^ ks[off + i];
        out += take; in += take; n -= take; off += take;
    }
    tn_wipe(sub, sizeof sub);
    tn_wipe(ks, sizeof ks);
}

void tn_box_seal(uint8_t *out, const uint8_t *in, uint32_t n, const uint8_t nonce[24],
                 const uint8_t k[32]) {
    uint8_t pk[32];
    xsalsa_xor(out + 16, in, n, nonce, k, pk);
    Poly p;
    poly_init(&p, pk);
    poly_update(&p, out + 16, n);
    poly_finish(&p, out);
    tn_wipe(pk, sizeof pk);
}

int tn_box_open(uint8_t *out, const uint8_t *in, uint32_t inlen, const uint8_t nonce[24],
                const uint8_t k[32]) {
    if (inlen < 16) return -1;
    uint8_t sub[32], ks[64], tag[16];
    hsalsa20(sub, k, nonce);
    salsa_block(ks, sub, nonce + 16, 0);
    Poly p;
    poly_init(&p, ks);
    poly_update(&p, in + 16, inlen - 16);
    poly_finish(&p, tag);
    tn_wipe(sub, sizeof sub);
    tn_wipe(ks, sizeof ks);
    if (!tn_ct_eq(tag, in, 16)) return -1;
    uint8_t pk[32];
    xsalsa_xor(out, in + 16, inlen - 16, nonce, k, pk);
    tn_wipe(pk, sizeof pk);
    return 0;
}

void tn_keygen(uint8_t priv[32]) {
    fw_random_bytes(priv, 32);
    priv[0] &= 248;
    priv[31] &= 127;
    priv[31] |= 64;
}
