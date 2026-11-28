// The Bluetooth link's secure channel (LINK.md, "Over Bluetooth"): the message
// framing, the handshake and the sealed records, with no radio and no OS in it, so
// all of it runs on the host against fixed vectors, a second implementation in
// JavaScript, and a fuzzer. shell/blelink.cpp carries it over GATT.
//
// Both sides are here. The board only ever runs the board side; the host side is
// what the tests and the fuzzer drive it with, and the linker drops it from the
// image.
#ifndef RPC_BLECHAN_H
#define RPC_BLECHAN_H

#include <stdint.h>
#include <stddef.h>
#include "mbedtls/gcm.h"

#define BLE_T_HELLO    0x01
#define BLE_T_ACCEPT   0x02
#define BLE_T_FINISH   0x03
#define BLE_T_DATA     0x04
#define BLE_T_REFUSED  0x7F

#define BLE_REF_NOT_PAIRED  1
#define BLE_REF_BUSY        2
#define BLE_REF_LATER       3
#define BLE_REF_VERSION     4

#define BLE_HELLO_LEN    114      // version, id, public key, nonce
#define BLE_ACCEPT_LEN   129      // public key, nonce, MAC
#define BLE_FINISH_LEN   32
#define BLE_PLAIN_MAX    1024
#define BLE_TAG_LEN      16
#define BLE_BODY_MAX     (BLE_PLAIN_MAX + BLE_TAG_LEN)
#define BLE_HDR          3
#define BLE_ID_LEN       16
#define BLE_SECRET_LEN   32
#define BLE_PUB_LEN      65

// Random bytes; 0 on success (mbedTLS's f_rng shape).
typedef int (*BleRng)(void *ctx, unsigned char *out, size_t n);

// --- framing ------------------------------------------------------------------

// Bytes in, whole messages out. The body never exceeds BLE_BODY_MAX: a header
// that says otherwise is an error, and the stream is dead from then on.
struct BleReader {
    uint8_t  buf[BLE_HDR + BLE_BODY_MAX];
    uint32_t have;
    bool     bad;
};
void ble_reader_init(BleReader *r);
// Takes bytes from *in (advancing it) until one message is whole. Returns 1 with
// *type, *body and *len set (valid until the next call), 0 when it needs more,
// -1 for a header announcing more than BLE_BODY_MAX.
int  ble_reader_next(BleReader *r, const uint8_t **in, uint32_t *n,
                     uint8_t *type, const uint8_t **body, uint32_t *len);

// --- the key schedule (both sides) ----------------------------------------------

struct BleKeys {
    uint8_t key_hb[32], iv_hb[12];    // host to board
    uint8_t key_bh[32], iv_bh[12];    // board to host
};

// HKDF-Expand for at most 32 bytes: HMAC(prk, label || th || 0x01).
void ble_expand(const uint8_t prk[32], const char *label, const uint8_t th[32], uint8_t *out, size_t n);

// --- one direction of sealed records ------------------------------------------------

struct BleDir {
    mbedtls_gcm_context gcm;
    uint8_t  iv[12];
    uint64_t n;
    bool     live;
};

// --- a session, either side ------------------------------------------------------------

enum BleState { BLE_S_START = 0, BLE_S_WAIT_ACCEPT, BLE_S_WAIT_FINISH, BLE_S_OPEN, BLE_S_DEAD };

struct BleSession {
    BleState state;
    bool     board;               // which side this is
    uint8_t  prk[32];
    uint8_t  th[32];              // th1, then th2, then th3
    uint8_t  hello[BLE_HELLO_LEN];
    uint8_t  priv[32];            // our ephemeral scalar, until the exchange is done
    uint8_t  secret[BLE_SECRET_LEN];
    BleRng   rng;                 // for the exchange's blinding
    void    *rctx;
    BleDir   out, in;
};

void ble_session_init(BleSession *s, bool board);
// Forget every key. Safe to call twice.
void ble_session_free(BleSession *s);

// The board's credential lookup: the secret for an id, and the account it is for.
typedef bool (*BleLookup)(void *ctx, const uint8_t id[BLE_ID_LEN], uint8_t secret[BLE_SECRET_LEN],
                          char *user, size_t cap);

// Board: a HELLO body arrived. On success writes the ACCEPT body (BLE_ACCEPT_LEN
// bytes) and `user`, and returns 0. Otherwise returns the REFUSED reason: an
// unknown id is BLE_REF_NOT_PAIRED. (A known id gets an ACCEPT, so a prober learns
// whether an id exists; with 128 random bits to guess, that tells it nothing
// useful.) `nonce_or_null` and `priv_or_null` fix the board's nonce and ephemeral
// scalar, for the test vectors only.
int  ble_board_hello(BleSession *s, const uint8_t *body, uint32_t len,
                     BleLookup lookup, void *lctx, BleRng rng, void *rctx,
                     uint8_t accept[BLE_ACCEPT_LEN], char *user, size_t user_cap,
                     const uint8_t *nonce_or_null = nullptr, const uint8_t *priv_or_null = nullptr);
// Board: a FINISH body arrived. 0 and the channel is open, or BLE_REF_NOT_PAIRED.
int  ble_board_finish(BleSession *s, const uint8_t *body, uint32_t len);

// Host: the HELLO body (BLE_HELLO_LEN bytes) for a credential. 0 on success.
int  ble_host_hello(BleSession *s, const uint8_t id[BLE_ID_LEN], const uint8_t secret[BLE_SECRET_LEN],
                    BleRng rng, void *rctx, uint8_t hello[BLE_HELLO_LEN],
                    const uint8_t *nonce_or_null = nullptr, const uint8_t *priv_or_null = nullptr);
// Host: the board's ACCEPT arrived. Checks the board's MAC; on success writes the
// FINISH body and the channel is open. -1 for a board that does not hold the secret.
int  ble_host_accept(BleSession *s, const uint8_t *body, uint32_t len, uint8_t finish[BLE_FINISH_LEN]);

// Seal `n` (1..BLE_PLAIN_MAX) bytes into one whole DATA message (header, ciphertext,
// tag) at `msg`, which holds BLE_HDR + n + BLE_TAG_LEN. Returns its length, or -1
// (not open, bad size, or the counter would wrap).
int  ble_seal(BleSession *s, const uint8_t *plain, uint32_t n, uint8_t *msg);
// Open a DATA body (as ble_reader_next gave it) into `plain` (BLE_PLAIN_MAX).
// Returns the plaintext length, or -1: a failed tag kills the session.
int  ble_open(BleSession *s, const uint8_t *body, uint32_t len, uint8_t *plain);

#endif  // RPC_BLECHAN_H
