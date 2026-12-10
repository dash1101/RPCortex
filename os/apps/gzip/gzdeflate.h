// A deflate compressor small enough for a package: LZ77 with hash chains over a
// 4 KB window, written as one fixed-Huffman block by uzlib's writer
// (uzlib/defl_static.c). Any inflater reads it; gzip on a computer included.
//
// Why not uzlib's own lz77.c: it searches the whole history for every byte, which
// is O(n * window). At a 4 KB window that is seconds for a 100 KB file on an
// RP2350 and longer on an RP2040. Hash chains look only at earlier places that
// start with the same three bytes, a few dozen at most.
//
// Memory: the caller hands in GZD_WORK_BYTES (about 18 KB) and the state; nothing
// else is allocated. Pure C, so the host builds the same file (host/gzip_test.cpp).
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "uzlib/uzlib.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GZD_WIN      4096u            // how far back a match may reach
#define GZD_BUF      (2u * GZD_WIN)   // the window plus the bytes still to encode
#define GZD_HASH     1024u            // hash heads
#define GZD_CHAIN    32               // places tried per byte, at most
#define GZD_WORK_BYTES (GZD_BUF + GZD_HASH * 2u + GZD_WIN * 2u)

typedef void (*gzd_out_fn)(void *ctx, const uint8_t *data, size_t len);

typedef struct {
    uint8_t  *buf;                    // GZD_BUF bytes
    uint16_t *head;                   // GZD_HASH: newest position + 1 per hash, 0 for none
    uint16_t *prev;                   // GZD_WIN: the position before, same hash, + 1
    uint32_t  fill;                   // bytes in buf
    uint32_t  pos;                    // the next byte to encode
    uzlib_lz77_state_t bits;          // uzlib's bit writer
    uint8_t   out[256];               // compressed bytes waiting for gzd_out_fn
    uint32_t  nout;
    gzd_out_fn emit;
    void     *ctx;
} gzd_t;

// Start a raw deflate stream. `work` is GZD_WORK_BYTES, any alignment of 2.
void gzd_init(gzd_t *z, void *work, gzd_out_fn emit, void *ctx);
// Compress `len` more bytes.
void gzd_write(gzd_t *z, const uint8_t *data, size_t len);
// Encode what is left, end the block and hand out the last bytes.
void gzd_finish(gzd_t *z);

#ifdef __cplusplus
}
#endif
