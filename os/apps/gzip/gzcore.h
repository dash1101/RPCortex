// .gz files, streamed: gz_pack writes one from a reader, gz_unpack reads one into
// a writer. The I/O is two callbacks, so the package hands in files and the host
// test (host/gzip_test.cpp) hands in memory and the computer's own gzip.
//
// Memory is the caller's, in one block each way (no allocation in here):
//   GZ_PACK_WORK    about 19 KB: the compressor (gzdeflate.h) and a read buffer
//   GZ_UNPACK_WORK  about 35 KB: 32 KB of history, which any .gz a computer made
//                   may refer back into, and the inflater's state
#pragma once
#include <stdint.h>
#include "gzdeflate.h"

#ifdef __cplusplus
extern "C" {
#endif

// Bytes read into buf (0 at the end), or negative to stop (an error, Ctrl+C).
typedef int32_t (*gz_read_fn)(void *ctx, uint8_t *buf, uint32_t cap);
// 1 when all `len` bytes were written, 0 when they could not be.
typedef int (*gz_write_fn)(void *ctx, const uint8_t *buf, uint32_t len);

enum {
    GZ_OK = 0,
    GZ_ERR_READ = -1,       // the reader stopped
    GZ_ERR_WRITE = -2,      // the writer refused
    GZ_ERR_FORMAT = -3,     // not a gzip file, or a method other than deflate
    GZ_ERR_DATA = -4,       // the compressed data is damaged
    GZ_ERR_CHECK = -5,      // it decompressed, but the CRC-32 does not match
    GZ_ERR_WINDOW = -6,     // it refers further back than the history it was given (gz_unpack_dict)
};

#define GZ_IN_BUF        4096u        // a file read is a seek and a read: fewer, larger ones
#define GZ_OUT_BUF       1024u
#define GZ_DICT          32768u
#define GZ_PACK_WORK     (GZW_WORK + GZ_IN_BUF)
#define GZ_UNPACK_WORK_FOR(dict) (sizeof(uzlib_uncomp_t) + (dict) + GZ_IN_BUF + GZ_OUT_BUF + 64u)  // 64: alignment and the reader's state
#define GZ_UNPACK_WORK   GZ_UNPACK_WORK_FOR(GZ_DICT)

// A .gz written a piece at a time, for a caller that produces its bytes rather
// than reading them from somewhere (tar). gz_pack is built on it.
typedef struct {
    gzd_t      *z;
    void       *zwork;
    gz_write_fn wr;
    void       *ctx;
    int         failed;
    uint32_t    crc, total, written;
} gzw_t;
#define GZW_WORK (sizeof(gzd_t) + GZD_WORK_BYTES + 16u)

void gzw_begin(gzw_t *w, void *work, gz_write_fn wr, void *ctx, uint32_t mtime);
int  gzw_write(gzw_t *w, const uint8_t *data, uint32_t len);   // 1, or 0 once the writer refused
int  gzw_end(gzw_t *w);                                         // GZ_OK or GZ_ERR_WRITE

// mtime: seconds since 1970 for the header, or 0 for none. *in_len and *out_len
// (either may be null) get the bytes read and written.
int gz_pack(gz_read_fn rd, gz_write_fn wr, void *ctx, void *work, uint32_t mtime,
            uint32_t *in_len, uint32_t *out_len);
int gz_unpack(gz_read_fn rd, gz_write_fn wr, void *ctx, void *work, uint32_t *out_len);

// The same with less history than deflate's 32 KB, for a board short of memory:
// work is GZ_UNPACK_WORK_FOR(dict_bytes). Enough for any file no longer than
// dict_bytes once decompressed, and for one written with a window no larger
// (this package's own gzip uses 4 KB); anything else ends in GZ_ERR_WINDOW,
// never in wrong output.
int gz_unpack_dict(gz_read_fn rd, gz_write_fn wr, void *ctx, void *work, uint32_t dict_bytes,
                   uint32_t *out_len);

const char *gz_error(int code);

#ifdef __cplusplus
}
#endif
