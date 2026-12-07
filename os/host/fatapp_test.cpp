// Fat packages (core/fatapp): the slice table a board reads, and which slice it
// keeps.
//
// The fixture is what tools/fatapp.py wrote for three small slices, so the device
// parser and the tool that makes the files are checked against each other, not
// each against its own idea of the format.
#include "fatapp.h"

#include <stdio.h>
#include <string.h>

static int checks = 0, fails = 0;
static void ck(bool cond, const char *what) {
    checks++;
    if (!cond) { printf("    FAIL %s\n", what); fails++; }
}

// fatapp.pack([("armv6m", b"AAAAA"), ("armv8m", b"BBBBBB"), ("wasm", b"\0asm\1\0\0\0")])
static const uint8_t kFat[] = {
    0x52, 0x50, 0x43, 0x46, 0x01, 0x00, 0x03, 0x00, 0x61, 0x72, 0x6d, 0x76, 0x36, 0x6d, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xa4, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x11, 0x77, 0x0b, 0x3e,
    0xa6, 0x57, 0xfe, 0x68, 0xcb, 0xa1, 0x96, 0x75, 0x14, 0x3e, 0x47, 0x15, 0xc8, 0xde, 0x9d, 0x76,
    0x3d, 0x3c, 0x21, 0xa8, 0x5a, 0xf6, 0xb7, 0x51, 0x3d, 0x43, 0x99, 0x7d, 0x61, 0x72, 0x6d, 0x76,
    0x38, 0x6d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xac, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00,
    0x9d, 0x98, 0x16, 0xfe, 0x3f, 0x39, 0x2f, 0xcf, 0x54, 0x7d, 0x88, 0x6a, 0x4f, 0x2d, 0x63, 0x5a,
    0xdf, 0x86, 0xcb, 0xda, 0x3e, 0x9d, 0x8f, 0x5e, 0x68, 0x7e, 0x42, 0x18, 0x81, 0x60, 0xec, 0x6d,
    0x77, 0x61, 0x73, 0x6d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb4, 0x00, 0x00, 0x00,
    0x08, 0x00, 0x00, 0x00, 0x93, 0xa4, 0x4b, 0xbb, 0x96, 0xc7, 0x51, 0x21, 0x8e, 0x4c, 0x00, 0xd4,
    0x79, 0xe4, 0xc1, 0x43, 0x58, 0x12, 0x2a, 0x38, 0x9a, 0xcc, 0xa1, 0x62, 0x05, 0xb1, 0xe4, 0xd0,
    0xdc, 0x5f, 0x94, 0x76, 0x41, 0x41, 0x41, 0x41, 0x41, 0x00, 0x00, 0x00, 0x42, 0x42, 0x42, 0x42,
    0x42, 0x42, 0x00, 0x00, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
};

static int parse(const uint8_t *b, uint32_t n, uint32_t size, FatSlice *s) {
    return fatapp_parse(b, n, size, s, FATAPP_MAX);
}

int main() {
    FatSlice s[FATAPP_MAX];
    const uint32_t N = sizeof(kFat);

    // --- what the tool wrote reads back exactly --------------------------------
    ck(fatapp_is(kFat, N), "the magic is recognised");
    int n = parse(kFat, N, N, s);
    ck(n == 3, "three slices");
    ck(n == 3 && !strcmp(s[0].target, "armv6m") && s[0].size == 5 &&
       !memcmp(kFat + s[0].offset, "AAAAA", 5), "slice 0 is the armv6m build, where it says");
    ck(n == 3 && !strcmp(s[1].target, "armv8m") && s[1].size == 6 &&
       !memcmp(kFat + s[1].offset, "BBBBBB", 6), "slice 1 is the armv8m build");
    ck(n == 3 && !strcmp(s[2].target, "wasm") && s[2].offset % 4 == 0 &&
       !memcmp(kFat + s[2].offset, "\0asm", 4), "slice 2 is the module, 4-aligned");
    ck(n == 3 && s[0].sha256[0] == 0x11 && s[0].sha256[31] == 0x7d, "the hash is carried whole");

    // --- the choice -----------------------------------------------------------------
    ck(n == 3 && fatapp_pick(s, n, "armv8m") == 1, "an RP2350 takes its own build");
    ck(n == 3 && fatapp_pick(s, n, "armv6m") == 0, "an RP2040 takes armv6m");
    ck(n == 3 && fatapp_pick(s, n, "xtensa") == 2, "an ESP32-S3 takes the WebAssembly build");
    ck(n == 3 && fatapp_pick(s, 1, "armv8m") == 0, "armv6m alone still runs on an RP2350");
    ck(n == 3 && fatapp_pick(s + 1, 1, "armv6m") == -1, "armv8m alone is refused on an RP2040");
    ck(n == 3 && fatapp_pick(s + 1, 1, "xtensa") == -1, "and on an ESP32-S3");
    ck(fatapp_rank("armv6m", "xtensa") == 0, "ARM code never runs on the ESP32-S3");
    ck(fatapp_rank("wasm", "armv6m") == 1 && fatapp_rank("armv8m", "armv8m") == 3 &&
       fatapp_rank("armv6m", "armv8m") == 2, "the table");

    // --- what a board must not trust -------------------------------------------------
    uint8_t b[sizeof(kFat)];
    ck(!fatapp_is((const uint8_t *)"\x7f" "ELF", 4) && !fatapp_is((const uint8_t *)"\0asm", 4),
       "an ELF object and a module are not fat");
    ck(parse(kFat, N, N - 1, s) == -1, "a file cut short (the last slice ends past it)");
    ck(parse(kFat, 60, N, s) == -1, "a header read short");
    memcpy(b, kFat, N); b[4] = 2;
    ck(parse(b, N, N, s) == -1, "a format this firmware does not know");
    memcpy(b, kFat, N); b[6] = 0;
    ck(parse(b, N, N, s) == -1, "no slices");
    memcpy(b, kFat, N); b[6] = 9;
    ck(parse(b, N, N, s) == -1, "more slices than the format allows");
    memcpy(b, kFat, N); memcpy(b + 8 + 52, "armv6m", 7);
    ck(parse(b, N, N, s) == -1, "the same target twice");
    memcpy(b, kFat, N); b[8 + 12] = 0x10; b[8 + 13] = 0;
    ck(parse(b, N, N, s) == -1, "a slice that starts inside the table");
    memcpy(b, kFat, N); b[8 + 16] = 0xff; b[8 + 17] = 0xff; b[8 + 18] = 0xff; b[8 + 19] = 0xff;
    ck(parse(b, N, N, s) == -1, "a size that would wrap past the end");
    memcpy(b, kFat, N); memset(b + 8, 'x', 12);
    ck(parse(b, N, N, s) == -1, "a target name with no end");
    memcpy(b, kFat, N); b[8 + 16] = 0; b[8 + 17] = 0; b[8 + 18] = 0; b[8 + 19] = 0;
    ck(parse(b, N, N, s) == -1, "an empty slice");
    FatSlice two[2];
    ck(fatapp_parse(kFat, N, N, two, 2) == -1, "more slices than the caller has room for");

    printf("fatapp_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
