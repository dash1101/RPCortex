// The firmware a same-build A/B switch left behind (core/abkeep.h): a partition
// whose first sector the boot ROM erased is restorable from the sector saved
// before the restart, and nothing else is taken for it.
#include "abkeep.h"
#include "sha256.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int checks = 0, fails = 0;
static void ck(bool c, const char *what) { checks++; if (!c) { fails++; printf("    FAIL %s\n", what); } }

int main() {
    const uint32_t len = 200000;          // firmware length, not a whole number of sectors
    uint8_t *part = (uint8_t *)malloc(len + 8192);
    for (uint32_t i = 0; i < len + 8192; i++) part[i] = (uint8_t)(i * 31 + (i >> 9));
    uint8_t sha[32];
    Sha256Ctx c; sha256_init(&c); sha256_update(&c, part, len); sha256_final(&c, sha);
    uint8_t saved[AB_KEEP_SECTOR];
    memcpy(saved, part, sizeof(saved));
    static int alive_calls; alive_calls = 0;
    auto alive = []() { alive_calls++; };

    ck(ab_keep_check(part, len, sha, nullptr, alive) == AB_KEEP_INTACT, "untouched: intact, no sector needed");
    ck(alive_calls >= 6, "the watchdog is fed while a long partition is hashed");
    ck(ab_keep_check(part, len, sha, saved, nullptr) == AB_KEEP_INTACT, "untouched with a sector saved: still intact");

    // What the boot ROM does after a flash-update boot.
    memset(part, 0xFF, AB_KEEP_SECTOR);
    ck(ab_keep_check(part, len, sha, nullptr, nullptr) == AB_KEEP_GONE, "first sector erased, nothing saved: gone");
    ck(ab_keep_check(part, len, sha, saved, nullptr) == AB_KEEP_RESTORABLE, "first sector erased, sector saved: restorable");

    // The wrong sector (another build's) is not taken for it.
    uint8_t other[AB_KEEP_SECTOR];
    memcpy(other, saved, sizeof(other)); other[100] ^= 1;
    ck(ab_keep_check(part, len, sha, other, nullptr) == AB_KEEP_GONE, "a sector that is not the one saved: gone");

    // Written over after the switch, past the first sector.
    part[50000] ^= 0x80;
    ck(ab_keep_check(part, len, sha, saved, nullptr) == AB_KEEP_GONE, "a changed byte past the sector: gone");
    part[50000] ^= 0x80;

    // Something written into the erased sector since: not restorable, even
    // though the rest matches.
    part[10] = 0x00;
    ck(ab_keep_check(part, len, sha, saved, nullptr) == AB_KEEP_GONE, "the first sector written since: gone");
    part[10] = 0xFF;

    // Writing the sector back is going back: intact again.
    memcpy(part, saved, sizeof(saved));
    ck(ab_keep_check(part, len, sha, nullptr, nullptr) == AB_KEEP_INTACT, "with the sector written back: intact");

    ck(ab_keep_check(part, AB_KEEP_SECTOR, sha, saved, nullptr) == AB_KEEP_GONE, "a length of one sector cannot be restored this way");
    ck(ab_keep_check(nullptr, len, sha, saved, nullptr) == AB_KEEP_GONE, "no partition: gone");
    free(part);
    printf("\n  abkeep: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
