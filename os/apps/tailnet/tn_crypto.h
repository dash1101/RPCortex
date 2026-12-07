// The cryptography a Tailscale node needs, in the package.
//
// Four protocols, three AEADs and one hash between them:
//
//   control (ts2021)  Noise_IK_25519_ChaChaPoly_BLAKE2s, nonce = 4 zero bytes
//                     then a BIG-endian counter (controlbase/conn.go)
//   WireGuard         Noise_IKpsk2_25519_ChaChaPoly_BLAKE2s, nonce = 4 zero bytes
//                     then a LITTLE-endian counter (the WireGuard paper, 5.4.6)
//   DERP, DISCO       NaCl box: X25519, HSalsa20, XSalsa20-Poly1305
//                     (derp/derp_client.go ClientInfo; disco/disco.go)
//
// None of ChaCha20, Poly1305, BLAKE2s or Salsa20 is in the firmware's mbedTLS
// configuration, and X25519 there is the general elliptic-curve code with its
// group tables, so all of it lives here: it costs the firmware nothing (the
// Pico W image has about 8 KB of flash left) and the package runs unchanged on
// any firmware with the network calls.
//
// Written from the specifications named at each function and held to their
// published test vectors in os/host/tailnet_crypto_test.cpp. X25519 itself is
// Mike Hamburg's compact implementation (x25519.cpp, MIT licence).
#ifndef TN_CRYPTO_H
#define TN_CRYPTO_H

#include <stdint.h>
#include <stddef.h>

#define TN_KEY      32
#define TN_TAG      16

// --- X25519 (RFC 7748), x25519.cpp --------------------------------------------
// out = scalar * point. The scalar is clamped. Returns 0, or -1 when the result
// is all zeros (a low-order point: the peer sent something it should not have).
int  tn_x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]);
void tn_x25519_base(uint8_t pub[32], const uint8_t priv[32]);
// Called sixteen times during each X25519, when set. An X25519 takes about 110
// ms in a package built for the Cortex-M0+, and a WireGuard handshake does up to
// four: without this, every packet waits behind them. The hook may move other
// traffic, but must not start another X25519 (tn_engine.cpp's service hook
// handles data packets only).
extern void (*tn_x25519_yield)(void *ctx);
extern void *tn_x25519_yield_ctx;
// A fresh private key from the hardware random source, clamped.
void tn_keygen(uint8_t priv[32]);

// --- BLAKE2s (RFC 7693) ---------------------------------------------------------
struct TnBlake2s {
    uint32_t h[8];
    uint32_t t[2];
    uint8_t  buf[64];
    uint32_t buflen;
    uint32_t outlen;
};
void tn_blake2s_init(TnBlake2s *s, uint32_t outlen, const uint8_t *key, uint32_t keylen);
void tn_blake2s_update(TnBlake2s *s, const void *in, uint32_t n);
void tn_blake2s_final(TnBlake2s *s, uint8_t *out);
void tn_blake2s(uint8_t *out, uint32_t outlen, const uint8_t *key, uint32_t keylen,
                const void *in, uint32_t n);
// HMAC (RFC 2104) over BLAKE2s-256, block 64.
void tn_hmac_blake2s(uint8_t out[32], const uint8_t *key, uint32_t keylen,
                     const void *in, uint32_t n);
// The Noise/WireGuard KDF: HKDF (RFC 5869) with HMAC-BLAKE2s, empty info, `n`
// outputs of 32 bytes (1 to 3). Same bytes as Go's hkdf.New(blake2s, ikm, salt=ck, nil).
void tn_hkdf(uint8_t *out1, uint8_t *out2, uint8_t *out3,
             const uint8_t ck[32], const uint8_t *ikm, uint32_t ikmlen);

// --- ChaCha20-Poly1305 (RFC 8439) ------------------------------------------------
// `nonce` is the full 12 bytes; the caller lays out its counter (see above).
// seal writes n bytes of ciphertext and then the 16-byte tag at out+n. out may
// equal in. open returns 0 and the plaintext, or -1 (nothing trustworthy written).
void tn_aead_seal(uint8_t *out, const uint8_t key[32], const uint8_t nonce[12],
                  const uint8_t *in, uint32_t n, const uint8_t *ad, uint32_t adlen);
int  tn_aead_open(uint8_t *out, const uint8_t key[32], const uint8_t nonce[12],
                  const uint8_t *in, uint32_t n_with_tag, const uint8_t *ad, uint32_t adlen);
// The two counter layouts.
void tn_nonce_be(uint8_t nonce[12], uint64_t counter);   // ts2021 control
void tn_nonce_le(uint8_t nonce[12], uint64_t counter);   // WireGuard

// --- NaCl box (XSalsa20-Poly1305 with an X25519-derived key) ----------------------
// The precomputed key: HSalsa20(X25519(priv, pub), 0). One per peer; it is what
// both directions use.
int  tn_box_beforenm(uint8_t k[32], const uint8_t pub[32], const uint8_t priv[32]);
// secretbox with Go's layout: out = tag(16) || ciphertext(n). out must not overlap in.
void tn_box_seal(uint8_t *out, const uint8_t *in, uint32_t n,
                 const uint8_t nonce[24], const uint8_t k[32]);
// in = tag || ciphertext, inlen >= 16. Writes inlen-16 bytes. 0 or -1.
int  tn_box_open(uint8_t *out, const uint8_t *in, uint32_t inlen,
                 const uint8_t nonce[24], const uint8_t k[32]);

// Comparison that takes the same time whatever the bytes.
int  tn_ct_eq(const void *a, const void *b, uint32_t n);
void tn_wipe(void *p, uint32_t n);

#endif
