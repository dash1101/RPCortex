// btaes.c: btstack's AES-128 block function, on mbedtls instead of rijndael.c.
//
// With ENABLE_SOFTWARE_AES128 btstack_crypto.c calls rijndaelSetupEncrypt and
// rijndaelEncrypt (3rd-party/rijndael), which bring five 1 KB tables and 2 KB of
// code into an image that already has mbedtls's AES for TLS. The link wraps those
// two calls (-Wl,--wrap, CMakeLists.txt) to the functions below, and gc-sections
// then drops rijndael.c: about 7 KB of flash on every board with Bluetooth.
//
// rk is btstack's own buffer (RKLENGTH(128) = 44 words); only the 16-byte key is
// kept in it and the key schedule is rebuilt for each block, as btstack only ever
// encrypts one or two blocks per key. The context is static: btstack runs on one
// run loop, and the 280-byte context would otherwise sit on that loop's stack.
// Checked against FIPS-197 and the RFC 4493 CMAC vectors in host/btaes_test.c.
#include <stdint.h>
#include <string.h>
#include "mbedtls/aes.h"

int __wrap_rijndaelSetupEncrypt(uint32_t *rk, const uint8_t *key, int keybits) {
    if (keybits != 128) return 0;          // btstack asks for 128 only (KEYBITS)
    memcpy(rk, key, 16);
    return 10;                             // the round count rijndael returns for 128
}

void __wrap_rijndaelEncrypt(const uint32_t *rk, int nrounds,
                            const uint8_t plaintext[16], uint8_t ciphertext[16]) {
    static mbedtls_aes_context ctx;
    (void)nrounds;
    mbedtls_aes_init(&ctx);
    mbedtls_aes_setkey_enc(&ctx, (const unsigned char *)rk, 128);
    mbedtls_aes_crypt_ecb(&ctx, MBEDTLS_AES_ENCRYPT, plaintext, ciphertext);
    mbedtls_aes_free(&ctx);
}
