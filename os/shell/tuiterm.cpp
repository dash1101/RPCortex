// Getting a rendered grid onto a real terminal, and reading one back.
//
// This is the only part of the TUI that touches a serial line. Everything it
// sends is decided by comparing the grid an app just drew against the one
// showing now, so a keystroke that changes one row sends one row.
//
// That is not an optimisation, it is the difference between usable and not. A
// full 80x24 repaint is about 2 KB of escape sequences; at 115200 baud that is
// ~170 ms, which reads as a flicker on every keypress. v1's settings panel
// cleared and redrew the whole screen each time and it showed.

#include "tui.h"
#include "tuikey.h"
#include "tuiterm.h"
#include "out.h"
#include "task.h"
#include "interrupt.h"
#include "kernel.h"
#include "lock.h"
#include "apps.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "pico/stdlib.h"

// ONE PER TERMINAL. The state a full-screen app needs - the frame last sent, the
// key parser, the output batch - belongs to the terminal it is drawing on, and
// there can be several: the console, two remote logins, and each tab of `tabs`
// (shell/tabs.cpp). It used to be one set for the whole device, which turned a
// second app away with "already open on another terminal": htop in one tab and
// the editor in another could not both run.
//
// Two apps on the SAME terminal are still refused: they would draw over each
// other and split each other's keys. A terminal is the task's TaskTerm (null for
// the console), which is what every key read and every write already goes by.
//
// ALLOCATED, not static, and only while an app runs. The frame last sent is
// sized to the terminal (5.8 KB at 80x24) and the batch is 1 KB, which nobody
// should pay for while no app is open.
//
// AND THE FRAME IS MOVABLE (kernel.h, heap_mh_*). It lives as long as the app,
// often for an hour, and the heap trace found it among the blocks splitting the
// free space. So it is a handle, locked only inside the calls below that read
// or write it, and the heap may move it in between. Never keep the pointer past
// the unlock.
//
// AND DISCARDABLE (kernel.h HEAP_MH_DISCARDABLE). It is only a copy of what the
// terminal shows, kept to send the differences: when memory runs short and the
// app has not drawn for a few seconds (an editor nobody is typing in), the
// make-room ladder throws it away (core/pager.h), and the next frame finds it
// gone, takes a new one and sends everything, as the first frame does.
#define TXBUF 1024
#define TT_MAX 6

struct TuiTerm {
    int             owner;       // the task drawing
    const TaskTerm *term;        // where (null: the console)
    int             shown;       // the grid showing on the terminal now: a handle
    TuiScreen      *app;         // a package's drawing grid (api.cpp), or null
    uint16_t        w, h;
    TuiKeyParser    keys;
    uint32_t        tx_len;
    char            tx[TXBUF];
};

static TuiTerm *g_tt[TT_MAX];

// This task's instance, or null. Only the owner ever reads or changes its own,
// and the table slots are claimed under the hardware lock, so a lookup needs none.
static TuiTerm *mine_tt(void) {
    int me = task_self();
    for (TuiTerm *t : g_tt)
        if (t && t->owner == me) return t;
    return nullptr;
}

static TuiScreen *shown_lock(TuiTerm *t) { return t->shown ? (TuiScreen *)heap_mh_lock(t->shown) : nullptr; }
static void shown_unlock(TuiTerm *t) { if (t->shown) heap_mh_unlock(t->shown); }

// Before an app is refused for memory, room is made (apps.h): pooled stacks,
// idle packages, and last the history `tabs` keeps. Compaction moves count as
// steps too, hence the generous bound; the loop ends when nothing is left.
#define TT_ROOM_STEPS 64

// A frame sized for w x h, empty, so the first present sends everything.
// DEVICE-UNCONFIRMED: the frame being moved while an app runs.
static int shown_alloc(uint16_t w, uint16_t h) {
    int id = heap_mh_alloc_flags(tui_bytes(w, h), HEAP_MH_DISCARDABLE);
    for (int k = 0; !id && k < TT_ROOM_STEPS && apps_make_room_step(); k++)
        id = heap_mh_alloc_flags(tui_bytes(w, h), HEAP_MH_DISCARDABLE);
    if (!id) return 0;
    TuiScreen *s = tui_init(heap_mh_lock(id), w, h);
    s->w = 0; s->h = 0;
    heap_mh_unlock(id);
    return id;
}

// Force the next present to send everything.
static void shown_forget(TuiTerm *t) {
    if (TuiScreen *s = shown_lock(t)) { s->w = 0; s->h = 0; shown_unlock(t); }
}

// An owner that has finished without calling tuiterm_end (a package that
// faulted, a task that was killed) leaves its instance behind; the next app on
// that terminal takes the slot back rather than being refused for ever.
static bool owner_gone(const TuiTerm *t) {
    const TaskInfo *i = task_find(t->owner);
    return !i || i->state == TASK_DONE;
}

// --- batched output ---------------------------------------------------------
//
// Everything a frame sends is gathered here and written once.
//
// This is not a micro-optimisation. out_write is an fwrite, and the diff below
// naturally produces ONE CHARACTER AT A TIME — a full first frame is around two
// thousand separate one-byte writes plus escape sequences, and the per-call
// cost dwarfs the bytes. It made the first paint take long enough that keys
// pressed during it were not read until it finished, which felt like an
// unresponsive terminal rather than a slow one.
//
// A frame that changes a few cells now costs a single write of a few dozen
// bytes, which is what makes the thing feel immediate.
static void tx_flush(TuiTerm *t) {
    if (!t->tx_len) return;
    out_write(t->tx, t->tx_len);
    t->tx_len = 0;
    // A flush, and it is not optional where the C library buffers (the ESP32;
    // a Pico writes straight to the stdio driver now, see out.cpp).
    //
    // stdout is LINE buffered, and a frame of escape sequences contains no
    // newline at all — so without this a small update simply sat in the C
    // library's buffer until something later happened to fill it. Scrolling
    // produced enough output to keep forcing flushes and looked smooth, while a
    // single keypress produced a couple of hundred bytes that never left, which
    // read as the keypress being ignored.
    //
    // That is the whole "sometimes it does not respond" symptom.
    out_flush_stdout();
}

static void tx(TuiTerm *t, const char *data, uint32_t len) {
    if (len >= TXBUF) { tx_flush(t); out_write(data, len); return; }
    if (t->tx_len + len > TXBUF) tx_flush(t);
    memcpy(t->tx + t->tx_len, data, len);
    t->tx_len += len;
}

static void tx_ch(TuiTerm *t, char c) {
    if (t->tx_len + 1 > TXBUF) tx_flush(t);
    t->tx[t->tx_len++] = c;
}

// --- escape sequences -------------------------------------------------------

// Unbatched: used at begin and end, where the terminal must see the change
// before anything else happens.
static void esc(TuiTerm *t, const char *s) { tx(t, s, (uint32_t)strlen(s)); tx_flush(t); }

static void move_to(TuiTerm *t, int x, int y) {
    char b[24];
    int n = snprintf(b, sizeof(b), "\033[%d;%dH", y + 1, x + 1);   // 1-based
    tx(t, b, (uint32_t)n);
}

// Emit the SGR for an attribute set, but only when it differs from what the
// terminal is already in — a colour code before every character would triple
// the bytes sent and undo the point of diffing.
//
// The colour is 30 + its index: TUI_RED is 1 and red is 31. This said
// 30 + (fg - 1) for a long time, so every colour came out one step off (red as
// black, green as red, cyan as magenta) and htop's green header was red.
static void apply_attr(TuiTerm *t, uint8_t attr, uint8_t fg, uint8_t *cur_attr, uint8_t *cur_fg) {
    if (attr == *cur_attr && fg == *cur_fg) return;
    char b[48];
    int n = snprintf(b, sizeof(b), "\033[0");
    if (attr & TUI_BOLD)    n += snprintf(b + n, sizeof(b) - n, ";1");
    if (attr & TUI_DIM)     n += snprintf(b + n, sizeof(b) - n, ";2");
    if (attr & TUI_UNDER)   n += snprintf(b + n, sizeof(b) - n, ";4");
    if (attr & TUI_REVERSE) n += snprintf(b + n, sizeof(b) - n, ";7");
    if (fg != TUI_DEFAULT && fg <= TUI_WHITE) n += snprintf(b + n, sizeof(b) - n, ";%d", 30 + fg);
    n += snprintf(b + n, sizeof(b) - n, "m");
    tx(t, b, (uint32_t)n);
    *cur_attr = attr;
    *cur_fg = fg;
}

// Ask the terminal how big it is.
//
// There is no other way to know: a serial line carries no window size, and
// assuming 80x24 wastes most of a maximised window and overdraws a small one.
// The trick is universal — park the cursor far beyond any real screen, ask
// where it ended up, and the answer is the bottom-right corner.
//
// Falls back to 80x24 on any terminal that does not answer, which costs one
// short wait at startup and never breaks anything.
static void query_size(TuiTerm *tt, uint16_t *w, uint16_t *h) {
    *w = 80; *h = 24;

    // A remote terminal says how big it is (the pty request and every window
    // change carry it), so it is asked rather than probed: the probe's reply
    // would arrive on the console, which is not where this app is drawing. A
    // tab of `tabs` answers the same way, with the window less its bar.
    if (const TaskTerm *t = task_shell()->term) {
        uint16_t cw = 0, ch = 0;
        if (t->size && t->size(t->ctx, &cw, &ch) && ch >= 5 && cw >= 20) {
            *w = cw > TUI_MAX_W ? TUI_MAX_W : cw;
            *h = ch > TUI_MAX_H ? TUI_MAX_H : ch;
        }
        return;
    }

    esc(tt, "\033[s\033[999;999H\033[6n");     // save, go far, report position

    // "\033[<rows>;<cols>R". Bounded by a deadline rather than a byte count,
    // since a terminal that does not implement this sends nothing at all.
    char buf[24];
    uint32_t n = 0;
    absolute_time_t deadline = make_timeout_time_ms(150);
    while (absolute_time_diff_us(get_absolute_time(), deadline) > 0) {
        int c = getchar_timeout_us(1000);
        if (c == PICO_ERROR_TIMEOUT) continue;
        if (n + 1 < sizeof(buf)) buf[n++] = (char)c;
        if (c == 'R') break;
    }
    esc(tt, "\033[u");                           // put the cursor back
    buf[n] = 0;

    const char *p = strchr(buf, '[');
    if (!p) return;
    int rows = atoi(p + 1);
    const char *semi = strchr(p, ';');
    int cols = semi ? atoi(semi + 1) : 0;

    // Believe it only if it is plausible. A garbled reply that parsed as 3x2
    // would be worse than the default.
    if (rows >= 5 && cols >= 20 && rows <= TUI_MAX_H && cols <= TUI_MAX_W) {
        *w = (uint16_t)cols;
        *h = (uint16_t)rows;
    }
}

// Ask again, for a window that changed size.
//
// A serial line carries no resize notification — there is no equivalent of
// SIGWINCH, so the only way to notice is to ask. Doing that on a timer would
// race with whatever the user is typing, since the reply arrives on the same
// input stream. So it happens on request: Ctrl+L, the same key every terminal
// program uses for "redraw, I do not trust what is on screen".
bool tuiterm_refresh(void) {
    TuiTerm *t = mine_tt();
    if (!t) return false;
    uint16_t w = t->w, h = t->h;
    query_size(t, &w, &h);
    bool changed = (w != t->w || h != t->h);
    t->w = w; t->h = h;
    // Force the next present to send everything: after a resize the terminal's
    // contents bear no relation to what was drawn.
    shown_forget(t);
    esc(t, "\033[2J");
    return changed;
}

void tuiterm_size(uint16_t *w, uint16_t *h) {
    TuiTerm *t = mine_tt();
    if (w) *w = t ? t->w : 80;
    if (h) *h = t ? t->h : 24;
}

TuiScreen **tuiterm_app_screen(void) {
    TuiTerm *t = mine_tt();
    return t ? &t->app : nullptr;
}

static void release(TuiTerm *t) {
    lock_hw_enter();
    for (TuiTerm *&slot : g_tt)
        if (slot == t) slot = nullptr;
    lock_hw_exit();
    if (t->shown) heap_mh_free(t->shown);
    free(t->app);
    free(t);
}

void tuiterm_begin(void) {
    if (mine_tt()) return;                       // already open, on this task
    const TaskTerm *term = task_shell()->term;
    // One app per terminal. Another task's app on this same terminal would draw
    // over this one and take half its keys; an instance whose task has gone is
    // not a reason to refuse, and is taken back.
    for (TuiTerm *t : g_tt) {
        if (!t || t->term != term) continue;
        if (owner_gone(t)) { release(t); continue; }
        out_err("A full-screen app is already open on this terminal.");
        return;
    }
    TuiTerm *t = (TuiTerm *)calloc(1, sizeof(TuiTerm));
    for (int k = 0; !t && k < TT_ROOM_STEPS && apps_make_room_step(); k++) t = (TuiTerm *)calloc(1, sizeof(TuiTerm));
    if (!t) {
        out_err("Not enough memory for a full-screen app (%u KB needed). 'freeup' shows what is holding it.",
                (unsigned)((sizeof(TuiTerm) + 1023) / 1024));
        return;
    }
    t->owner = task_self();
    t->term = term;
    t->w = 80; t->h = 24;
    tuikey_init(&t->keys);
    bool placed = false;
    lock_hw_enter();
    for (TuiTerm *&slot : g_tt)
        if (!slot) { slot = t; placed = true; break; }
    lock_hw_exit();
    if (!placed) {
        free(t);
        out_err("Too many full-screen apps open at once (%d).", TT_MAX);
        return;
    }

    esc(t, "\033[?1049h");     // the alternate screen, so the shell scrollback survives
    esc(t, "\033[?25l");       // hide the cursor; an app that wants one places it
    esc(t, TUI_MOUSE_ON);
    esc(t, "\033[2J");

    // After the alternate screen is up, so the answer describes the screen the
    // app will actually draw on.
    query_size(t, &t->w, &t->h);

    // The last frame sent, sized to this terminal (tui.h, tui_alloc): 5.8 KB for
    // 80x24 where a fixed grid was 12 KB whatever the terminal.
    t->shown = shown_alloc(t->w, t->h);
    if (!t->shown) {
        // Refuse rather than half-start. A TUI with no previous frame to diff
        // against would repaint everything every time, which at 115200 baud is
        // slower than useless.
        uint16_t w = t->w, h = t->h;
        tui_clamp(&w, &h);
        uint32_t need = (uint32_t)w * h * sizeof(TuiCell) + 8;
        esc(t, TUI_MOUSE_OFF);
        esc(t, "\033[?25h");
        esc(t, "\033[?1049l");
        release(t);
        // Usually the memory is there but in pieces: a package with a big working
        // area (browse has 45 KB) has just taken the largest one.
        if (heap_free() >= need)
            out_err("A full-screen app needs one free %u KB block and the memory is in smaller pieces (heap fragmented). 'freeup' shows what is holding it.",
                    (unsigned)((need + 1023) / 1024));
        else
            out_err("Not enough memory for a full-screen app (%u KB needed). 'freeup' shows what is holding it.",
                    (unsigned)((need + 1023) / 1024));
        return;
    }
    // The first frame sends everything: shown_alloc left the remembered screen
    // empty, which nothing matches.
}

void tuiterm_end(void) {
    TuiTerm *t = mine_tt();
    if (!t) return;
    // Order matters on the way out. Leaving mouse reporting on means the
    // terminal sends escape sequences to the SHELL for every click afterwards,
    // which looks like the device has started typing by itself.
    esc(t, TUI_MOUSE_OFF);
    esc(t, "\033[0m");
    esc(t, "\033[?25h");
    esc(t, "\033[?1049l");     // back to the shell's screen, scrollback intact
    release(t);
}

void tuiterm_present(const TuiScreen *s) {
    TuiTerm *t = mine_tt();
    if (!t) return;
    // The remembered frame has to hold this one. After the terminal grew, the app's
    // screen may have grown first: grow this too, and when there is no memory for
    // it, skip the frame rather than write past the end.
    uint32_t area = (uint32_t)s->w * s->h;
    TuiScreen *shown = shown_lock(t);
    if (!shown) {
        // Thrown away to make room while the app was idle (a frame is only ever
        // DISCARDABLE, so a lock that fails means that), or no memory for one
        // last time: a new one, and this frame sends everything.
        if (t->shown) heap_mh_free(t->shown);
        t->shown = shown_alloc(s->w, s->h);
        shown = shown_lock(t);
    }
    if (!shown) return;
    if (area > tui_capacity(shown)) {
        shown_unlock(t);
        int bigger = shown_alloc(s->w, s->h);
        TuiScreen *b = bigger ? (TuiScreen *)heap_mh_lock(bigger) : nullptr;
        if (!b || tui_capacity(b) < area) { if (bigger) heap_mh_free(bigger); return; }
        heap_mh_free(t->shown);
        t->shown = bigger;
        shown = b;                       // locked, as the rest of this needs
    }
    // Locked from here to the end: the frame is compared and written cell by
    // cell while the bytes go out, and the output can wait for the terminal.

    bool full = (shown->w != s->w || shown->h != s->h);
    if (full) {
        tx(t, "\033[2J", 4);
        shown->w = s->w;
        shown->h = s->h;
        for (uint32_t i = 0; i < (uint32_t)s->w * s->h; i++) {
            shown->cells[i].ch = 0;      // nothing can match, so everything sends
        }
    }

    uint8_t cur_attr = 0xff, cur_fg = 0xff;   // unknown, so the first cell sets it
    int last_x = -99, last_y = -99;

    for (int y = 0; y < (int)s->h; y++) {
        for (int x = 0; x < (int)s->w; x++) {
            uint32_t i = (uint32_t)y * s->w + x;
            const TuiCell &now = s->cells[i];
            TuiCell &was = shown->cells[i];
            if (now.ch == was.ch && now.attr == was.attr && now.fg == was.fg) continue;

            // Only move when the cursor is not already where it needs to be:
            // consecutive changed cells cost one byte each rather than eight.
            if (!(last_y == y && last_x == x)) { move_to(t, x, y); last_x = x; last_y = y; }
            apply_attr(t, now.attr, now.fg, &cur_attr, &cur_fg);
            tx_ch(t, now.ch >= 32 && now.ch < 127 ? now.ch : ' ');
            last_x++;
            was = now;
        }
    }
    // One write for the whole frame. Nothing above reached the wire until here.
    tx(t, "\033[0m", 4);
    tx_flush(t);
    shown_unlock(t);
}

void tuiterm_cursor(int x, int y, bool visible) {
    TuiTerm *t = mine_tt();
    if (!t) return;
    if (visible) { move_to(t, x, y); esc(t, "\033[?25h"); }
    else         esc(t, "\033[?25l");
}

bool tuiterm_poll(TuiEvent *out) {
    TuiTerm *tt = mine_tt();
    if (!tt || !out) return false;

    // A remote terminal says when its window changes (SSH's window-change; the size
    // hook reads the latest). The app hears it as an event and lays itself out
    // again; everything on screen is sent afresh, since the terminal's contents no
    // longer match what was drawn. A serial terminal never says: Ctrl+L asks.
    if (const TaskTerm *t = task_shell()->term) {
        uint16_t cw = 0, ch = 0;
        if (t->size && t->size(t->ctx, &cw, &ch) && cw >= 20 && ch >= 5) {
            if (cw > TUI_MAX_W) cw = TUI_MAX_W;
            if (ch > TUI_MAX_H) ch = TUI_MAX_H;
            if (cw != tt->w || ch != tt->h) {
                tt->w = cw; tt->h = ch;
                // The next frame sends everything (and clears first, since the
                // remembered size no longer matches). Not cleared here: a package
                // that does not know the event would be left looking at nothing.
                shown_forget(tt);
                TuiEvent e;
                memset(&e, 0, sizeof(e));
                e.kind = TUI_EV_RESIZE;
                e.x = cw; e.y = ch;
                *out = e;
                return true;
            }
        }
    }

    // Consume bytes until an event is COMPLETE, or the input runs dry.
    //
    // Reading one byte per call and returning false on a partial sequence was
    // wrong in a way that looked like flaky hardware. An arrow key is three
    // bytes and a mouse report is around eleven, so a caller's
    // `while (poll(&e))` loop exited part-way through one, drew a frame, and
    // came back later. If that took longer than the lone-Escape timeout, the
    // parser gave up mid-sequence and emitted an Escape, and the remaining
    // bytes — '[', '<', digits — arrived as literal keystrokes.
    //
    // That is why scrolling jumbled the screen and why keys sometimes did
    // nothing: the sequence was being torn in half by the frame in between.
    //
    // Bounded so a stream of bytes cannot hold the caller here forever; the
    // limit is far above any real sequence.
    for (int guard = 0; guard < 64; guard++) {
        uint32_t now = task_now_ms();
        int c = intr_getkey();          // not getchar: see intr_getkey
        if (c < 0) {
            // A lone Escape only becomes an Escape once enough time has passed
            // without a following byte. Checking here is what makes the key
            // work rather than appearing dead until some later keypress.
            TuiEvent e = tuikey_timeout(&tt->keys, now);
            if (e.kind != TUI_EV_NONE) { *out = e; return true; }
            return false;
        }
        TuiEvent e = tuikey_feed(&tt->keys, (uint8_t)c, now);
        if (e.kind != TUI_EV_NONE) { *out = e; return true; }
    }
    return false;
}

bool tuiterm_active(void) { return mine_tt() != nullptr; }
