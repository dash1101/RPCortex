#include "fatapp.h"

#include <string.h>

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool fatapp_is(const uint8_t *head, uint32_t n) {
    return n >= 4 && memcmp(head, "RPCF", 4) == 0;
}

int fatapp_parse(const uint8_t *head, uint32_t n, uint32_t file_size,
                 FatSlice *out, int max) {
    if (!fatapp_is(head, n) || n < FATAPP_HEAD) return -1;
    uint32_t format = (uint32_t)head[4] | ((uint32_t)head[5] << 8);
    uint32_t count  = (uint32_t)head[6] | ((uint32_t)head[7] << 8);
    if (format != FATAPP_FORMAT || count < 1 || count > FATAPP_MAX || (int)count > max) return -1;
    const uint32_t table_end = FATAPP_HEAD + count * FATAPP_ENTRY;
    if (n < table_end) return -1;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = head + FATAPP_HEAD + i * FATAPP_ENTRY;
        FatSlice &s = out[i];
        // The name is copied up to its first NUL and must have one: twelve
        // letters with no end is not a name this firmware wrote.
        if (!memchr(e, 0, 12) || !e[0]) return -1;
        memcpy(s.target, e, 12);
        s.offset = le32(e + 12);
        s.size   = le32(e + 16);
        memcpy(s.sha256, e + 20, 32);
        // In the file, after the table, and not wrapping: offset + size is
        // checked as a subtraction, since both are the file's to choose.
        if (s.size == 0 || s.offset < table_end || s.offset > file_size ||
            s.size > file_size - s.offset)
            return -1;
        for (uint32_t j = 0; j < i; j++)
            if (!strcmp(out[j].target, s.target)) return -1;
    }
    return (int)count;
}

int fatapp_rank(const char *target, const char *my_arch) {
    if (!strcmp(target, my_arch)) return 3;
    if (!strcmp(target, "armv6m") && !strcmp(my_arch, "armv8m")) return 2;
    if (!strcmp(target, "wasm")) return 1;
    return 0;
}

int fatapp_pick(const FatSlice *s, int count, const char *my_arch) {
    int best = -1, score = 0;
    for (int i = 0; i < count; i++) {
        int r = fatapp_rank(s[i].target, my_arch);
        if (r > score) { best = i; score = r; }
    }
    return best;
}
