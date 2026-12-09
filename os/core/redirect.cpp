#include "redirect.h"
#include "storage.h"

#include <stdlib.h>
#include <string.h>

// R_UNOPENED: the file could not be opened as a stream (no memory for the
// sink's 4 KB, a card path, a full filesystem). Nothing is taken from then on,
// so the output stays in the buffer and, if it fits, is written in one go at
// the end as it always was: on a Pico W short of memory a redirect that fits
// works as well as before. If it does not fit, the line fails.
enum { R_NONE = 0, R_OPEN, R_REFUSED, R_FAILED, R_UNOPENED };

// On the heap for the length of one command line: commands run from many tasks
// at once, so nothing here may be static.
struct Redirect {
    char      path[128];
    bool      append;
    uint8_t   state;
    bool      (*may_write)(const char *path);
    void     *sink;
    uint32_t  written;     // handed to the sink without an error
};

Redirect *redirect_new(const char *path, bool append, bool (*may_write)(const char *path)) {
    if (!path || !path[0] || strlen(path) >= sizeof(((Redirect *)0)->path)) return nullptr;
    Redirect *r = (Redirect *)malloc(sizeof(Redirect));
    if (!r) return nullptr;
    memcpy(r->path, path, strlen(path) + 1);
    r->append = append;
    r->state = R_NONE;
    r->may_write = may_write;
    r->sink = nullptr;
    r->written = 0;
    return r;
}

bool redirect_spilled(const Redirect *r) { return r && r->state != R_NONE && r->state != R_UNOPENED; }

bool redirect_spill(void *ctx, const char *data, uint32_t len) {
    Redirect *r = (Redirect *)ctx;
    // Already failed: take the bytes so the command runs on as it would have,
    // and let redirect_end fail the line.
    if (r->state == R_REFUSED || r->state == R_FAILED) return true;
    if (r->state == R_UNOPENED) return false;
    if (!storage_write_safe_here()) return false;
    if (r->state == R_NONE) {
        if (r->may_write && !r->may_write(r->path)) { r->state = R_REFUSED; return true; }
        r->sink = r->append ? storage_open_sink_append(r->path) : storage_open_sink(r->path);
        if (!r->sink) { r->state = R_UNOPENED; return false; }
        r->state = R_OPEN;
    }
    if (!storage_sink_write(r->sink, (const uint8_t *)data, len)) { r->state = R_FAILED; return true; }
    r->written += len;
    return true;
}

RedirectResult redirect_end(Redirect *r, const char *tail, uint32_t n, uint32_t *written) {
    if (written) *written = 0;
    if (!r) return REDIRECT_FAILED;
    // The tail goes through the same door, so a redirect that never spilled
    // (a caller that ends here anyway) still opens, checks and writes the file.
    if (r->state == R_NONE || r->state == R_OPEN) {
        // Nothing at all still makes the file, as `> f` does.
        if (!redirect_spill(r, n ? tail : "", n)) r->state = R_FAILED;    // not from here: say so
    }
    if (r->state == R_UNOPENED) r->state = R_FAILED;
    uint8_t state = r->state;
    // A failed write still closes: the handle has to be given back, and the
    // close commits what was written before the failure.
    if (r->sink && !storage_close_sink(r->sink) && state == R_OPEN) state = R_FAILED;
    if (written) *written = r->written;
    free(r);
    if (state == R_REFUSED) return REDIRECT_REFUSED;
    if (state == R_FAILED) return REDIRECT_FAILED;
    return REDIRECT_OK;
}

void redirect_free(Redirect *r) {
    if (r && r->sink) storage_close_sink(r->sink);
    free(r);
}
