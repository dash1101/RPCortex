// btaes_test: btstack's AES-128 on mbedtls (core/btaes.c) against FIPS-197 and
// against btstack's own rijndael.c on random keys and blocks, called the way
// btstack_crypto.c's btstack_aes128_calc calls them.
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>

int  __wrap_rijndaelSetupEncrypt(uint32_t *rk, const uint8_t *key, int keybits);
void __wrap_rijndaelEncrypt(const uint32_t *rk, int nrounds, const uint8_t p[16], uint8_t c[16]);
int  rijndaelSetupEncrypt(uint32_t *rk, const uint8_t *key, int keybits);
void rijndaelEncrypt(const uint32_t *rk, int nrounds, const uint8_t p[16], uint8_t c[16]);

static int fails = 0;
static void calc(bool wrap, const uint8_t *key, const uint8_t *in, uint8_t *out) {
    uint32_t rk[44];
    if (wrap) { int n = __wrap_rijndaelSetupEncrypt(rk, key, 128); __wrap_rijndaelEncrypt(rk, n, in, out); }
    else      { int n = rijndaelSetupEncrypt(rk, key, 128);        rijndaelEncrypt(rk, n, in, out); }
}

int main() {
    // FIPS-197 appendix C.1
    uint8_t key[16], pt[16], ct[16];
    for (int i = 0; i < 16; i++) { key[i] = i; pt[i] = (uint8_t)(i * 0x11); }
    static const uint8_t want[16] = {0x69,0xc4,0xe0,0xd8,0x6a,0x7b,0x04,0x30,0xd8,0xcd,0xb7,0x80,0x70,0xb4,0xc5,0x5a};
    calc(true, key, pt, ct);
    if (memcmp(ct, want, 16)) { printf("FAIL FIPS-197 C.1\n"); fails++; }
    // RFC 4493 subkey step: AES-128(K, 0) for K = 2b7e1516...
    static const uint8_t k2[16] = {0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c};
    static const uint8_t l[16]  = {0x7d,0xf7,0x6b,0x0c,0x1a,0xb8,0x99,0xb3,0x3e,0x42,0xf0,0x47,0xb9,0x1b,0x54,0x6f};
    uint8_t zero[16] = {0};
    calc(true, k2, zero, ct);
    if (memcmp(ct, l, 16)) { printf("FAIL RFC 4493 L\n"); fails++; }
    // the same answer as rijndael.c for 5000 random keys and blocks
    srand(1);
    for (int n = 0; n < 5000; n++) {
        uint8_t a[16], b[16];
        for (int i = 0; i < 16; i++) { key[i] = rand(); pt[i] = rand(); }
        calc(true, key, pt, a); calc(false, key, pt, b);
        if (memcmp(a, b, 16)) { printf("FAIL random %d\n", n); fails++; break; }
    }
    if (__wrap_rijndaelSetupEncrypt((uint32_t[60]){}, key, 256) != 0) { printf("FAIL 256 accepted\n"); fails++; }
    printf("%s\n", fails ? "FAILED" : "btaes: FIPS-197, RFC 4493 L, 5000 random blocks match rijndael.c");
    return fails != 0;
}
