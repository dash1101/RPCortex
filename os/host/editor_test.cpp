// The editor's text store, and the editing that runs on it.
//
// The store has been one 80,000-byte block, then fixed 200-byte rows in
// 6,400-byte chunks, and is now one small allocation per line, sized to what it
// holds (linestore.h). The chunked store charged a 2 KB note of short lines
// 25-38 KB, and on a Pico W the editor's screen did not fit after it: `edit`
// would not open with 46 KB free in one piece.
//
// What has to hold: a short file costs about what it holds; every operation
// that can run out of memory refuses before it changes anything, so the
// invariant every read depends on (every index below `count` has its line)
// survives; and lines moved by an insert or a join keep their text. This drives
// the real ed_* functions through a faked filesystem to check it.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

// --- a malloc that can be told to fail --------------------------------------
//
// The store and the loader both allocate, and the failures worth testing are
// theirs. The real allocator is captured before the macro below shadows it, so
// the fake can still hand back memory on the allocations it is not failing.
static void *(*g_real_malloc)(size_t) = malloc;
static long g_alloc_seen;      // mallocs since the last reset
static long g_fail_at = -1;    // fail this-numbered malloc and every one after; -1 = never
static void *test_malloc(size_t n) {
    long i = g_alloc_seen++;
    if (g_fail_at >= 0 && i >= g_fail_at) return NULL;
    return g_real_malloc(n);
}
#define malloc test_malloc

// --- the editor's headers, then its dependencies faked ----------------------
//
// These headers are host-clean (no hardware), so the real types line up with
// what editor.cpp expects. Everything editor.cpp calls is defined below; only
// the filesystem seam does anything, because only ed_load and ed_save reach it.
#include "command.h"
#include "out.h"
#include "tui.h"
#include "tuiterm.h"
#include "storage.h"
#include "path.h"
#include "task.h"

// The file ed_load streams from. storage_open_source hands back a reader over
// this buffer; storage_stat reports it present. g_file == nullptr models a file
// that does not exist, which is how the editor opens a new one.
static const char *g_file;
static uint32_t    g_file_len;
static bool        g_open_source_fails;
static int fake_src_read(void *ctx, uint32_t off, void *dst, uint32_t len) {
    (void)ctx;
    if (!g_file || off >= g_file_len) return 0;
    uint32_t n = g_file_len - off;
    if (n > len) n = len;
    memcpy(dst, g_file + off, n);
    return (int)n;
}
bool storage_stat(const char *, bool *is_dir, uint32_t *size) {
    if (is_dir) *is_dir = false;
    if (size)   *size = g_file_len;
    return g_file != NULL;
}
bool storage_open_source(const char *, AppSource *src, void **h) {
    if (g_open_source_fails) return false;
    src->ctx = NULL; src->read = fake_src_read; src->size = g_file_len;
    *h = (void *)1;
    return true;
}
void storage_close_source(void *) {}

// What ed_save wrote, captured so a round-trip can be read back.
static char     g_sink[16384];
static uint32_t g_sink_len;
static int  g_sink_refusals;     // the next N opens fail, as with no 5 KB block
static int  g_room_steps;        // what apps_make_room_step can still give back
static uint32_t g_largest = 64 * 1024;
void *storage_open_sink(const char *) {
    if (g_sink_refusals > 0) { g_sink_refusals--; return NULL; }
    g_sink_len = 0; return (void *)2;
}
bool apps_make_room_step(void) { if (g_room_steps <= 0) return false; g_room_steps--; return true; }
uint32_t heap_largest(void) { return g_largest; }
bool  storage_sink_write(void *, const uint8_t *data, uint32_t len) {
    if (g_sink_len + len > sizeof(g_sink)) return false;
    memcpy(g_sink + g_sink_len, data, len);
    g_sink_len += len;
    return true;
}
bool  storage_close_sink(void *) { return true; }

// The rest of what editor.cpp names: the screen, the terminal, the command
// registry, the cwd, the poll-loop sleep. None of it is reached — cmd_edit runs
// the interactive loop and these tests never call it — but it all has to link.
void tui_clear(TuiScreen *) {}
TuiScreen *tui_alloc(uint16_t, uint16_t) { return NULL; }
void tui_clamp(uint16_t *, uint16_t *) {}
uint32_t tui_capacity(const TuiScreen *) { return 0; }
void tui_resize(TuiScreen *, uint16_t, uint16_t) {}
void tui_fill(TuiScreen *, int, int, int, int, char, uint8_t, uint8_t) {}
int  tui_text(TuiScreen *, int, int, const char *, uint8_t, uint8_t) { return 0; }
int  tui_text_clip(TuiScreen *, int, int, const char *, int, uint8_t, uint8_t) { return 0; }
void tuiterm_begin(void) {}
void tuiterm_end(void) {}
void tuiterm_present(const TuiScreen *) {}
void tuiterm_cursor(int, int, bool) {}
// The editor asks the session whether it may open a path; the test is always allowed to.
bool fs_allow_change(const char *) { return true; }
bool tuiterm_poll(TuiEvent *) { return false; }
void tuiterm_size(uint16_t *w, uint16_t *h) { if (w) *w = 80; if (h) *h = 24; }
bool tuiterm_refresh(void) { return false; }
bool tuiterm_active(void) { return false; }
void out_ok  (const char *, ...) {}
void out_warn(const char *, ...) {}
void out_err (const char *, ...) {}
void out_multi(const char *, ...) {}
bool path_resolve(const char *, const char *in, char *out, size_t cap) {
    snprintf(out, cap, "%s", in);
    return true;
}
bool cmd_register(const Command *) { return true; }
void task_sleep_ms(uint32_t) {}
bool task_should_stop(void) { return false; }
extern "C" const char *fs_cwd(void) { return "/"; }

// The editor itself. Its static ed_* functions become visible to the tests, and
// its own #includes of the headers above are no-ops the second time round.
#include "../shell/editor.cpp"

// --- the harness ------------------------------------------------------------

static int checks = 0, fails = 0;
static void ck(bool c, const char *m) {
    checks++;
    if (!c) { fails++; printf("  FAIL: %s\n", m); }
}

static void reset_alloc(void) { g_alloc_seen = 0; g_fail_at = -1; }

// A fresh editor with an empty store. memset zeroes the embedded LineStore,
// which is exactly what an empty store is.
static void fresh(Editor *e) { memset(e, 0, sizeof(*e)); }

static void load_str(Editor *e, const char *s) {
    fresh(e);
    g_file = s;
    g_file_len = s ? (uint32_t)strlen(s) : 0;
    g_open_source_fails = false;
    ed_load(e, "/f");
}

int main(void) {
    // =====================================================================
    //  The store on its own: limits, sizes, and refusing cleanly.
    // =====================================================================
    {
        LineStore ls; ls_init(&ls);
        ck(ls_fit(&ls, -1, 1) == NULL,            "a negative index is refused, not wrapped");
        ck(ls_fit(&ls, ED_MAX_LINES, 1) == NULL,  "one past the last line is refused");
        ck(ls_fit(&ls, 0, ED_MAX_COL + 1) == NULL, "a line longer than ED_MAX_COL is refused");
        ck(ls_get(&ls, 3) == NULL,                "a line never made does not exist");

        char *l0 = ls_fit(&ls, 0, 1);
        ck(l0 && l0[0] == 0 && ls.held == LS_GRAIN, "a new line is empty and one grain");

        // Full width: ED_MAX_COL-1 characters and the terminator.
        char *w = ls_fit(&ls, 1, ED_MAX_COL);
        memset(w, 'a', ED_MAX_COL - 1); w[ED_MAX_COL - 1] = 0;
        ck((int)strlen(ls_get(&ls, 1)) == ED_MAX_COL - 1, "a line holds ED_MAX_COL-1 characters");

        // Growing copies the text and frees the old buffer; a fit that already
        // has the room changes nothing.
        strcpy(l0, "short");
        char *g = ls_fit(&ls, 0, 40);
        ck(g && strcmp(g, "short") == 0, "a line that grows keeps its text");
        ck(ls_fit(&ls, 0, 10) == g, "a fit within what it holds does not move it");
        ck(ls.max_alloc <= ED_MAX_COL + LS_GRAIN, "no allocation is larger than one full line");

        // Out of memory: null, and the line is exactly as it was.
        reset_alloc(); g_fail_at = 0;
        ck(ls_fit(&ls, 0, ED_MAX_COL) == NULL, "a line that cannot grow returns null");
        ck(ls_insert(&ls, 0, 2, 5) == NULL,    "an insert that cannot allocate returns null");
        reset_alloc();
        ck(strcmp(ls_get(&ls, 0), "short") == 0 && ls_get(&ls, 2) == NULL,
           "and neither failure changed or moved anything");

        // Insert and remove move pointers: the text goes with its line.
        char *mid = ls_insert(&ls, 1, 2, 4);
        strcpy(mid, "mid");
        ck(strcmp(ls_get(&ls, 0), "short") == 0 && strcmp(ls_get(&ls, 1), "mid") == 0 &&
           (int)strlen(ls_get(&ls, 2)) == ED_MAX_COL - 1, "an insert moves the lines after it down");
        ls_remove(&ls, 0, 3);
        ck(strcmp(ls_get(&ls, 0), "mid") == 0 && ls_get(&ls, 2) == NULL,
           "a remove moves the lines after it up and clears the last");
        ls_free(&ls);
        ck(ls.held == 0 && ls_get(&ls, 0) == NULL, "freeing leaves an empty store");
    }

    // The bug: a note of short lines. 190 lines of 20 characters held 6 chunks
    // (38 KB) in fixed rows; one buffer per line holds it in under 8 KB.
    {
        static char note[190 * 21 + 1];
        int p = 0;
        for (int i = 0; i < 190; i++) { p += snprintf(note + p, 22, "soak line %010d\n", i); }
        Editor e0;
        memset(&e0, 0, sizeof(e0));
        g_file = note; g_file_len = (uint32_t)p; g_open_source_fails = false;
        ed_load(&e0, "/f");
        ck(e0.count == 191 && !e0.truncated, "the note loads whole");
        ck(e0.ls.held < 8 * 1024, "and its lines hold under 8 KB, not 38");
        ls_free(&e0.ls);
    }

    // =====================================================================
    //  ed_load — the streaming read, through the real function.
    // =====================================================================
    Editor e;

    load_str(&e, NULL);
    ck(e.count == 1 && !e.truncated, "a missing file opens as one empty line");
    ls_free(&e.ls);

    load_str(&e, "alpha\nbeta\ngamma\n");
    ck(e.count == 4, "three lines and a trailing newline load as four (the last empty)");
    ck(strcmp(ls_get(&e.ls, 0), "alpha") == 0, "first line loaded");
    ck(strcmp(ls_get(&e.ls, 2), "gamma") == 0, "third line loaded");
    ck(!e.truncated, "a file that fits is not marked truncated");
    ls_free(&e.ls);

    load_str(&e, "no-newline-at-end");
    ck(e.count == 1 && strcmp(ls_get(&e.ls, 0), "no-newline-at-end") == 0,
       "a final line with no newline still loads");
    ls_free(&e.ls);

    // Windows line endings: CR is dropped, so a pasted-in CRLF file is not full
    // of stray carriage returns.
    load_str(&e, "a\r\nb\r\n");
    ck(e.count == 3 && strcmp(ls_get(&e.ls, 0), "a") == 0 && strcmp(ls_get(&e.ls, 1), "b") == 0,
       "CRLF line endings lose the CR");
    ls_free(&e.ls);

    // A line longer than a line can be is cut, not wrapped, and the file is
    // marked so it will not be saved back short.
    {
        static char big[ED_MAX_COL + 64];
        memset(big, 'x', sizeof(big) - 1);
        big[sizeof(big) - 1] = 0;
        load_str(&e, big);
        ck(e.truncated, "a line too long marks the file truncated");
        ck((int)strlen(ls_get(&e.ls, 0)) == ED_MAX_COL - 1, "the over-long line is cut to fit");
        ls_free(&e.ls);
    }

    // More lines than the store holds: truncated, capped at ED_MAX_LINES, and —
    // the invariant — every counted line has a real buffer.
    {
        static char many[(ED_MAX_LINES + 40) * 2 + 8];
        int p = 0;
        for (int i = 0; i < ED_MAX_LINES + 40; i++) { many[p++] = 'x'; many[p++] = '\n'; }
        many[p] = 0;
        load_str(&e, many);
        ck(e.truncated, "more lines than fit marks the file truncated");
        ck(e.count == ED_MAX_LINES, "the line count is capped");
        bool all = true;
        for (int i = 0; i < e.count; i++) if (!ls_get(&e.ls, i)) all = false;
        ck(all, "every counted line exists (the invariant holds after a full load)");
        ls_free(&e.ls);
    }

    // Out of heap partway through the load: what loaded is kept and complete,
    // the file is marked truncated, and no counted index is missing its buffer.
    {
        static char lines[64 * 4];
        int p = 0;
        for (int i = 0; i < 40; i++) { lines[p++] = 'x'; lines[p++] = '\n'; }
        lines[p] = 0;
        fresh(&e);
        g_file = lines; g_file_len = (uint32_t)p; g_open_source_fails = false;
        reset_alloc();
        // Line 0 (#0) and the read buffer (#1) are made first; line 0's text fits
        // the grain it has. Lines 1..9 are #2..#10, and line 10 (#11) fails.
        g_fail_at = 11;
        ed_load(&e, "/f");
        reset_alloc();
        ck(e.truncated, "an allocation failure mid-load marks the file truncated");
        ck(e.count == 10, "the count stops at the last line that fit");
        bool all = true;
        for (int i = 0; i < e.count; i++) if (!ls_get(&e.ls, i)) all = false;
        ck(all && ls_get(&e.ls, 10) == NULL, "every counted line exists and the failed one does not");
        ls_free(&e.ls);
    }

    // =====================================================================
    //  ed_newline — splitting, the chunk seam, and the growth-edge refusal.
    // =====================================================================

    // A plain split: the tail of the line moves down, the head stays.
    load_str(&e, "hello world\n");
    e.cx = 5; e.cy = 0;
    ed_newline(&e);
    ck(e.count == 3, "splitting a line adds one (plus the trailing empty)");
    ck(strcmp(ls_get(&e.ls, 0), "hello") == 0, "the head stays on the first line");
    ck(strcmp(ls_get(&e.ls, 1), " world") == 0, "the tail moves to the next");
    ls_free(&e.ls);

    // A split in the middle of a file: the lines after it move down with their text.
    {
        load_str(&e, "a\nb\nc\nd");
        e.cy = 1; e.cx = 1;
        ed_newline(&e);
        ck(e.count == 5 && strcmp(ls_get(&e.ls, 1), "b") == 0 && strcmp(ls_get(&e.ls, 2), "") == 0 &&
           strcmp(ls_get(&e.ls, 3), "c") == 0 && strcmp(ls_get(&e.ls, 4), "d") == 0,
           "a split moves the lines after it down, intact");
        ls_free(&e.ls);
    }

    // The refusal: no memory for the new line, and the file is exactly as it was.
    {
        load_str(&e, "hello world\nnext");
        e.cy = 0; e.cx = 5;
        reset_alloc();
        g_fail_at = 0;
        ed_newline(&e);
        reset_alloc();
        ck(e.count == 2 && strcmp(ls_get(&e.ls, 0), "hello world") == 0 &&
           strcmp(ls_get(&e.ls, 1), "next") == 0, "a newline with no memory changes nothing");
        ck(strstr(e.status, "out of memory") != NULL, "and says so");
        ls_free(&e.ls);
    }

    // The other refusal that already existed: a full file.
    {
        static char many[(ED_MAX_LINES + 40) * 2 + 8];
        int p = 0;
        for (int i = 0; i < ED_MAX_LINES + 40; i++) { many[p++] = 'x'; many[p++] = '\n'; }
        many[p] = 0;
        load_str(&e, many);        // count capped at ED_MAX_LINES, truncated
        e.truncated = false;       // clear so the refusal we see is the line cap, not the save guard
        int before = e.count;
        e.cy = 0; e.cx = 0;
        ed_newline(&e);
        ck(e.count == before, "a full file refuses another line");
        ls_free(&e.ls);
    }

    // =====================================================================
    //  ed_backspace — joining, including across the chunk seam.
    // =====================================================================

    load_str(&e, "ab\ncd\n");
    e.cy = 1; e.cx = 0;
    ed_backspace(&e);
    ck(e.count == 2 && strcmp(ls_get(&e.ls, 0), "abcd") == 0, "backspace at column 0 joins with the line above");
    ls_free(&e.ls);

    // A join that must grow the line above, with no memory to: nothing changes.
    {
        load_str(&e, "abcdefghijkl\nmnopqrstuvwx\nz");
        e.cy = 1; e.cx = 0;
        reset_alloc();
        g_fail_at = 0;
        ed_backspace(&e);
        reset_alloc();
        ck(e.count == 3 && strcmp(ls_get(&e.ls, 0), "abcdefghijkl") == 0 &&
           strcmp(ls_get(&e.ls, 1), "mnopqrstuvwx") == 0, "a join with no memory changes nothing");
        ed_backspace(&e);
        ck(e.count == 2 && strcmp(ls_get(&e.ls, 0), "abcdefghijklmnopqrstuvwx") == 0 &&
           strcmp(ls_get(&e.ls, 1), "z") == 0, "with memory it joins, and the line after moves up");
        ls_free(&e.ls);
    }

    // Typing past what a line holds grows it; with no memory the key is refused.
    {
        load_str(&e, "abc");
        e.cy = 0; e.cx = 3;
        for (int i = 0; i < 40; i++) ed_insert(&e, 'x');
        ck((int)strlen(ls_get(&e.ls, 0)) == 43, "typing grows a line past its first grain");
        e.cx = 0;
        reset_alloc();
        g_fail_at = 0;
        int before = (int)strlen(ls_get(&e.ls, 0));
        for (int i = 0; i < 40; i++) ed_insert(&e, 'y');
        reset_alloc();
        ck((int)strlen(ls_get(&e.ls, 0)) < before + 40 && strstr(e.status, "out of memory") != NULL,
           "with no memory to grow, the keys past its room are refused");
        ls_free(&e.ls);
    }

    // =====================================================================
    //  ed_insert / ed_save — the width limit and a round-trip.
    // =====================================================================

    // A line already at full width refuses another character rather than
    // overrunning its buffer.
    {
        load_str(&e, NULL);
        char *l = ls_fit(&e.ls, 0, ED_MAX_COL);
        memset(l, 'z', ED_MAX_COL - 1);
        l[ED_MAX_COL - 1] = 0;
        e.cy = 0; e.cx = ED_MAX_COL - 1;
        ed_insert(&e, 'q');
        ck((int)strlen(ls_get(&e.ls, 0)) == ED_MAX_COL - 1, "a full line refuses another character");
        ls_free(&e.ls);
    }

    // Save writes each line and a newline; a load of what was saved is the same
    // text. This walks the store the same way editing does.
    load_str(&e, "one\ntwo\nthree\n");
    ck(ed_save(&e), "a file that fits saves");
    ck(g_sink_len == (uint32_t)strlen("one\ntwo\nthree\n\n") &&
       memcmp(g_sink, "one\ntwo\nthree\n\n", g_sink_len) == 0,
       "the saved bytes are the lines, each newline-terminated");
    ls_free(&e.ls);

    // Save refuses a file that did not load whole — writing it back would delete
    // whatever did not fit.
    load_str(&e, "x\ny\n");
    e.truncated = true;
    ck(!ed_save(&e), "a truncated file will not save over the original");
    ls_free(&e.ls);

    // Short of memory for the sink: room is made and the save goes through.
    // It used to fail at once with "could not write", as if the filesystem had
    // refused (a Pico W with an SSH session open, in the soak).
    load_str(&e, "a\nb\n");
    g_sink_refusals = 2; g_room_steps = 3;
    ck(ed_save(&e), "a save short of memory makes room and goes through");
    ck(!e.dirty && g_room_steps == 1, "after giving back what it needed, and no more");
    // Nothing left to give back: it says memory, not the filesystem.
    e.dirty = true;
    g_sink_refusals = 100; g_room_steps = 0; g_largest = 3 * 1024;
    ck(!ed_save(&e) && e.dirty, "with nothing to give back it fails, still unsaved");
    ck(strstr(e.status, "no memory to write") != NULL, "and the note says memory");
    g_sink_refusals = 0; g_largest = 64 * 1024;
    ls_free(&e.ls);

    printf("  editor: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
