// core/blechan.cpp, the Bluetooth link's secure channel (LINK.md "Over Bluetooth"):
// against vectors made on WebCrypto (blechan_vectors.h, from rpcortex-studio's
// web/test/make-blechan-vectors.js, which the browser's side is also checked
// against), then every way a peer can get it wrong, then a short fuzz of all a
// peer can send before and after the handshake.
#include "../core/blechan.h"
#include "blechan_vectors.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

static int checks, fails;
static void ck(bool c, const char *what) { checks++; if (!c) { fails++; printf("  FAIL: %s\n", what); } }

static std::vector<uint8_t> unhex(const char *h) {
    std::vector<uint8_t> v;
    for (size_t i = 0; h[i] && h[i + 1]; i += 2) { unsigned x; sscanf(h + i, "%2x", &x); v.push_back((uint8_t)x); }
    return v;
}

static uint64_t g_rs = 0x9e3779b97f4a7c15ull;
static int rng(void *, unsigned char *out, size_t n) {
    for (size_t i = 0; i < n; i++) { g_rs ^= g_rs << 13; g_rs ^= g_rs >> 7; g_rs ^= g_rs << 17; out[i] = (uint8_t)g_rs; }
    return 0;
}

struct Cred { std::vector<uint8_t> id, secret; const char *user; };
static bool lookup(void *ctx, const uint8_t id[BLE_ID_LEN], uint8_t secret[BLE_SECRET_LEN], char *user, size_t cap) {
    Cred *c = (Cred *)ctx;
    if (memcmp(id, c->id.data(), BLE_ID_LEN) != 0) return false;
    memcpy(secret, c->secret.data(), BLE_SECRET_LEN);
    snprintf(user, cap, "%s", c->user);
    return true;
}

// A board and a host, handshake done, from fresh random keys.
static bool pair(BleSession *b, BleSession *h, Cred *cred) {
    ble_session_init(b, true); ble_session_init(h, false);
    uint8_t hello[BLE_HELLO_LEN], accept[BLE_ACCEPT_LEN], fin[BLE_FINISH_LEN];
    char user[24];
    return ble_host_hello(h, cred->id.data(), cred->secret.data(), rng, nullptr, hello) == 0 &&
           ble_board_hello(b, hello, sizeof(hello), lookup, cred, rng, nullptr, accept, user, sizeof(user)) == 0 &&
           ble_host_accept(h, accept, sizeof(accept), fin) == 0 &&
           ble_board_finish(b, fin, sizeof(fin)) == 0;
}

int main(void) {
    Cred cred{unhex(V_id), unhex(V_secret), "dash"};

    // --- the vectors
    BleSession b, h;
    ble_session_init(&b, true);
    ble_session_init(&h, false);
    uint8_t hello[BLE_HELLO_LEN], accept[BLE_ACCEPT_LEN], fin[BLE_FINISH_LEN];
    auto hp = unhex(V_host_priv), hn = unhex(V_host_nonce), bp = unhex(V_board_priv), bn = unhex(V_board_nonce);
    ck(ble_host_hello(&h, cred.id.data(), cred.secret.data(), rng, nullptr, hello, hn.data(), hp.data()) == 0, "host HELLO built");
    ck(unhex(V_hello) == std::vector<uint8_t>(hello, hello + sizeof(hello)), "HELLO matches the vector (so the public key from the scalar does too)");
    char user[24] = "";
    ck(ble_board_hello(&b, hello, sizeof(hello), lookup, &cred, rng, nullptr, accept, user, sizeof(user), bn.data(), bp.data()) == 0,
       "board accepts the HELLO");
    ck(!strcmp(user, "dash"), "the credential's account");
    ck(unhex(V_accept) == std::vector<uint8_t>(accept, accept + sizeof(accept)), "ACCEPT matches the vector (key, nonce, board MAC)");
    ck(ble_host_accept(&h, accept, sizeof(accept), fin) == 0, "host checks the board's MAC");
    ck(unhex(V_finish) == std::vector<uint8_t>(fin, fin + sizeof(fin)), "FINISH matches the vector");
    ck(ble_board_finish(&b, fin, sizeof(fin)) == 0, "board checks the host's MAC: open");

    uint8_t msg[BLE_HDR + BLE_BODY_MAX], plain[BLE_PLAIN_MAX];
    const char *ph[2] = {V_plain_hb0, V_plain_hb1}, *dh[2] = {V_data_hb0, V_data_hb1};
    const char *pb[2] = {V_plain_bh0, V_plain_bh1}, *db[2] = {V_data_bh0, V_data_bh1};
    for (int i = 0; i < 2; i++) {
        auto p = unhex(ph[i]);
        int n = ble_seal(&h, p.data(), (uint32_t)p.size(), msg);
        ck(n > 0 && unhex(dh[i]) == std::vector<uint8_t>(msg, msg + n), "host to board record matches the vector");
        int m = ble_open(&b, msg + BLE_HDR, (uint32_t)n - BLE_HDR, plain);
        ck(m == (int)p.size() && !memcmp(plain, p.data(), p.size()), "and the board opens it");
    }
    for (int i = 0; i < 2; i++) {
        auto p = unhex(pb[i]);
        int n = ble_seal(&b, p.data(), (uint32_t)p.size(), msg);
        ck(n > 0 && unhex(db[i]) == std::vector<uint8_t>(msg, msg + n), "board to host record matches the vector (incl. 1024 bytes)");
        int m = ble_open(&h, msg + BLE_HDR, (uint32_t)n - BLE_HDR, plain);
        ck(m == (int)p.size() && !memcmp(plain, p.data(), p.size()), "and the host opens it");
    }
    ble_session_free(&b); ble_session_free(&h);

    // --- records that must fail
    {
        BleSession b2, h2;
        ck(pair(&b2, &h2, &cred), "a fresh pair from random keys");
        int n1 = ble_seal(&h2, (const uint8_t *)"one", 3, msg);
        std::vector<uint8_t> first(msg, msg + n1);
        int n2 = ble_seal(&h2, (const uint8_t *)"two", 3, msg);
        std::vector<uint8_t> second(msg, msg + n2);
        ck(ble_open(&b2, second.data() + BLE_HDR, (uint32_t)second.size() - BLE_HDR, plain) < 0, "a record out of order fails");
        ck(b2.state == BLE_S_DEAD, "and the session is dead");
        ck(ble_open(&b2, first.data() + BLE_HDR, (uint32_t)first.size() - BLE_HDR, plain) < 0, "nothing opens after that");
        ble_session_free(&b2); ble_session_free(&h2);
    }
    {
        BleSession b2, h2;
        pair(&b2, &h2, &cred);
        int n1 = ble_seal(&h2, (const uint8_t *)"PING\n", 5, msg);
        std::vector<uint8_t> r(msg, msg + n1);
        ck(ble_open(&b2, r.data() + BLE_HDR, (uint32_t)r.size() - BLE_HDR, plain) == 5, "a record opens once");
        ck(ble_open(&b2, r.data() + BLE_HDR, (uint32_t)r.size() - BLE_HDR, plain) < 0, "the same record again (a replay) fails");
        ble_session_free(&b2); ble_session_free(&h2);
    }
    {
        BleSession b2, h2;
        pair(&b2, &h2, &cred);
        int n1 = ble_seal(&h2, (const uint8_t *)"EXEC rm -r /\n", 13, msg);
        msg[BLE_HDR + 5] ^= 0x01;
        ck(ble_open(&b2, msg + BLE_HDR, (uint32_t)n1 - BLE_HDR, plain) < 0, "a flipped bit fails its tag");
        ble_session_free(&b2); ble_session_free(&h2);
    }
    {
        BleSession b2, h2;
        pair(&b2, &h2, &cred);
        // A board's own record handed back to it (reflection): wrong key for that direction.
        int n1 = ble_seal(&b2, (const uint8_t *)"\x1eOK\n", 4, msg);
        ck(ble_open(&b2, msg + BLE_HDR, (uint32_t)n1 - BLE_HDR, plain) < 0, "a board's record reflected back to it fails");
        ble_session_free(&b2); ble_session_free(&h2);
    }
    {
        BleSession b2, h2;
        pair(&b2, &h2, &cred);
        uint8_t big[BLE_PLAIN_MAX + 1] = {0};
        ck(ble_seal(&h2, big, sizeof(big), msg) < 0, "more than 1024 bytes is not sealed");
        ck(ble_seal(&h2, big, 0, msg) < 0, "nor nothing");
        h2.out.n = 0xFFFFFFFFull;
        ck(ble_seal(&h2, big, 1, msg) < 0, "a counter at 2^32 refuses to seal");
        ble_session_free(&b2); ble_session_free(&h2);
    }

    // --- handshakes that must fail
    {
        Cred wrong = cred; wrong.secret[0] ^= 1;
        BleSession b2, h2;
        ble_session_init(&b2, true); ble_session_init(&h2, false);
        char u[24];
        ble_host_hello(&h2, wrong.id.data(), wrong.secret.data(), rng, nullptr, hello);
        ck(ble_board_hello(&b2, hello, sizeof(hello), lookup, &cred, rng, nullptr, accept, u, sizeof(u)) == 0,
           "a host with the right id and a wrong secret gets an ACCEPT (the board cannot tell yet)");
        ck(ble_host_accept(&h2, accept, sizeof(accept), fin) < 0, "but the host sees the board's MAC is wrong for its secret");
        // A host that pressed on anyway: the board refuses its FINISH.
        uint8_t junk[BLE_FINISH_LEN] = {0};
        ck(ble_board_finish(&b2, junk, sizeof(junk)) == BLE_REF_NOT_PAIRED && b2.state == BLE_S_DEAD, "a wrong FINISH: not paired");
        ble_session_free(&b2); ble_session_free(&h2);
    }
    {
        BleSession b2;
        ble_session_init(&b2, true);
        char u[24];
        auto v = unhex(V_hello);
        v[1] ^= 0xff;                                                  // an id nobody has
        ck(ble_board_hello(&b2, v.data(), (uint32_t)v.size(), lookup, &cred, rng, nullptr, accept, u, sizeof(u)) == BLE_REF_NOT_PAIRED,
           "an unknown id: not paired");
        ble_session_init(&b2, true);
        v = unhex(V_hello); v[0] = 2;
        ck(ble_board_hello(&b2, v.data(), (uint32_t)v.size(), lookup, &cred, rng, nullptr, accept, u, sizeof(u)) == BLE_REF_VERSION,
           "version 2: unsupported");
        ble_session_init(&b2, true);
        v = unhex(V_hello); v[1 + 16 + 64] ^= 0x01;                    // y no longer on the curve
        ck(ble_board_hello(&b2, v.data(), (uint32_t)v.size(), lookup, &cred, rng, nullptr, accept, u, sizeof(u)) != 0,
           "a public key off the curve is refused");
        ble_session_init(&b2, true);
        v = unhex(V_hello); v[1 + 16] = 0x02;                          // compressed form
        ck(ble_board_hello(&b2, v.data(), (uint32_t)v.size(), lookup, &cred, rng, nullptr, accept, u, sizeof(u)) != 0,
           "a compressed point is refused");
        ble_session_init(&b2, true);
        v = unhex(V_hello);
        ck(ble_board_hello(&b2, v.data(), (uint32_t)v.size() - 1, lookup, &cred, rng, nullptr, accept, u, sizeof(u)) != 0,
           "a HELLO one byte short is refused");
        ble_session_init(&b2, true);
        ck(ble_board_finish(&b2, fin, sizeof(fin)) != 0, "a FINISH before any HELLO is refused");
        ck(ble_open(&b2, msg + BLE_HDR, 20, plain) < 0, "DATA before the handshake is refused");
        ble_session_free(&b2);
    }

    // --- framing
    {
        BleReader r; ble_reader_init(&r);
        auto a = unhex(V_data_hb0), c = unhex(V_data_hb1);
        std::vector<uint8_t> s(a); s.insert(s.end(), c.begin(), c.end());
        int got = 0; size_t lens[2] = {0, 0};
        for (size_t i = 0; i < s.size(); i++) {                       // one byte at a time
            const uint8_t *in = &s[i]; uint32_t n = 1; uint8_t t; const uint8_t *body; uint32_t len;
            while (n) { int k = ble_reader_next(&r, &in, &n, &t, &body, &len); if (k == 1) { lens[got < 2 ? got : 1] = len; got++; } else break; }
        }
        ck(got == 2 && lens[0] == a.size() - 3 && lens[1] == c.size() - 3, "two messages fed a byte at a time come out whole");
        ble_reader_init(&r);
        const uint8_t *in = s.data(); uint32_t n = (uint32_t)s.size(); uint8_t t; const uint8_t *body; uint32_t len;
        int k1 = ble_reader_next(&r, &in, &n, &t, &body, &len);
        int k2 = ble_reader_next(&r, &in, &n, &t, &body, &len);
        ck(k1 == 1 && k2 == 1 && n == 0 && t == BLE_T_DATA, "two messages in one write: both, in turn");
        ble_reader_init(&r);
        uint8_t over[3] = {BLE_T_DATA, (uint8_t)((BLE_BODY_MAX + 1) >> 8), (uint8_t)(BLE_BODY_MAX + 1)};
        in = over; n = 3;
        ck(ble_reader_next(&r, &in, &n, &t, &body, &len) == -1, "a header announcing 1041 bytes kills the stream");
        uint8_t ok[3] = {1, 0, 0}; in = ok; n = 3;
        ck(ble_reader_next(&r, &in, &n, &t, &body, &len) == -1, "and it stays dead");
    }

    // --- fuzz: everything a peer can send, at every stage (ASan and UBSan watching)
    {
        int iters = getenv("RPC_FUZZ_ITERS") ? atoi(getenv("RPC_FUZZ_ITERS")) : 3000;
        auto vh = unhex(V_hello);
        int opened = 0;
        for (int i = 0; i < iters; i++) {
            BleSession b2; ble_session_init(&b2, true);
            uint8_t buf[BLE_HDR + BLE_BODY_MAX + 8];
            uint32_t n = 0; rng(nullptr, (uint8_t *)&n, 4);
            n %= sizeof(buf);
            if (i & 1) {                                              // a mutated real HELLO
                memcpy(buf, vh.data(), vh.size()); n = (uint32_t)vh.size();
                uint8_t flips; rng(nullptr, &flips, 1);
                for (int f = 0; f < (flips & 7) + 1; f++) { uint32_t at; rng(nullptr, (uint8_t *)&at, 4); buf[at % n] ^= (uint8_t)(1u << (at >> 29)); }
            } else {
                rng(nullptr, buf, n);
            }
            BleReader r; ble_reader_init(&r);
            const uint8_t *in = buf; uint32_t left = n; uint8_t t; const uint8_t *body; uint32_t len; char u[24];
            while (left) {
                int k = ble_reader_next(&r, &in, &left, &t, &body, &len);
                if (k != 1) break;
                if (b2.state == BLE_S_START) { if (ble_board_hello(&b2, body, len, lookup, &cred, rng, nullptr, accept, u, sizeof(u)) == 0) opened++; }
                else if (b2.state == BLE_S_WAIT_FINISH) ble_board_finish(&b2, body, len);
                else if (b2.state == BLE_S_OPEN) ble_open(&b2, body, len, plain);
            }
            if (i & 1) {
                char u2[24];
                BleSession b3; ble_session_init(&b3, true);
                ble_board_hello(&b3, buf, n > BLE_BODY_MAX ? BLE_BODY_MAX : n, lookup, &cred, rng, nullptr, accept, u2, sizeof(u2));
                uint8_t f2[BLE_FINISH_LEN]; rng(nullptr, f2, sizeof(f2));
                if (b3.state == BLE_S_WAIT_FINISH) ck(ble_board_finish(&b3, f2, sizeof(f2)) == BLE_REF_NOT_PAIRED, "a random FINISH never opens");
                ble_session_free(&b3);
            }
            ble_session_free(&b2);
        }
        ck(true, "fuzz ran to the end without a sanitizer report");
        (void)opened;
    }

    printf("  blechan: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
