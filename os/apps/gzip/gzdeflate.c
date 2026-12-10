// The compressor (gzdeflate.h says why it is not uzlib's lz77.c).
#ifndef NDEBUG
#define NDEBUG                        // uzlib's asserts: no assert handler in a package
#endif
#include "gzdeflate.h"
#include "uzlib/defl_static.c"        // its bit writer is static, so it is included

#define MIN_MATCH 3u
#define MAX_MATCH 258u

static void flush_out(gzd_t *z) {
    if (z->nout) { z->emit(z->ctx, z->out, z->nout); z->nout = 0; }
}

static void put_byte(void *data, uint8_t b) {
    gzd_t *z = (gzd_t *)data;
    z->out[z->nout++] = b;
    if (z->nout == sizeof(z->out)) flush_out(z);
}

static inline uint32_t hash3(const uint8_t *p) {
    return (((uint32_t)p[0] << 6) ^ ((uint32_t)p[1] << 3) ^ p[2]) & (GZD_HASH - 1);
}

// Note that a match may start at `p`: needs the two bytes after it.
static inline void insert(gzd_t *z, uint32_t p) {
    if (p + MIN_MATCH > z->fill) return;
    uint32_t h = hash3(z->buf + p);
    z->prev[p & (GZD_WIN - 1)] = z->head[h];
    z->head[h] = (uint16_t)(p + 1);
}

// The longest earlier copy of what starts at pos, within the window.
static uint32_t longest(const gzd_t *z, uint32_t pos, uint32_t *dist) {
    uint32_t avail = z->fill - pos;
    if (avail < MIN_MATCH) return 0;
    uint32_t maxlen = avail < MAX_MATCH ? avail : MAX_MATCH;
    const uint8_t *s = z->buf + pos;
    uint32_t best = 0;
    uint32_t cand = z->head[hash3(s)];
    for (int chain = GZD_CHAIN; cand && chain; chain--) {
        uint32_t c = cand - 1;
        if (c >= pos || pos - c > GZD_WIN - 1) break;   // stale, or older than the chain table
        const uint8_t *t = z->buf + c;
        if (t[best] == s[best] && t[0] == s[0]) {
            uint32_t n = 0;
            while (n < maxlen && t[n] == s[n]) n++;
            if (n > best) {
                best = n; *dist = pos - c;
                if (n == maxlen) break;
            }
        }
        uint32_t next = z->prev[c & (GZD_WIN - 1)];
        if (next >= cand) break;                          // the slot was reused: the chain ends
        cand = next;
    }
    return best >= MIN_MATCH ? best : 0;
}

// Encode while enough lookahead is buffered (all of it when `final`).
static void encode(gzd_t *z, int final) {
    while (z->pos < z->fill && (final || z->pos + MAX_MATCH <= z->fill)) {
        uint32_t dist = 0;
        uint32_t n = longest(z, z->pos, &dist);
        if (n) {
            uzlib_match(&z->bits, (int)dist, (int)n);
        } else {
            uzlib_literal(&z->bits, z->buf[z->pos]);
            n = 1;
        }
        while (n--) insert(z, z->pos++);
    }
}

// Keep the last window, drop what is older, and move every stored position with it.
static void slide(gzd_t *z) {
    memmove(z->buf, z->buf + GZD_WIN, z->fill - GZD_WIN);
    z->fill -= GZD_WIN;
    z->pos  -= GZD_WIN;
    for (uint32_t i = 0; i < GZD_HASH; i++) z->head[i] = z->head[i] > GZD_WIN ? (uint16_t)(z->head[i] - GZD_WIN) : 0;
    for (uint32_t i = 0; i < GZD_WIN; i++)  z->prev[i] = z->prev[i] > GZD_WIN ? (uint16_t)(z->prev[i] - GZD_WIN) : 0;
}

void gzd_init(gzd_t *z, void *work, gzd_out_fn emit, void *ctx) {
    memset(z, 0, sizeof(*z));
    z->buf  = (uint8_t *)work;
    z->head = (uint16_t *)(z->buf + GZD_BUF);
    z->prev = z->head + GZD_HASH;
    memset(z->head, 0, (GZD_HASH + GZD_WIN) * 2u);
    z->emit = emit;
    z->ctx  = ctx;
    z->bits.dest_write_cb   = put_byte;
    z->bits.dest_write_data = z;
    uzlib_start_block(&z->bits);
}

void gzd_write(gzd_t *z, const uint8_t *data, size_t len) {
    while (len) {
        if (z->fill == GZD_BUF) slide(z);     // pos is past GZD_WIN here (encode left < MAX_MATCH)
        uint32_t room = GZD_BUF - z->fill;
        uint32_t n = len < room ? (uint32_t)len : room;
        memcpy(z->buf + z->fill, data, n);
        z->fill += n;
        data += n; len -= n;
        encode(z, 0);
    }
}

void gzd_finish(gzd_t *z) {
    encode(z, 1);
    // The end-of-block code (7 bits) and 7 of padding: whatever n bits were
    // pending, that hands out exactly the bytes the stream ends in, and what
    // is left over is padding that must NOT be written (a gzip trailer follows).
    uzlib_finish_block(&z->bits);
    flush_out(z);
}
