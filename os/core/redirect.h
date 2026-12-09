// The file end of `cmd > f` and `cmd >> f`.
//
// The command's output is captured in a buffer (core/out.h), and when that
// buffer fills it is handed here and goes on into the file, as many times as it
// takes. The file is opened the first time that happens, as a storage sink, so
// nothing written is part of it until the close commits it: a power cut half
// way leaves the file as it was, `cat f > f` reads the old f to the end, and a
// redirect whose output fits in the buffer is never opened here at all (the
// shell writes it in one go, as it always has).
//
// A redirect used to keep only what fitted in the buffer, a sixteenth of the
// largest free block and at most 16 KB, and drop the rest.
//
// Lives in core so the host can run it against the real storage and littlefs
// (os/host/powercut_test.cpp). The shell owns the messages; nothing here prints.
#ifndef RPC_REDIRECT_H
#define RPC_REDIRECT_H

#include <stdint.h>

struct Redirect;

// `path` is resolved already. `may_write` is asked, silently, before the file
// is first opened (the shell passes fs_may_change, so a `sudo` command's
// redirect is judged with that sudo, as it is running). Null if out of memory
// or the path does not fit.
Redirect *redirect_new(const char *path, bool append, bool (*may_write)(const char *path));

// An OutSpillFn (out_capture_begin_spill): takes `len` bytes for the file.
// Declines (false) where a write cannot be made from (storage_write_safe_here),
// and the output layer keeps them; also, from then on, when the file cannot be
// opened as a stream, so output that fits is still written whole at the end.
// Once the file is refused or a write fails it takes and drops everything, and
// redirect_end says so.
bool redirect_spill(void *ctx, const char *data, uint32_t len);

// Did anything reach redirect_spill? If not, the whole output is still in the
// buffer and the shell writes it as one file write, as before.
bool redirect_spilled(const Redirect *r);

enum RedirectResult {
    REDIRECT_OK = 0,
    REDIRECT_REFUSED,      // may_write said no; nothing was written
    REDIRECT_FAILED,       // a write, the open or the close failed (a full filesystem)
};

// Writes the rest (`tail`, what was left in the buffer) and closes the file.
// `*written` is how much of the output the file holds now: all of it on
// REDIRECT_OK; on a failure, what had been written before it (the close
// commits that much). Frees `r`.
RedirectResult redirect_end(Redirect *r, const char *tail, uint32_t n, uint32_t *written);

// Frees `r` without touching the file, for a redirect that spilled nothing.
void redirect_free(Redirect *r);

#endif
