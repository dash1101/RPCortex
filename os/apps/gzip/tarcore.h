// tar archives (POSIX ustar), written a header at a time and read by a push
// parser that takes bytes in any chunk sizes, so a .tar.gz is read straight out
// of the inflater with nothing in between. Pure C (host/gzip_test.cpp checks it
// against the computer's tar).
//
// Reads what computers write: ustar, GNU long names ('L') and pax headers
// ('x': its path= wins). Links, devices and the like are skipped, and said so.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TAR_BLOCK 512u
#define TAR_NAME_MAX 160u                 // the longest path this side keeps

// A header for a file (is_dir 0) or a folder (is_dir 1). Returns 0 when the name
// does not fit ustar's 100 + 155 characters split at a '/'.
int tar_header(uint8_t blk[TAR_BLOCK], const char *name, uint32_t size, int is_dir, uint32_t mtime);

// A name from an archive made safe to extract under the current folder: leading
// '/' and "./" removed, empty parts dropped. Returns 0 (and leaves out alone)
// for a name with a ".." part, which would reach outside it, or nothing left.
int tar_safe_name(const char *in, char *out, unsigned cap);

enum { TAR_FILE = 0, TAR_DIR = 1, TAR_OTHER = 2 };

typedef struct {
    // A new entry. Return 1 to be handed its data, 0 to skip it. `name` is as
    // stored (run it through tar_safe_name before using it as a path).
    int  (*entry)(void *ctx, const char *name, uint32_t size, int kind);
    // Its data, in pieces. Return 0 to stop the whole read (a write failed).
    int  (*data)(void *ctx, const uint8_t *buf, uint32_t len);
    // The entry's last byte has been handed over.
    int  (*done)(void *ctx);
    void *ctx;
} TarSink;

typedef struct {
    TarSink  sink;
    uint8_t  hdr[TAR_BLOCK];
    uint32_t have;            // bytes of hdr filled
    uint32_t left;            // data bytes of the current entry still to come
    uint32_t pad;             // padding bytes after them
    int      want;            // the sink wants this entry's data
    int      special;         // 'L' or 'x': the data is a name for the next entry
    char     longname[TAR_NAME_MAX];
    uint32_t lnlen;
    char     pending[TAR_NAME_MAX];   // a name from 'L' or 'x', for the next header
    int      zeros;           // all-zero blocks in a row (two end the archive)
    int      ended;
    int      error;           // TAR_E_*
} tarx_t;

enum { TAR_E_NONE = 0, TAR_E_CHECKSUM = 1, TAR_E_STOPPED = 2, TAR_E_SHORT = 3 };

void tarx_init(tarx_t *t, const TarSink *sink);
// Bytes of the archive. Returns 0 once it has failed (t->error says why).
int  tarx_feed(tarx_t *t, const uint8_t *buf, uint32_t len);
// The end of the input: 1 when the archive was whole.
int  tarx_finish(tarx_t *t);

#ifdef __cplusplus
}
#endif
