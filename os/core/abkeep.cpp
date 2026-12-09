#include "abkeep.h"
#include "sha256.h"
#include <string.h>

// In pieces, so a caller reading a megabyte through the uncached window can
// feed the watchdog between them.
static void hash_range(Sha256Ctx *c, const uint8_t *p, uint32_t n, void (*alive)(void)) {
    for (uint32_t at = 0; at < n; at += 32768) {
        uint32_t k = n - at > 32768 ? 32768 : n - at;
        sha256_update(c, p + at, k);
        if (alive) alive();
    }
}

AbKeep ab_keep_check(const uint8_t *part, uint32_t len, const uint8_t sha[32],
                     const uint8_t *saved, void (*alive)(void)) {
    if (!part || !len || !sha) return AB_KEEP_GONE;
    uint8_t d[32];
    Sha256Ctx c; sha256_init(&c);
    hash_range(&c, part, len, alive);
    sha256_final(&c, d);
    if (!memcmp(d, sha, 32)) return AB_KEEP_INTACT;
    if (!saved || len <= AB_KEEP_SECTOR) return AB_KEEP_GONE;
    for (uint32_t i = 0; i < AB_KEEP_SECTOR; i++)
        if (part[i] != 0xFF) return AB_KEEP_GONE;
    sha256_init(&c);
    sha256_update(&c, saved, AB_KEEP_SECTOR);
    hash_range(&c, part + AB_KEEP_SECTOR, len - AB_KEEP_SECTOR, alive);
    sha256_final(&c, d);
    return memcmp(d, sha, 32) ? AB_KEEP_GONE : AB_KEEP_RESTORABLE;
}
