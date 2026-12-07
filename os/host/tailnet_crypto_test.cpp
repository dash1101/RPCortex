// tailnet_crypto_test — the tailnet package's cryptography against its specifications.
//
// A wrong byte in any of these does not fail loudly on a device: the control server
// closes the connection, a DERP server drops the client, a peer never answers a
// handshake. So each primitive is held here to the published vectors of its RFC
// (8439, 7748, 7693) and to rows computed by independent implementations
// (tailnet_crypto_vectors.inc, from gen_tailnet_vectors.py), at the lengths where
// block code goes wrong.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../include/rpc_app.h"
#include "../apps/tailnet/tn_crypto.h"

static int g_checks, g_fails;
static void ck(bool cond, const char *what) {
    g_checks++;
    if (!cond) { g_fails++; printf("  FAIL: %s\n", what); }
}

extern "C" void fw_random_bytes(void *buf, unsigned len) {
    for (unsigned i = 0; i < len; i++) ((uint8_t *)buf)[i] = (uint8_t)rand();
}

static size_t unhex(const char *h, uint8_t *out) {
    size_t n = strlen(h) / 2;
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        sscanf(h + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
    return n;
}

#include "tailnet_crypto_vectors.inc"

static uint8_t A[2048], B[2048], C[2048], D[2048], E[2048];

static void test_rfc8439() {
    // Section 2.8.2.
    uint8_t key[32], nonce[12], ad[12];
    for (int i = 0; i < 32; i++) key[i] = (uint8_t)(0x80 + i);
    unhex("070000004041424344454647", nonce);
    unhex("50515253c0c1c2c3c4c5c6c7", ad);
    const char *pt = "Ladies and Gentlemen of the class of '99: If I could offer you only one "
                     "tip for the future, sunscreen would be it.";
    uint32_t n = (uint32_t)strlen(pt);
    tn_aead_seal(A, key, nonce, (const uint8_t *)pt, n, ad, 12);
    uint8_t tag[16];
    unhex("1ae10b594f09e26a7e902ecbd0600691", tag);
    ck(memcmp(A + n, tag, 16) == 0, "RFC 8439 2.8.2 tag");
    uint8_t ct0[4];
    unhex("d31a8d34", ct0);
    ck(memcmp(A, ct0, 4) == 0, "RFC 8439 2.8.2 ciphertext starts d31a8d34");
    ck(tn_aead_open(B, key, nonce, A, n + 16, ad, 12) == 0 && memcmp(B, pt, n) == 0,
       "RFC 8439 2.8.2 opens back to the plaintext");
    A[5] ^= 1;
    ck(tn_aead_open(B, key, nonce, A, n + 16, ad, 12) != 0, "a flipped ciphertext bit is refused");
    A[5] ^= 1;
    ad[0] ^= 1;
    ck(tn_aead_open(B, key, nonce, A, n + 16, ad, 12) != 0, "a flipped associated-data bit is refused");
}

static void test_aead_vectors() {
    for (const AeadVec &v : kAead) {
        uint8_t key[32], nonce[12];
        unhex(v.key, key); unhex(v.nonce, nonce);
        size_t n = unhex(v.pt, A), an = unhex(v.ad, B), cn = unhex(v.ct, C);
        tn_aead_seal(D, key, nonce, A, (uint32_t)n, B, (uint32_t)an);
        char what[64];
        snprintf(what, sizeof what, "AEAD seal, %zu bytes, %zu of AD", n, an);
        ck(cn == n + 16 && memcmp(D, C, cn) == 0, what);
        snprintf(what, sizeof what, "AEAD open, %zu bytes", n);
        ck(tn_aead_open(E, key, nonce, C, (uint32_t)cn, B, (uint32_t)an) == 0 && memcmp(E, A, n) == 0, what);
    }
    // In place, as the WireGuard path does it.
    const AeadVec &v = kAead[8];
    uint8_t key[32], nonce[12];
    unhex(v.key, key); unhex(v.nonce, nonce);
    size_t n = unhex(v.pt, A);
    unhex(v.ct, C);
    tn_aead_seal(A, key, nonce, A, (uint32_t)n, nullptr, 0);
    ck(memcmp(A, C, n + 16) == 0, "AEAD seal in place");
    ck(tn_aead_open(A, key, nonce, A, (uint32_t)n + 16, nullptr, 0) == 0, "AEAD open in place");
}

static void test_x25519() {
    // RFC 7748 section 5.2, the iterated test: once, and a thousand times.
    uint8_t k[32] = { 9 }, u[32] = { 9 }, r[32], want[32];
    tn_x25519(r, k, u);
    unhex("422c8e7a6227d7bca1350b3e2bb7279f7897b87bb6854b783c60e80311ae3079", want);
    ck(memcmp(r, want, 32) == 0, "RFC 7748 5.2 after one iteration");
    memcpy(u, k, 32); memcpy(k, r, 32);
    for (int i = 1; i < 1000; i++) {
        tn_x25519(r, k, u);
        memcpy(u, k, 32); memcpy(k, r, 32);
    }
    unhex("684cf59ba83309552800ef566f2f4d3c1c3887c49360e3875f2eb94d99532c51", want);
    ck(memcmp(k, want, 32) == 0, "RFC 7748 5.2 after 1000 iterations");

    // RFC 7748 section 6.1: Alice and Bob agree.
    uint8_t a[32], b[32], apub[32], bpub[32], s1[32], s2[32];
    unhex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a", a);
    unhex("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb", b);
    tn_x25519_base(apub, a);
    tn_x25519_base(bpub, b);
    unhex("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a", want);
    ck(memcmp(apub, want, 32) == 0, "RFC 7748 6.1 Alice's public key");
    unhex("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f", want);
    ck(memcmp(bpub, want, 32) == 0, "RFC 7748 6.1 Bob's public key");
    tn_x25519(s1, a, bpub);
    tn_x25519(s2, b, apub);
    unhex("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742", want);
    ck(memcmp(s1, want, 32) == 0 && memcmp(s2, want, 32) == 0, "RFC 7748 6.1 shared secret");

    for (const XVec &v : kX25519) {
        uint8_t sk[32], pk[32];
        unhex(v.sk, sk); unhex(v.pk, pk); unhex(v.out, want);
        tn_x25519(r, sk, pk);
        ck(memcmp(r, want, 32) == 0, "X25519 against cryptography (random point, top bit as given)");
    }
    // An unaligned point: the original code read it as words and faulted on an M0+.
    uint8_t buf[40];
    memcpy(buf + 1, bpub, 32);
    tn_x25519(r, a, buf + 1);
    unhex("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742", want);
    ck(memcmp(r, want, 32) == 0, "X25519 with an unaligned point");
    // A low-order point gives zeros, and says so.
    uint8_t zero[32] = { 0 };
    ck(tn_x25519(r, a, zero) == -1, "X25519 of the zero point is reported");
}

static void test_blake2s() {
    // RFC 7693 appendix B.
    uint8_t d[32], want[32];
    tn_blake2s(d, 32, nullptr, 0, "abc", 3);
    unhex("508c5e8c327c14e2e1a72ba34eeb452f37458b209ed63a294d999b4c86675982", want);
    ck(memcmp(d, want, 32) == 0, "RFC 7693 BLAKE2s-256(\"abc\")");
    for (const B2Vec &v : kBlake2s) {
        uint8_t key[64];
        size_t n = unhex(v.msg, A), kl = unhex(v.key, key);
        unhex(v.digest, want);
        tn_blake2s(d, v.outlen, key, (uint32_t)kl, A, (uint32_t)n);
        char what[64];
        snprintf(what, sizeof what, "BLAKE2s, %zu bytes, %zu-byte key, %u out", n, kl, v.outlen);
        ck(memcmp(d, want, v.outlen) == 0, what);
        // Fed a byte at a time, the block boundary logic is exercised differently.
        TnBlake2s s;
        tn_blake2s_init(&s, v.outlen, key, (uint32_t)kl);
        for (size_t i = 0; i < n; i++) tn_blake2s_update(&s, A + i, 1);
        tn_blake2s_final(&s, d);
        ck(memcmp(d, want, v.outlen) == 0, "BLAKE2s, one byte at a time");
    }
    for (const HmacVec &v : kHmac) {
        uint8_t key[64], mac[32];
        size_t n = unhex(v.msg, A), kl = unhex(v.key, key);
        unhex(v.mac, want);
        tn_hmac_blake2s(mac, key, (uint32_t)kl, A, (uint32_t)n);
        ck(memcmp(mac, want, 32) == 0, "HMAC-BLAKE2s against hashlib");
    }
    for (const HkdfVec &v : kHkdf) {
        uint8_t ck_[32], o1[32], o2[32], o3[32], w1[32], w2[32], w3[32];
        unhex(v.ck, ck_);
        size_t n = unhex(v.ikm, A);
        unhex(v.t1, w1); unhex(v.t2, w2); unhex(v.t3, w3);
        tn_hkdf(o1, o2, o3, ck_, A, (uint32_t)n);
        ck(!memcmp(o1, w1, 32) && !memcmp(o2, w2, 32) && !memcmp(o3, w3, 32),
           "HKDF-BLAKE2s: three outputs as Go's hkdf reads them");
        tn_hkdf(o1, nullptr, nullptr, ck_, A, (uint32_t)n);
        ck(!memcmp(o1, w1, 32), "HKDF-BLAKE2s: one output");
    }
}

static void test_box() {
    for (const BoxVec &v : kBox) {
        uint8_t ska[32], pkb[32], k[32], kw[32], nonce[24];
        unhex(v.ska, ska); unhex(v.pkb, pkb); unhex(v.k, kw); unhex(v.nonce, nonce);
        size_t n = unhex(v.msg, A), bn = unhex(v.box, C);
        ck(tn_box_beforenm(k, pkb, ska) == 0 && memcmp(k, kw, 32) == 0, "box: shared key as PyNaCl");
        tn_box_seal(D, A, (uint32_t)n, nonce, k);
        char what[64];
        snprintf(what, sizeof what, "box: seal of %zu bytes as PyNaCl", n);
        ck(bn == n + 16 && memcmp(D, C, bn) == 0, what);
        ck(tn_box_open(E, C, (uint32_t)bn, nonce, k) == 0 && memcmp(E, A, n) == 0, "box: open");
        C[bn - 1] ^= 0x80;
        ck(tn_box_open(E, C, (uint32_t)bn, nonce, k) != 0, "box: a tampered box is refused");
    }
}

static void test_nonces() {
    uint8_t n[12], w[12];
    tn_nonce_be(n, 0x0102030405060708ull);
    unhex("000000000102030405060708", w);
    ck(memcmp(n, w, 12) == 0, "control nonce: big-endian counter after 4 zero bytes");
    tn_nonce_le(n, 0x0102030405060708ull);
    unhex("000000000807060504030201", w);
    ck(memcmp(n, w, 12) == 0, "WireGuard nonce: little-endian counter after 4 zero bytes");
}

int main() {
    test_rfc8439();
    test_aead_vectors();
    test_x25519();
    test_blake2s();
    test_box();
    test_nonces();
    printf("tailnet_crypto_test: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
