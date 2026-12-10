// .gz files (gzcore.h). RFC 1952: a 10-byte header, a deflate stream, then the
// CRC-32 and the length of what was compressed, both little-endian.
#include "gzcore.h"
#include <string.h>

uint32_t uzlib_crc32(const void *data, unsigned int length, uint32_t crc);

static void *align8(void *p) { return (void *)(((uintptr_t)p + 7u) & ~(uintptr_t)7u); }

static void le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

// --- packing ------------------------------------------------------------------

static void gzw_emit(void *c, const uint8_t *data, size_t len) {
    gzw_t *w = (gzw_t *)c;
    if (w->failed) return;
    if (!w->wr(w->ctx, data, (uint32_t)len)) { w->failed = 1; return; }
    w->written += (uint32_t)len;
}

void gzw_begin(gzw_t *w, void *work, gz_write_fn wr, void *ctx, uint32_t mtime) {
    memset(w, 0, sizeof(*w));
    w->z = (gzd_t *)align8(work);
    w->zwork = (uint8_t *)w->z + sizeof(gzd_t);
    w->wr = wr; w->ctx = ctx;
    w->crc = ~0u;
    uint8_t hdr[10] = { 0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 3 };   // deflate, no flags, Unix
    le32(hdr + 4, mtime);
    gzw_emit(w, hdr, sizeof(hdr));
    gzd_init(w->z, w->zwork, gzw_emit, w);
}

int gzw_write(gzw_t *w, const uint8_t *data, uint32_t len) {
    if (w->failed) return 0;
    w->crc = uzlib_crc32(data, len, w->crc);
    w->total += len;
    gzd_write(w->z, data, len);
    return !w->failed;
}

int gzw_end(gzw_t *w) {
    gzd_finish(w->z);
    uint8_t tail[8];
    le32(tail, ~w->crc);
    le32(tail + 4, w->total);
    gzw_emit(w, tail, sizeof(tail));
    return w->failed ? GZ_ERR_WRITE : GZ_OK;
}

int gz_pack(gz_read_fn rd, gz_write_fn wr, void *ctx, void *work, uint32_t mtime,
            uint32_t *in_len, uint32_t *out_len) {
    gzw_t w;
    uint8_t *in = (uint8_t *)work + GZW_WORK;
    gzw_begin(&w, work, wr, ctx, mtime);
    for (;;) {
        int32_t n = rd(ctx, in, GZ_IN_BUF);
        if (n < 0) return GZ_ERR_READ;
        if (n == 0) break;
        if (!gzw_write(&w, in, (uint32_t)n)) return GZ_ERR_WRITE;
    }
    if (gzw_end(&w) != GZ_OK) return GZ_ERR_WRITE;
    if (in_len) *in_len = w.total;
    if (out_len) *out_len = w.written;
    return GZ_OK;
}

// --- unpacking ----------------------------------------------------------------

typedef struct {
    gz_read_fn      rd;
    void           *ctx;
    uint8_t        *buf;
    uzlib_uncomp_t *d;
    int             stopped;          // the reader returned an error, not the end
} Source;

// uzlib asks for one byte when its buffer runs out; refill it and hand one back.
static int source_byte(void *p) {
    Source *s = (Source *)p;
    uzlib_uncomp_t *d = s->d;
    int32_t n = s->rd(s->ctx, s->buf, GZ_IN_BUF);
    if (n <= 0) { if (n < 0) s->stopped = 1; return -1; }
    d->source = s->buf + 1;
    d->source_limit = s->buf + n;
    return s->buf[0];
}

int gz_unpack(gz_read_fn rd, gz_write_fn wr, void *ctx, void *work, uint32_t *out_len) {
    return gz_unpack_dict(rd, wr, ctx, work, GZ_DICT, out_len);
}

int gz_unpack_dict(gz_read_fn rd, gz_write_fn wr, void *ctx, void *work, uint32_t dict_bytes,
                   uint32_t *out_len) {
    uzlib_uncomp_t *d = (uzlib_uncomp_t *)align8(work);
    // Layout: the state, a Source (aligned), the dictionary, the buffers.
    Source  *src  = (Source *)align8((uint8_t *)d + sizeof(uzlib_uncomp_t));
    uint8_t *dict = (uint8_t *)src + sizeof(Source);
    uint8_t *in   = dict + dict_bytes;
    uint8_t *out  = in + GZ_IN_BUF;
    src->rd = rd; src->ctx = ctx; src->buf = in; src->d = d; src->stopped = 0;

    memset(d, 0, sizeof(*d));
    uzlib_uncompress_init(d, dict, dict_bytes);
    d->source = NULL;
    d->source_limit = NULL;
    d->source_read_cb = source_byte;
    d->source_read_data = src;

    int wbits = 0;
    int h = uzlib_parse_zlib_gzip_header(d, &wbits);
    if (src->stopped) return GZ_ERR_READ;
    if (h != UZLIB_HEADER_GZIP) return GZ_ERR_FORMAT;

    uint32_t total = 0;
    for (;;) {
        d->dest_start = d->dest = out;
        d->dest_limit = out + GZ_OUT_BUF;
        int r = uzlib_uncompress_chksum(d);
        uint32_t n = (uint32_t)(d->dest - out);
        if (src->stopped) return GZ_ERR_READ;
        if (r == UZLIB_CHKSUM_ERROR) return GZ_ERR_CHECK;
        if (r == UZLIB_DICT_ERROR) return GZ_ERR_WINDOW;
        if (r < 0) return GZ_ERR_DATA;
        if (n && !wr(ctx, out, n)) return GZ_ERR_WRITE;
        total += n;
        if (r == UZLIB_DONE) break;
        if (n == 0 && d->eof) return GZ_ERR_DATA;     // ran out of input mid-stream
    }
    if (d->eof) return GZ_ERR_DATA;                   // the trailer was cut short
    if (out_len) *out_len = total;
    return GZ_OK;
}

const char *gz_error(int code) {
    switch (code) {
    case GZ_OK:         return "done";
    case GZ_ERR_READ:   return "stopped while reading";
    case GZ_ERR_WRITE:  return "could not write the output (is the filesystem full?)";
    case GZ_ERR_FORMAT: return "not a gzip file";
    case GZ_ERR_DATA:   return "the compressed data is damaged or cut short";
    case GZ_ERR_CHECK:  return "the CRC-32 does not match: the file is damaged";
    case GZ_ERR_WINDOW: return "it needs more memory than this board could give it (up to 39 KB in one piece)";
    }
    return "failed";
}
