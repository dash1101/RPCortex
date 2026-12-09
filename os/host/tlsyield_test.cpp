// The yield points inside Mbed TLS's arithmetic (shell/tlspump.cpp).
//
// The TLS handshake pump gives the core back from inside the bignum arithmetic:
// at calls the linker wraps (-Wl,--wrap, os/CMakeLists.txt), which every
// elliptic curve field multiplication passes through, and at a hook
// os/patches/mbedtls-yield.patch puts in the two loops that are one call each,
// modular exponentiation (RSA) and modular inverse (the end of every scalar
// multiplication). That only works while Mbed TLS keeps the expensive work on
// those paths. A release that moves the field multiplication into an inline
// helper would compile, link and pass every other test, and the handshake would
// quietly hold core 0 for seconds again.
//
// So this builds the SDK's Mbed TLS the way the firmware does (the OS's
// configuration, the patch, the wraps) and runs what a handshake runs: ECDHE on
// each enabled curve, ECDSA verification on P-256 and P-384, and the bundled
// roots' own signatures, RSA and ECDSA, checked as a certificate check is. Each
// must pass its yield points many times and never go long between two.
//
// The bound is a share of the operation, since this machine is not a Pico: 3%
// for elliptic curves, where missing the inverse's points alone puts an ECDHE at
// 5% and missing the curve's puts it near 100%; 12% for an RSA check, measured at
// 6-7% here, 17-21% without the division's points (R^2 mod N, which every fresh
// key pays for) and near 100% without the exponentiation's. The device figures are what count (CHANGELOG.md);
// this is the structure that makes them possible, on any machine. Each figure
// is the best of five runs, so that a run the host's scheduler interrupted
// cannot fail it.
// The certificate's signature fields are private in Mbed TLS 3; the firmware reads
// them the same way (os/mbedtls_config.h).
#define MBEDTLS_ALLOW_PRIVATE_ACCESS
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

#include "mbedtls/bignum.h"
#include "mbedtls/ecp.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/md.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"

static int checks = 0, fails = 0;
static void ok(bool c, const char *what) {
    checks++;
    if (!c) { printf("    FAIL %s\n", what); fails++; }
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// --- the wrapped calls, as the firmware has them ----------------------------------
static uint64_t g_points, g_last_ns, g_max_gap_ns;
static void point(void) {
    uint64_t t = now_ns();
    if (t - g_last_ns > g_max_gap_ns) g_max_gap_ns = t - g_last_ns;
    g_last_ns = t;
    g_points++;
}

extern "C" int __real_mbedtls_mpi_mul_mpi(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *B);
extern "C" int __wrap_mbedtls_mpi_mul_mpi(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *B) {
    point();
    return __real_mbedtls_mpi_mul_mpi(X, A, B);
}
extern "C" int __real_mbedtls_mpi_exp_mod(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *E,
                                          const mbedtls_mpi *N, mbedtls_mpi *RR);
extern "C" int __wrap_mbedtls_mpi_exp_mod(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *E,
                                          const mbedtls_mpi *N, mbedtls_mpi *RR) {
    point();
    int r = __real_mbedtls_mpi_exp_mod(X, A, E, N, RR);
    point();
    return r;
}
extern "C" int __real_mbedtls_mpi_exp_mod_unsafe(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *E,
                                                 const mbedtls_mpi *N, mbedtls_mpi *RR);
extern "C" int __wrap_mbedtls_mpi_exp_mod_unsafe(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *E,
                                                 const mbedtls_mpi *N, mbedtls_mpi *RR) {
    point();
    int r = __real_mbedtls_mpi_exp_mod_unsafe(X, A, E, N, RR);
    point();
    return r;
}
// The hook in the patched bignum_core.c.
extern "C" void mbedtls_rpc_crypto_point(void) { point(); }


// A test generator: deterministic, which is all a test needs.
static int rng(void *, unsigned char *out, size_t n) {
    static uint64_t s = 0x9e3779b97f4a7c15ull;
    for (size_t i = 0; i < n; i++) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        out[i] = (unsigned char)s;
    }
    return 0;
}

struct Run { uint64_t points, total_ns, max_gap_ns; };

// Measures one operation. The gap before the first point and after the last count
// too: a piece of work with no point in it at all is exactly the failure.
template <typename F> static Run measure(F f) {
    g_points = 0; g_max_gap_ns = 0;
    uint64_t t0 = now_ns();
    g_last_ns = t0;
    f();
    uint64_t t1 = now_ns();
    if (t1 - g_last_ns > g_max_gap_ns) g_max_gap_ns = t1 - g_last_ns;
    return Run{g_points, t1 - t0, g_max_gap_ns};
}

// The best of five, so a host hiccup in one run (a context switch shows up as a
// long gap) cannot fail the test; a gap that is really there is there every time.
template <typename F> static Run best5(F f) {
    Run best = measure(f);
    for (int i = 0; i < 4; i++) {
        Run r = measure(f);
        if (r.max_gap_ns * best.total_ns < best.max_gap_ns * r.total_ns) best = r;
    }
    return best;
}

static void report(const char *what, const Run &r) {
    printf("    %-30s %8.2f ms  %6llu points  longest gap %6.3f ms (%4.1f%%)\n", what,
           r.total_ns / 1e6, (unsigned long long)r.points, r.max_gap_ns / 1e6,
           r.total_ns ? 100.0 * (double)r.max_gap_ns / (double)r.total_ns : 0.0);
}

// The bound, as a share of the operation (see the top of the file).
static bool cut_fine(const Run &r, unsigned pct = 3) { return r.max_gap_ns * 100 <= r.total_ns * pct; }

static void check_cut(const char *what, const Run &r, uint64_t min_points) {
    report(what, r);
    char m[160];
    snprintf(m, sizeof m, "%s passes a yield point at least %llu times", what,
             (unsigned long long)min_points);
    ok(r.points >= min_points, m);
    snprintf(m, sizeof m, "%s never goes 3%% of its length without one", what);
    ok(cut_fine(r), m);
}

static void ecdh(const char *what, mbedtls_ecp_group_id gid, uint64_t min_points) {
    mbedtls_ecp_group grp; mbedtls_mpi d, z; mbedtls_ecp_point Q;
    mbedtls_ecp_group_init(&grp); mbedtls_mpi_init(&d); mbedtls_mpi_init(&z); mbedtls_ecp_point_init(&Q);
    ok(mbedtls_ecp_group_load(&grp, gid) == 0, "curve loads");
    Run r = best5([&] {
        // A key share and the shared secret: the two scalar multiplications of an
        // ECDHE key exchange (the peer is ourselves; the work is the same).
        ok(mbedtls_ecdh_gen_public(&grp, &d, &Q, rng, nullptr) == 0, "key share");
        ok(mbedtls_ecdh_compute_shared(&grp, &z, &Q, &d, rng, nullptr) == 0, "shared secret");
    });
    check_cut(what, r, min_points);
    mbedtls_ecp_group_free(&grp); mbedtls_mpi_free(&d); mbedtls_mpi_free(&z); mbedtls_ecp_point_free(&Q);
}

static void ecdsa(const char *what, mbedtls_ecp_group_id gid, uint64_t min_points) {
    mbedtls_ecdsa_context k;
    mbedtls_ecdsa_init(&k);
    ok(mbedtls_ecdsa_genkey(&k, gid, rng, nullptr) == 0, "key");
    unsigned char hash[32], sig[MBEDTLS_ECDSA_MAX_LEN];
    size_t slen = 0;
    memset(hash, 0x5a, sizeof hash);
    ok(mbedtls_ecdsa_write_signature(&k, MBEDTLS_MD_SHA256, hash, sizeof hash, sig, sizeof sig, &slen,
                                     rng, nullptr) == 0, "signs");
    Run r = best5([&] { ok(mbedtls_ecdsa_read_signature(&k, hash, sizeof hash, sig, slen) == 0, "verifies"); });
    check_cut(what, r, min_points);
    mbedtls_ecdsa_free(&k);
}

// Each bundled root's own signature, checked with its own key: a certificate
// check exactly as a handshake makes one.
static void roots(void) {
    FILE *f = fopen("../ca_certs.pem", "rb");
    ok(f != nullptr, "the bundled roots are readable");
    if (!f) return;
    static char pem[256 * 1024];
    size_t n = fread(pem, 1, sizeof pem - 1, f);
    fclose(f);
    pem[n] = 0;
    mbedtls_x509_crt chain;
    mbedtls_x509_crt_init(&chain);
    ok(mbedtls_x509_crt_parse(&chain, (const unsigned char *)pem, n + 1) == 0, "the roots parse");
    unsigned rsa = 0, ec = 0;
    for (mbedtls_x509_crt *c = &chain; c && c->raw.p; c = c->next) {
        unsigned char h[MBEDTLS_MD_MAX_SIZE];
        const mbedtls_md_info_t *md = mbedtls_md_info_from_type(c->sig_md);
        if (!md || mbedtls_md(md, c->tbs.p, c->tbs.len, h) != 0) continue;
        size_t bits = mbedtls_pk_get_bitlen(&c->pk);
        bool is_rsa = mbedtls_pk_get_type(&c->pk) == MBEDTLS_PK_RSA;
        int vr = -1;
        Run r = best5([&] {
            // A key keeps R^2 mod N after its first check; a handshake meets every
            // key fresh, and that division is part of the check it pays for.
            if (is_rsa) mbedtls_mpi_free(&mbedtls_pk_rsa(c->pk)->RN);
            vr = mbedtls_pk_verify_ext(c->sig_pk, c->sig_opts, &c->pk, c->sig_md, h,
                                       mbedtls_md_get_size(md), c->sig.p, c->sig.len);
        });
        if (vr != 0) continue;                     // cross-signed, not self-signed: not this test's
        char what[64];
        snprintf(what, sizeof what, "%s-%u root, self-signature", is_rsa ? "RSA" : "ECDSA", (unsigned)bits);
        // Every root is checked; one line per kind and size is printed.
        static char shown[16][24]; static unsigned nshown;
        bool seen = false;
        for (unsigned i = 0; i < nshown; i++) seen |= strcmp(shown[i], what) == 0;
        if (!seen && nshown < 16) snprintf(shown[nshown++], sizeof shown[0], "%.23s", what);
        // RSA: one point per quotient limb of R^2 mod N (64 for RSA-2048) and one per
        // step of the 17-bit public exponent; 19 without the division's.
        uint64_t floor = is_rsa ? 40 : bits > 300 ? 900 : 600;
        char m[160];
        snprintf(m, sizeof m, "%s passes a yield point at least %llu times", what, (unsigned long long)floor);
        if (!seen) report(what, r);
        ok(r.points >= floor, m);
        unsigned pct = is_rsa ? 12 : 3;
        if (!cut_fine(r, pct)) {
            report(what, r);
            snprintf(m, sizeof m, "%s never goes %u%% of its length without one", what, pct);
            ok(false, m);
        }
        (is_rsa ? rsa : ec)++;
    }
    ok(rsa > 0 && ec > 0, "the bundle has both RSA and elliptic curve roots to try");
    mbedtls_x509_crt_free(&chain);
}

int main(void) {
    printf("  tlsyield\n");
    // Floors from counting on this build (each about a third of what is seen),
    // so they fail on a structural change, not on a tuning one.
    ecdh("ECDHE P-256", MBEDTLS_ECP_DP_SECP256R1, 1500);
    ecdh("ECDHE P-384", MBEDTLS_ECP_DP_SECP384R1, 2000);
    ecdh("ECDHE X25519", MBEDTLS_ECP_DP_CURVE25519, 1500);
    ecdsa("ECDSA P-256 verify", MBEDTLS_ECP_DP_SECP256R1, 600);
    ecdsa("ECDSA P-384 verify", MBEDTLS_ECP_DP_SECP384R1, 900);
    roots();
    printf("  %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
