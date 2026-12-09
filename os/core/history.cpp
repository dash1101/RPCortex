#include "history.h"
#include <string.h>

// The newest line: the last one in the buffer.
static const char *newest(const HistRing *r) {
    if (!r->count) return nullptr;
    int i = (int)r->used - 2;                 // the newest line's last character
    while (i >= 0 && r->buf[i]) i--;
    return r->buf + i + 1;
}

static void drop_oldest(HistRing *r) {
    uint32_t n = (uint32_t)strlen(r->buf) + 1;
    memmove(r->buf, r->buf + n, r->used - n);
    r->used = (uint16_t)(r->used - n);
    r->count--;
}

void hist_ring_add(HistRing *r, const char *line) {
    if (!r || !line || !line[0]) return;
    uint32_t len = (uint32_t)strlen(line);
    if (len >= HIST_LINE_MAX) return;                  // not kept cut
    const char *last = newest(r);
    if (last && strcmp(last, line) == 0) return;       // no consecutive dupes
    while (r->count && (r->count >= HIST_N || r->used + len + 1 > HIST_BYTES)) drop_oldest(r);
    memcpy(r->buf + r->used, line, len + 1);
    r->used = (uint16_t)(r->used + len + 1);
    r->count++;
}

const char *hist_ring_get(const HistRing *r, int depth) {
    if (!r || depth < 0 || depth >= r->count) return nullptr;
    int skip = r->count - 1 - depth;                   // lines before it, oldest first
    const char *p = r->buf;
    while (skip--) p += strlen(p) + 1;
    return p;
}

static HistRing g_console;

void hist_reset(void) { g_console.count = 0; g_console.used = 0; }
int hist_count(void) { return g_console.count; }
void hist_add(const char *line) { hist_ring_add(&g_console, line); }
const char *hist_get(int depth) { return hist_ring_get(&g_console, depth); }
