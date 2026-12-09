// edit — a nano-style editor on the TUI layer.
//
// v1's editor was its own 700-line program with its own screen handling. This
// one is the text buffer and the keys; the framework does the rest.
//
// The text is an array of lines, each its own small allocation the size of what
// it holds, rather than anything clever. A rope or a gap buffer is the right
// answer at a megabyte; at this size, on a device whose whole heap can be under
// 100 KB, short lines in small blocks cost the least and never ask the heap for
// one big piece. See linestore.h for the two shapes before this one and what
// each cost. The limits are stated up front and enforced rather than discovered.

#include "command.h"
#include "out.h"
#include "tui.h"
#include "linestore.h"

#include <stdlib.h>

// Gives the screen back however the command returns -- and these return from
// several places.
namespace { struct ScreenFree { void *p; ~ScreenFree() { free(p); } }; }
#include "tuiterm.h"
#include "storage.h"
#include "path.h"
#include "fsguard.h"
#include "task.h"
#include "apps.h"
#include "kernel.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>

// The file is streamed into the store a block at a time rather than read whole
// into a 32 KB buffer first, one more large allocation the editor no longer
// makes.
#define ED_READ_BLOCK 2048

struct Editor {
    LineStore ls;                 // the text, paged (linestore.h)
    int      count;               // lines in use
    int      cy, cx;              // cursor, in buffer coordinates
    int      top, left;           // scroll
    bool     dirty;               // unsaved changes
    bool     truncated;           // the file did not fit
    char     path[128];
    char     status[80];
};

const char *fs_cwd(void);

// --- loading and saving -----------------------------------------------------

static void ed_note(Editor *e, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(e->status, sizeof(e->status), fmt, ap);
    va_end(ap);
}

static bool ed_load(Editor *e, const char *path) {
    e->count = 0;
    if (!ls_fit(&e->ls, 0, 1)) { ed_note(e, "not enough memory to open it"); return false; }

    bool is_dir = false; uint32_t size = 0;
    if (!storage_stat(path, &is_dir, &size)) {
        e->count = 1;
        ed_note(e, "new file");
        return true;
    }
    if (is_dir) { ed_note(e, "that is a directory"); return false; }

    AppSource src; void *h = nullptr;
    if (!storage_open_source(path, &src, &h)) { ed_note(e, "could not open %s", path); return false; }

    // Streamed a block at a time; the file never lands in RAM whole. Each line is
    // gathered in `cur` and then kept in a buffer of its own length.
    uint8_t *buf = (uint8_t *)malloc(ED_READ_BLOCK + ED_MAX_COL);
    if (!buf) { storage_close_source(h); ed_note(e, "not enough memory to open it"); return false; }
    char *cur = (char *)buf + ED_READ_BLOCK;

    int row = 0, col = 0;
    bool oom = false;
    uint32_t off = 0;
    // Keeps `cur` as line `row`. False when there is no memory for it, and then
    // the line does not exist (or, for row 0, is still the empty one made above).
    auto keep = [&]() -> bool {
        char *l = ls_fit(&e->ls, row, col + 1);
        if (!l) return false;
        memcpy(l, cur, (size_t)col);
        l[col] = 0;
        return true;
    };
    while (row < ED_MAX_LINES && !oom) {
        int got = src.read(src.ctx, off, buf, ED_READ_BLOCK);
        if (got <= 0) break;                 // end of file, or a read error: stop with what we have
        off += (uint32_t)got;
        for (int i = 0; i < got && row < ED_MAX_LINES; i++) {
            char c = (char)buf[i];
            if (c == '\r') continue;
            if (c == '\n') {
                if (!keep()) { oom = true; break; }
                row++; col = 0;
                continue;
            }
            // A line too long is CUT rather than wrapped: wrapping would change the
            // file's meaning on save, and silently rewriting someone's file is worse
            // than refusing part of a line.
            if (col + 1 < ED_MAX_COL) cur[col++] = c;
            else e->truncated = true;
        }
    }
    storage_close_source(h);
    // The final line, whether or not it ended in a newline, is kept before `buf`
    // goes: `cur` is inside it.
    bool whole = !oom && row < ED_MAX_LINES && keep();
    free(buf);

    if (!whole) {
        // Out of heap partway in, or more lines than the store holds. What loaded
        // is complete up to here and every counted row has its buffer; it is just
        // not the whole file, so it is marked exactly like one too tall: readable,
        // never savable. count = row leaves out the row that could not be kept.
        e->truncated = true;
    } else {
        row++;              // the final line, kept above whether or not it ended in a newline
    }
    e->count = row ? row : 1;

    if (e->truncated) ed_note(e, "opened, but too big to hold entirely - DO NOT SAVE");
    else              ed_note(e, "%d lines", e->count);
    return true;
}

static bool ed_save(Editor *e) {
    // Refuse to save a file that was not fully loaded. Writing it back would
    // silently delete whatever did not fit.
    if (e->truncated) { ed_note(e, "not saved: the file was too big to open fully"); return false; }

    // A sink is about 5 KB in one piece (its 4 KB sector buffer and littlefs's
    // cache). Short of that, give back idle packages and try again before
    // failing: on a Pico W with an SSH session open, Ctrl+S failed that way
    // in a quarter of the soak's edits, and said "could not write" as if the
    // filesystem had refused.
    void *h = storage_open_sink(e->path);
    for (int k = 0; !h && k < 8 && apps_make_room_step(); k++) h = storage_open_sink(e->path);
    if (!h) {
        if (heap_largest() < 6 * 1024)
            ed_note(e, "not saved: no memory to write (%u KB in one piece) - freeup, ^S again",
                    (unsigned)(heap_largest() / 1024));
        else
            ed_note(e, "could not write %s", e->path);
        return false;
    }
    bool ok = true;
    for (int i = 0; i < e->count && ok; i++) {
        const char *l = ls_get(&e->ls, i);        // i < count, so it exists
        uint32_t len = (uint32_t)strlen(l);
        if (len) ok = storage_sink_write(h, (const uint8_t *)l, len);
        if (ok)  ok = storage_sink_write(h, (const uint8_t *)"\n", 1);
    }
    if (!storage_close_sink(h)) ok = false;
    if (ok) { e->dirty = false; ed_note(e, "saved %d lines", e->count); }
    else    ed_note(e, "write failed - the filesystem may be full");
    return ok;
}

// --- editing ----------------------------------------------------------------

static void ed_insert(Editor *e, char c) {
    char *l = ls_get(&e->ls, e->cy);       // cy < count, so it exists
    int len = (int)strlen(l);
    if (len + 1 >= ED_MAX_COL) { ed_note(e, "line is full (%d)", ED_MAX_COL - 1); return; }
    l = ls_fit(&e->ls, e->cy, len + 2);    // may move the line, never another
    if (!l) { ed_note(e, "out of memory - not typed"); return; }
    memmove(l + e->cx + 1, l + e->cx, (size_t)(len - e->cx + 1));
    l[e->cx++] = c;
    e->dirty = true;
}

static void ed_backspace(Editor *e) {
    char *l = ls_get(&e->ls, e->cy);       // cy < count, so it exists
    if (e->cx > 0) {
        int len = (int)strlen(l);
        memmove(l + e->cx - 1, l + e->cx, (size_t)(len - e->cx + 1));
        e->cx--;
        e->dirty = true;
        return;
    }
    if (e->cy == 0) return;
    // Join with the line above, which is where the cursor lands.
    char *up = ls_get(&e->ls, e->cy - 1);
    int ulen = (int)strlen(up), llen = (int)strlen(l);
    if (ulen + llen >= ED_MAX_COL) { ed_note(e, "joined line would be too long"); return; }
    up = ls_fit(&e->ls, e->cy - 1, ulen + llen + 1);    // moves only the line above
    if (!up) { ed_note(e, "out of memory - lines not joined"); return; }
    memcpy(up + ulen, l, (size_t)llen + 1);
    ls_remove(&e->ls, e->cy, e->count);
    e->count--;
    e->cy--;
    e->cx = ulen;
    e->dirty = true;
}

static void ed_newline(Editor *e) {
    if (e->count + 1 >= ED_MAX_LINES) { ed_note(e, "file is full (%d lines)", ED_MAX_LINES); return; }
    // The new line is made, sized for the tail it takes, before anything moves:
    // if there is no memory for it the file is exactly as it was.
    char *l = ls_get(&e->ls, e->cy);
    char *n = ls_insert(&e->ls, e->cy + 1, e->count, (int)strlen(l + e->cx) + 1);
    if (!n) { ed_note(e, "out of memory - line not added"); return; }
    strcpy(n, l + e->cx);       // inserting moved pointers after cy, not line cy itself
    l[e->cx] = 0;
    e->count++;
    e->cy++;
    e->cx = 0;
    e->dirty = true;
}

static void ed_clamp(Editor *e, int rows, int cols) {
    if (e->cy < 0) e->cy = 0;
    if (e->cy >= e->count) e->cy = e->count - 1;
    int len = (int)strlen(ls_get(&e->ls, e->cy));     // cy now in [0,count), so it exists
    if (e->cx > len) e->cx = len;
    if (e->cx < 0) e->cx = 0;

    if (e->cy < e->top) e->top = e->cy;
    if (e->cy >= e->top + rows) e->top = e->cy - rows + 1;
    if (e->cx < e->left) e->left = e->cx;
    if (e->cx >= e->left + cols) e->left = e->cx - cols + 1;
    if (e->top < 0) e->top = 0;
    if (e->left < 0) e->left = 0;
}

// --- the command ------------------------------------------------------------

static int cmd_edit(int argc, char **argv) {
    if (argc < 2) { out_multi("Usage: edit <file>"); return 1; }

    Editor *e = (Editor *)calloc(1, sizeof(Editor));
    if (!e) { out_err("Not enough memory."); return 1; }
    // calloc zeroed the store, so it is ready to use; each line is asked for
    // (and can be refused) inside ed_load, where the memory is actually needed.

    path_resolve(fs_cwd(), argv[1], e->path, sizeof(e->path));
    if (!fs_allow_change(e->path)) { ls_free(&e->ls); free(e); return 1; }
    if (!ed_load(e, e->path)) {
        out_err("%s", e->status);
        ls_free(&e->ls); free(e);
        return 1;
    }

    tuiterm_begin();
    if (!tuiterm_active()) {
        out_err("Could not start the editor.");
        ls_free(&e->ls); free(e);
        return 1;
    }
    // The screen is on the heap and sized to this terminal (tui_alloc): 5.8 KB
    // for 80x24, where a screen with room for the largest grid is 12 KB. A window
    // made bigger later gets a bigger screen if there is one to be had, and
    // otherwise keeps this one, cut to the rows it holds (tui_resize).
    uint16_t tw = 80, th = 24;
    tuiterm_size(&tw, &th);
    TuiScreen *s = tui_alloc(tw, th);
    if (!s) {
        tuiterm_end();
        out_err("Not enough memory to open this screen (%u KB in one piece).",
                (unsigned)(heap_largest() / 1024));
        ls_free(&e->ls); free(e);
        return 1;
    }
    ScreenFree _sf{s};
    auto fit_screen = [&](uint16_t w, uint16_t h) {
        uint16_t cw = w, ch = h;
        tui_clamp(&cw, &ch);
        if ((uint32_t)cw * ch > tui_capacity(s)) {
            TuiScreen *bigger = tui_alloc(w, h);
            if (bigger) { free(s); s = bigger; _sf.p = bigger; }
        }
        tui_resize(s, w, h);
    };
    tui_resize(s, tw, th);

    // Not const: Ctrl+L can change the window under us.
    int rows = s->h - 2;                // one header line, one status line
    int cols = s->w;

    // Reset per session. A function-static would leave the second `edit` of a
    // boot already armed, so it would quit on the first Ctrl+X and discard.
    int quit_armed = 0;
    bool last_was_cr = false;      // for collapsing CR LF from a paste
    bool running = true, dirty_screen = true;
    while (running) {
        // Asked to stop (`kill`, a tab of `tabs` closed, an SSH login gone): the
        // editor leaves like Ctrl+X would, without the question. It used to wait
        // for keys that were never coming, and kept a closed tab alive.
        if (task_should_stop()) break;
        ed_clamp(e, rows, cols);

        if (dirty_screen) {
            dirty_screen = false;
            tui_clear(s);

            // Header: what is open and whether it has unsaved changes.
            char head[TUI_MAX_W + 1];
            snprintf(head, sizeof(head), " %s%s", e->path, e->dirty ? "  *modified*" : "");
            tui_fill(s, 0, 0, s->w, 1, ' ', TUI_REVERSE, TUI_DEFAULT);
            tui_text_clip(s, 0, 0, head, s->w - 18, TUI_REVERSE, TUI_DEFAULT);
            char pos[24];
            snprintf(pos, sizeof(pos), "%d:%d of %d", e->cy + 1, e->cx + 1, e->count);
            tui_text(s, s->w - 18, 0, pos, TUI_REVERSE, TUI_DEFAULT);

            for (int r = 0; r < rows; r++) {
                int i = e->top + r;
                if (i >= e->count) break;
                const char *l = ls_get(&e->ls, i);    // i < count, so it exists
                int len = (int)strlen(l);
                if (e->left < len) tui_text(s, 0, r + 1, l + e->left, TUI_NORMAL, TUI_DEFAULT);
            }

            tui_fill(s, 0, s->h - 1, s->w, 1, ' ', TUI_REVERSE, TUI_DEFAULT);
            tui_text_clip(s, 1, s->h - 1, e->status, s->w - 26, TUI_REVERSE, TUI_DEFAULT);
            tui_text(s, s->w - 25, s->h - 1, "^S saves   ^X exits", TUI_REVERSE, TUI_DEFAULT);

            tuiterm_present(s);
            // The cursor is placed after presenting, so it ends up where the
            // text is rather than wherever the last diffed cell left it.
            tuiterm_cursor(e->cx - e->left, e->cy - e->top + 1, true);
        }

        TuiEvent ev;
        bool busy = false;
        while (tuiterm_poll(&ev)) {
            busy = true;
            dirty_screen = true;

            // The window changed size (an SSH client): the same as Ctrl+L, unasked.
            if (ev.kind == TUI_EV_RESIZE) {
                fit_screen(ev.x, ev.y);
                rows = s->h - 2;
                cols = s->w;
                continue;
            }
            if (ev.kind == TUI_EV_MOUSE) {
                if (ev.mouse == TUI_MOUSE_WHEEL_UP)        e->top -= 3;
                else if (ev.mouse == TUI_MOUSE_WHEEL_DOWN) e->top += 3;
                else if (ev.mouse == TUI_MOUSE_DOWN && ev.y >= 1 && (int)ev.y <= rows) {
                    e->cy = e->top + (int)ev.y - 1;
                    e->cx = e->left + (int)ev.x;
                }
                if (e->top < 0) e->top = 0;
                if (e->top > e->count - 1) e->top = e->count - 1;
                continue;
            }
            if (ev.kind != TUI_EV_KEY) continue;

            switch (ev.key) {
                case TUI_KEY_UP:    e->cy--; break;
                case TUI_KEY_DOWN:  e->cy++; break;
                case TUI_KEY_LEFT:  if (e->cx) e->cx--; else if (e->cy) { e->cy--; e->cx = (int)strlen(ls_get(&e->ls, e->cy)); } break;
                case TUI_KEY_RIGHT: if (e->cx < (int)strlen(ls_get(&e->ls, e->cy))) e->cx++;
                                    else if (e->cy < e->count - 1) { e->cy++; e->cx = 0; } break;
                case TUI_KEY_HOME:  e->cx = 0; break;
                case TUI_KEY_END:   e->cx = (int)strlen(ls_get(&e->ls, e->cy)); break;
                case TUI_KEY_PGUP:  e->cy -= rows - 1; break;
                case TUI_KEY_PGDN:  e->cy += rows - 1; break;
                case TUI_KEY_DELETE: {
                    // Delete-forward is backspace from one place further on.
                    int len = (int)strlen(ls_get(&e->ls, e->cy));
                    if (e->cx < len) { e->cx++; ed_backspace(e); }
                    else if (e->cy < e->count - 1) { e->cy++; e->cx = 0; ed_backspace(e); }
                    break;
                }
                case 19:                     // Ctrl+S
                    ed_save(e);
                    break;
                case 24: case 3: {           // Ctrl+X, Ctrl+C
                    if (e->dirty) {
                        if (quit_armed) running = false;      // asked twice: discard
                        else ed_note(e, "unsaved changes - ^S to save, ^X again to discard");
                        quit_armed = 1;
                    } else running = false;
                    break;
                }
                case '\r':
                    ed_newline(e);
                    last_was_cr = true;
                    break;
                case '\n':
                    // A paste of Windows text sends CR LF for one line break.
                    // Without this every pasted line gains a blank one after it.
                    if (!last_was_cr) ed_newline(e);
                    break;
                case 8: case 0x7f:    ed_backspace(e); break;
                case '\t':
                    for (int i = 0; i < 4; i++) ed_insert(e, ' ');
                    break;
                case 12:            // Ctrl+L — re-measure and repaint
                    if (tuiterm_refresh()) {
                        tuiterm_size(&tw, &th);
                        fit_screen(tw, th);
                        rows = s->h - 2;
                        cols = s->w;
                    }
                    break;
                default:
                    if (ev.key >= 32 && ev.key < 127) ed_insert(e, (char)ev.key);
                    break;
            }
            // Anything other than the quit key disarms it, so a Ctrl+X now and
            // another minutes later cannot combine into a discard.
            if (ev.key != 24 && ev.key != 3) quit_armed = 0;
            if (ev.key != '\r') last_was_cr = false;
        }
        if (!busy) task_sleep_ms(5);
    }

    tuiterm_end();
    if (e->dirty) out_warn("Exited with unsaved changes.");
    else          out_ok("%s", e->status);
    ls_free(&e->ls);
    free(e);
    return 0;
}

void editor_register(void) {
    static const Command c_edit{"edit", "edit a text file", cmd_edit};
    static const Command c_nano{"nano", "edit a text file", cmd_edit};
    static const Command c_vi{"vi", "edit a text file", cmd_edit};
    // The name is a convenience, not a promise of that program's bindings.
    static const Command c_vim{"vim", "edit a text file", cmd_edit};
    cmd_register(&c_edit);
    cmd_register(&c_nano);
    cmd_register(&c_vi);
    cmd_register(&c_vim);
}
