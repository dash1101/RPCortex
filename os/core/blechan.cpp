// The Bluetooth link's secure channel. See blechan.h, and LINK.md "Over Bluetooth"
// for the protocol this implements; the two are kept in step.
#include "blechan.h"
#include "sha256.h"

#include <string.h>
#include "mbedtls/ecp.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/bignum.h"
#include "mbedtls/platform_util.h"

static const char kLabel[] = "RPCortex BLE link v1";

// --- framing ------------------------------------------------------------------

void ble_reader_init(BleReader *r) { r->have = 0; r->bad = false; }

int ble_reader_next(BleReader *r, const uint8_t **in, uint32_t *n,
                    uint8_t *type, const uint8_t **body, uint32_t *len) {
    if (r->bad) return -1;
    // A message handed out last time is finished with now.
    if (r->have >= BLE_HDR) {
        uint32_t want = ((uint32_t)r->buf[1] << 8 | r->buf[2]) + BLE_HDR;
        if (r->have == want) r->have = 0;
    }
    while (*n) {
        uint32_t want = BLE_HDR;
        if (r->have >= BLE_HDR) {
            uint32_t blen = (uint32_t)r->buf[1] << 8 | r->buf[2];
            if (blen > BLE_BODY_MAX) { r->bad = true; return -1; }
            want = BLE_HDR + blen;
        }
        uint32_t take = want - r->have;
        if (take > *n) take = *n;
        memcpy(r->buf + r->have, *in, take);
        r->have += take; *in += take; *n -= take;
        if (r->have == BLE_HDR) {
            uint32_t blen = (uint32_t)r->buf[1] << 8 | r->buf[2];
            if (blen > BLE_BODY_MAX) { r->bad = true; return -1; }
        }
        if (r->have >= BLE_HDR && r->have == BLE_HDR + ((uint32_t)r->buf[1] << 8 | r->buf[2])) {
            *type = r->buf[0];
            *body = r->buf + BLE_HDR;
            *len = r->have - BLE_HDR;
            return 1;
        }
    }
    return 0;
}

// --- the key schedule -----------------------------------------------------------

void ble_expand(const uint8_t prk[32], const char *label, const uint8_t th[32], uint8_t *out, size_t n) {
    uint8_t info[64];
    size_t ll = strlen(label);
    memcpy(info, label, ll);
    memcpy(info + ll, th, 32);
    info[ll + 32] = 0x01;
    uint8_t t[32];
    hmac_sha256(prk, 32, info, ll + 33, t);
    memcpy(out, t, n > 32 ? 32 : n);
    mbedtls_platform_zeroize(t, sizeof(t));
}

static void hash2(const uint8_t a[32], const uint8_t *b, size_t bn, uint8_t out[32]) {
    Sha256Ctx c;
    sha256_init(&c);
    sha256_update(&c, a, 32);
    sha256_update(&c, b, bn);
    sha256_final(&c, out);
}

static bool same(const uint8_t *a, const uint8_t *b, size_t n) {
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++) d |= (uint8_t)(a[i] ^ b[i]);
    return d == 0;
}

// th1 = SHA-256(label || HELLO body || board public key || board nonce)
static void make_th1(const uint8_t hello[BLE_HELLO_LEN], const uint8_t *pub_b, const uint8_t *nonce_b, uint8_t th1[32]) {
    Sha256Ctx c;
    sha256_init(&c);
    sha256_update(&c, kLabel, sizeof(kLabel) - 1);
    sha256_update(&c, hello, BLE_HELLO_LEN);
    sha256_update(&c, pub_b, BLE_PUB_LEN);
    sha256_update(&c, nonce_b, 32);
    sha256_final(&c, th1);
}

static void mac_of(const uint8_t prk[32], const char *label, const uint8_t th[32], uint8_t mac[32]) {
    uint8_t k[32];
    ble_expand(prk, label, th, k, 32);
    hmac_sha256(k, 32, th, 32, mac);
    mbedtls_platform_zeroize(k, sizeof(k));
}

// --- P-256 ---------------------------------------------------------------------------

// A fresh (or, for the vectors, a given) scalar and its public point.
static int ec_keypair(BleRng rng, void *rctx, const uint8_t *priv_or_null, uint8_t priv[32], uint8_t pub[BLE_PUB_LEN]) {
    mbedtls_ecp_group g; mbedtls_mpi d; mbedtls_ecp_point Q;
    mbedtls_ecp_group_init(&g); mbedtls_mpi_init(&d); mbedtls_ecp_point_init(&Q);
    int rc = -1;
    size_t olen = 0;
    if (mbedtls_ecp_group_load(&g, MBEDTLS_ECP_DP_SECP256R1) != 0) goto out;
    if (priv_or_null) {
        if (mbedtls_mpi_read_binary(&d, priv_or_null, 32) != 0 || mbedtls_ecp_check_privkey(&g, &d) != 0 ||
            mbedtls_ecp_mul(&g, &Q, &d, &g.G, rng, rctx) != 0) goto out;
    } else if (mbedtls_ecdh_gen_public(&g, &d, &Q, rng, rctx) != 0) {
        goto out;
    }
    if (mbedtls_mpi_write_binary(&d, priv, 32) != 0) goto out;
    if (mbedtls_ecp_point_write_binary(&g, &Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &olen, pub, BLE_PUB_LEN) != 0 ||
        olen != BLE_PUB_LEN) goto out;
    rc = 0;
out:
    mbedtls_ecp_point_free(&Q); mbedtls_mpi_free(&d); mbedtls_ecp_group_free(&g);
    return rc;
}

// x of priv * peer, after checking peer is a point on the curve.
static int ec_shared(BleRng rng, void *rctx, const uint8_t priv[32], const uint8_t *peer, uint8_t dh[32]) {
    if (peer[0] != 0x04) return -1;
    mbedtls_ecp_group g; mbedtls_mpi d, z; mbedtls_ecp_point P;
    mbedtls_ecp_group_init(&g); mbedtls_mpi_init(&d); mbedtls_mpi_init(&z); mbedtls_ecp_point_init(&P);
    int rc = -1;
    if (mbedtls_ecp_group_load(&g, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
        mbedtls_mpi_read_binary(&d, priv, 32) == 0 &&
        mbedtls_ecp_point_read_binary(&g, &P, peer, BLE_PUB_LEN) == 0 &&
        mbedtls_ecp_check_pubkey(&g, &P) == 0 &&
        mbedtls_ecdh_compute_shared(&g, &z, &P, &d, rng, rctx) == 0 &&
        mbedtls_mpi_write_binary(&z, dh, 32) == 0)
        rc = 0;
    mbedtls_ecp_point_free(&P); mbedtls_mpi_free(&z); mbedtls_mpi_free(&d); mbedtls_ecp_group_free(&g);
    return rc;
}

// --- sessions --------------------------------------------------------------------------

void ble_session_init(BleSession *s, bool board) {
    memset(s, 0, sizeof(*s));
    s->board = board;
    s->state = board ? BLE_S_START : BLE_S_START;
}

static void dir_free(BleDir *d) {
    if (d->live) mbedtls_gcm_free(&d->gcm);
    d->live = false;
    mbedtls_platform_zeroize(d->iv, sizeof(d->iv));
}

void ble_session_free(BleSession *s) {
    dir_free(&s->out);
    dir_free(&s->in);
    mbedtls_platform_zeroize(s, sizeof(*s));
    s->state = BLE_S_DEAD;
}

static int dir_init(BleDir *d, const uint8_t key[32], const uint8_t iv[12]) {
    mbedtls_gcm_init(&d->gcm);
    d->live = true;
    memcpy(d->iv, iv, 12);
    d->n = 0;
    return mbedtls_gcm_setkey(&d->gcm, MBEDTLS_CIPHER_ID_AES, key, 256) == 0 ? 0 : -1;
}

// th3 and the traffic keys, once both MACs are known.
static int open_channel(BleSession *s, const uint8_t mac_h[32]) {
    uint8_t th3[32];
    hash2(s->th, mac_h, 32, th3);
    BleKeys k;
    ble_expand(s->prk, "host to board key", th3, k.key_hb, 32);
    ble_expand(s->prk, "host to board iv", th3, k.iv_hb, 12);
    ble_expand(s->prk, "board to host key", th3, k.key_bh, 32);
    ble_expand(s->prk, "board to host iv", th3, k.iv_bh, 12);
    int rc;
    if (s->board) rc = dir_init(&s->in, k.key_hb, k.iv_hb) | dir_init(&s->out, k.key_bh, k.iv_bh);
    else          rc = dir_init(&s->out, k.key_hb, k.iv_hb) | dir_init(&s->in, k.key_bh, k.iv_bh);
    mbedtls_platform_zeroize(&k, sizeof(k));
    mbedtls_platform_zeroize(s->prk, sizeof(s->prk));
    mbedtls_platform_zeroize(s->secret, sizeof(s->secret));
    memcpy(s->th, th3, 32);
    s->state = rc == 0 ? BLE_S_OPEN : BLE_S_DEAD;
    return rc;
}

int ble_board_hello(BleSession *s, const uint8_t *body, uint32_t len,
                    BleLookup lookup, void *lctx, BleRng rng, void *rctx,
                    uint8_t accept[BLE_ACCEPT_LEN], char *user, size_t user_cap,
                    const uint8_t *nonce_or_null, const uint8_t *priv_or_null) {
    if (!s->board || s->state != BLE_S_START || len != BLE_HELLO_LEN) { s->state = BLE_S_DEAD; return BLE_REF_NOT_PAIRED; }
    if (body[0] != 0x01) { s->state = BLE_S_DEAD; return BLE_REF_VERSION; }
    s->state = BLE_S_DEAD;                 // until it all succeeds
    memcpy(s->hello, body, BLE_HELLO_LEN);
    if (!lookup(lctx, body + 1, s->secret, user, user_cap)) return BLE_REF_NOT_PAIRED;

    uint8_t *pub_b = accept, *nonce_b = accept + BLE_PUB_LEN, *mac_b = accept + BLE_PUB_LEN + 32;
    uint8_t priv[32], dh[32];
    int rc = BLE_REF_NOT_PAIRED;
    if (nonce_or_null) memcpy(nonce_b, nonce_or_null, 32);
    else if (rng(rctx, nonce_b, 32) != 0) goto out;
    if (ec_keypair(rng, rctx, priv_or_null, priv, pub_b) != 0) goto out;
    if (ec_shared(rng, rctx, priv, body + 1 + BLE_ID_LEN, dh) != 0) goto out;   // not a point: refused

    hmac_sha256(s->secret, BLE_SECRET_LEN, dh, 32, s->prk);       // HKDF-Extract(salt = secret, ikm = dh)
    make_th1(s->hello, pub_b, nonce_b, s->th);
    mac_of(s->prk, "board finished", s->th, mac_b);
    hash2(s->th, mac_b, 32, s->th);                                // th2
    s->state = BLE_S_WAIT_FINISH;
    rc = 0;
out:
    mbedtls_platform_zeroize(priv, sizeof(priv));
    mbedtls_platform_zeroize(dh, sizeof(dh));
    return rc;
}

int ble_board_finish(BleSession *s, const uint8_t *body, uint32_t len) {
    if (!s->board || s->state != BLE_S_WAIT_FINISH || len != BLE_FINISH_LEN) { s->state = BLE_S_DEAD; return BLE_REF_NOT_PAIRED; }
    uint8_t want[32];
    mac_of(s->prk, "host finished", s->th, want);
    bool ok = same(want, body, 32);
    mbedtls_platform_zeroize(want, sizeof(want));
    if (!ok) { s->state = BLE_S_DEAD; return BLE_REF_NOT_PAIRED; }
    return open_channel(s, body) == 0 ? 0 : BLE_REF_NOT_PAIRED;
}

int ble_host_hello(BleSession *s, const uint8_t id[BLE_ID_LEN], const uint8_t secret[BLE_SECRET_LEN],
                   BleRng rng, void *rctx, uint8_t hello[BLE_HELLO_LEN],
                   const uint8_t *nonce_or_null, const uint8_t *priv_or_null) {
    if (s->board || s->state != BLE_S_START) return -1;
    s->rng = rng; s->rctx = rctx;
    hello[0] = 0x01;
    memcpy(hello + 1, id, BLE_ID_LEN);
    if (ec_keypair(rng, rctx, priv_or_null, s->priv, hello + 1 + BLE_ID_LEN) != 0) return -1;
    uint8_t *nonce = hello + 1 + BLE_ID_LEN + BLE_PUB_LEN;
    if (nonce_or_null) memcpy(nonce, nonce_or_null, 32);
    else if (rng(rctx, nonce, 32) != 0) return -1;
    memcpy(s->hello, hello, BLE_HELLO_LEN);
    memcpy(s->secret, secret, BLE_SECRET_LEN);
    s->state = BLE_S_WAIT_ACCEPT;
    return 0;
}

int ble_host_accept(BleSession *s, const uint8_t *body, uint32_t len, uint8_t finish[BLE_FINISH_LEN]) {
    if (s->board || s->state != BLE_S_WAIT_ACCEPT || len != BLE_ACCEPT_LEN) { s->state = BLE_S_DEAD; return -1; }
    s->state = BLE_S_DEAD;
    const uint8_t *pub_b = body, *nonce_b = body + BLE_PUB_LEN, *mac_b = body + BLE_PUB_LEN + 32;
    uint8_t dh[32], want[32];
    if (ec_shared(s->rng, s->rctx, s->priv, pub_b, dh) != 0) return -1;
    mbedtls_platform_zeroize(s->priv, sizeof(s->priv));
    hmac_sha256(s->secret, BLE_SECRET_LEN, dh, 32, s->prk);
    mbedtls_platform_zeroize(dh, sizeof(dh));
    make_th1(s->hello, pub_b, nonce_b, s->th);
    mac_of(s->prk, "board finished", s->th, want);
    if (!same(want, mac_b, 32)) return -1;
    hash2(s->th, mac_b, 32, s->th);                                // th2
    mac_of(s->prk, "host finished", s->th, finish);
    return open_channel(s, finish);
}

// --- records ----------------------------------------------------------------------------

static void nonce_for(const BleDir *d, uint8_t nonce[12]) {
    memcpy(nonce, d->iv, 12);
    for (int i = 0; i < 8; i++) nonce[4 + i] ^= (uint8_t)(d->n >> (56 - 8 * i));
}

int ble_seal(BleSession *s, const uint8_t *plain, uint32_t n, uint8_t *msg) {
    if (s->state != BLE_S_OPEN || n == 0 || n > BLE_PLAIN_MAX || s->out.n >= 0xFFFFFFFFull) return -1;
    uint32_t blen = n + BLE_TAG_LEN;
    msg[0] = BLE_T_DATA; msg[1] = (uint8_t)(blen >> 8); msg[2] = (uint8_t)blen;
    uint8_t nonce[12];
    nonce_for(&s->out, nonce);
    if (mbedtls_gcm_crypt_and_tag(&s->out.gcm, MBEDTLS_GCM_ENCRYPT, n, nonce, 12, msg, BLE_HDR,
                                  plain, msg + BLE_HDR, BLE_TAG_LEN, msg + BLE_HDR + n) != 0) {
        s->state = BLE_S_DEAD;
        return -1;
    }
    s->out.n++;
    return (int)(BLE_HDR + blen);
}

int ble_open(BleSession *s, const uint8_t *body, uint32_t len, uint8_t *plain) {
    if (s->state != BLE_S_OPEN || len <= BLE_TAG_LEN || len > BLE_BODY_MAX || s->in.n >= 0xFFFFFFFFull) {
        s->state = BLE_S_DEAD;
        return -1;
    }
    uint32_t n = len - BLE_TAG_LEN;
    uint8_t hdr[BLE_HDR] = { BLE_T_DATA, (uint8_t)(len >> 8), (uint8_t)len };
    uint8_t nonce[12];
    nonce_for(&s->in, nonce);
    if (mbedtls_gcm_auth_decrypt(&s->in.gcm, n, nonce, 12, hdr, BLE_HDR, body + n, BLE_TAG_LEN, body, plain) != 0) {
        mbedtls_platform_zeroize(plain, n);
        s->state = BLE_S_DEAD;
        return -1;
    }
    s->in.n++;
    return (int)n;
}
