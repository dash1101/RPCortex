// The editor's text: one small allocation per line, sized to what the line holds.
//
// The store has had three shapes, and each was replaced for the memory it cost.
// First one 80,000-byte rectangle (ED_MAX_LINES rows of ED_MAX_COL bytes), which a
// busy heap never had in one piece. Then the same fixed-width rows in 6,400-byte
// chunks of thirty-two, which fixed the one big block but still charged every line
// 200 bytes: a 2 KB file of short lines took 25-38 KB, and on a Pico W (97 KB of
// heap) the editor's own screen no longer fitted after it. `edit` refused to open
// a two-kilobyte note with 46 KB free in one piece (the soak, build 1078).
//
// Now a line costs its length rounded up to LS_GRAIN, plus the allocator's
// header. A line that grows past what it holds is copied into a bigger buffer,
// so a pointer from ls_get is good only until the next ls_fit of THAT line; a
// change to any other line never moves it. Inserting and removing lines moves
// pointers, not text.
//
// THE INVARIANT the editor holds, so that no read has to check for null: every
// index in [0, count) has its buffer. Every call here that can fail (ls_fit,
// ls_insert) fails before it changes anything, so a refusal leaves the text and
// the invariant exactly as they were.
#ifndef RPC_LINESTORE_H
#define RPC_LINESTORE_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The editor's user-visible limits. A line too long is cut, a file too tall is
// truncated; v1's editor enforced the same ceilings and people have files that
// assume them.
#define ED_MAX_LINES 400
#define ED_MAX_COL   200

// Buffers are whole grains, so a line typed into is copied once every sixteen
// characters rather than on every key.
#define LS_GRAIN 16

struct LineStore {
    char    *line[ED_MAX_LINES];   // null until the line exists
    uint8_t  grains[ED_MAX_LINES]; // what line[i] holds, in LS_GRAIN bytes
    uint32_t held;                 // bytes in line buffers, for the host test
    uint32_t max_alloc;            // largest single allocation made
};

#if defined(__cplusplus) && __cplusplus >= 201103L
static_assert((ED_MAX_COL + LS_GRAIN - 1) / LS_GRAIN <= 255, "a line's size must fit its uint8_t");
#endif

static inline void ls_init(LineStore *ls) { memset(ls, 0, sizeof(*ls)); }

static inline void ls_free(LineStore *ls) {
    for (int i = 0; i < ED_MAX_LINES; i++) free(ls->line[i]);
    memset(ls, 0, sizeof(*ls));
}

// Line i, or null for an index out of range or a line that does not exist.
static inline char *ls_get(LineStore *ls, int i) {
    return (i < 0 || i >= ED_MAX_LINES) ? 0 : ls->line[i];
}

// A new, empty buffer of at least `need` bytes (1..ED_MAX_COL), or null.
static inline char *ls__new(LineStore *ls, int need, uint8_t *grains) {
    if (need < 1) need = 1;
    if (need > ED_MAX_COL) need = ED_MAX_COL;
    int g = (need + LS_GRAIN - 1) / LS_GRAIN;
    uint32_t bytes = (uint32_t)g * LS_GRAIN;
    char *p = (char *)malloc(bytes);
    if (!p) return 0;
    p[0] = 0;
    if (bytes > ls->max_alloc) ls->max_alloc = bytes;
    *grains = (uint8_t)g;
    return p;
}

// Make line i hold at least `need` bytes, counting its terminator (at most
// ED_MAX_COL), creating it empty if it does not exist yet. Returns the line,
// which may have moved; null when out of range or out of memory, and then the
// line is as it was.
static inline char *ls_fit(LineStore *ls, int i, int need) {
    if (i < 0 || i >= ED_MAX_LINES || need > ED_MAX_COL) return 0;
    char *old = ls->line[i];
    if (old && need <= (int)ls->grains[i] * LS_GRAIN) return old;
    // Growing: one grain beyond what is asked, so typing at the end of a line
    // copies it once a grain, not once a key.
    uint8_t g;
    char *p = ls__new(ls, old ? need + LS_GRAIN : need, &g);
    if (!p) return 0;
    if (old) {
        memcpy(p, old, strlen(old) + 1);
        free(old);
        ls->held -= (uint32_t)ls->grains[i] * LS_GRAIN;
    }
    ls->line[i] = p;
    ls->grains[i] = g;
    ls->held += (uint32_t)g * LS_GRAIN;
    return p;
}

// A new line at index `at` of a store holding `count` lines, with room for
// `need` bytes; the lines from `at` on move down one. Returns the new line,
// empty; null (and nothing moved) when the store is full or out of memory.
static inline char *ls_insert(LineStore *ls, int at, int count, int need) {
    if (at < 0 || at > count || count >= ED_MAX_LINES) return 0;
    uint8_t g;
    char *p = ls__new(ls, need, &g);
    if (!p) return 0;
    memmove(&ls->line[at + 1], &ls->line[at], (size_t)(count - at) * sizeof(ls->line[0]));
    memmove(&ls->grains[at + 1], &ls->grains[at], (size_t)(count - at));
    ls->line[at] = p;
    ls->grains[at] = g;
    ls->held += (uint32_t)g * LS_GRAIN;
    return p;
}

// Remove line `at` of a store holding `count` lines; the lines after it move up.
static inline void ls_remove(LineStore *ls, int at, int count) {
    if (at < 0 || at >= count || count > ED_MAX_LINES) return;
    free(ls->line[at]);
    ls->held -= (uint32_t)ls->grains[at] * LS_GRAIN;
    memmove(&ls->line[at], &ls->line[at + 1], (size_t)(count - at - 1) * sizeof(ls->line[0]));
    memmove(&ls->grains[at], &ls->grains[at + 1], (size_t)(count - at - 1));
    ls->line[count - 1] = 0;
    ls->grains[count - 1] = 0;
}

#endif  // RPC_LINESTORE_H
