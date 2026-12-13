// tabs: several shells in one terminal, with a bar along the top.
//
//   tabs        open them (one tab to start), on the terminal it is typed in:
//               the USB console or an SSH login
//
// What a Linux console's Ctrl+Alt+F1..F6 gives, or tmux and screen: each tab is
// a shell of its own, with its own screen, its own Ctrl+C, its own working
// directory and its own sudo grace; a full-screen app (htop, the editor,
// browse) runs in one while the others carry on. The bar shows the tabs, the
// one in front standing out, and a few figures on the right: the time, how busy
// the CPU is, memory, free space and disk activity (Tabs.Widgets chooses them;
// they are dropped from the right when the window is narrow).
//
// The keys are in core/tabbar.h: Ctrl+B then a letter (c new, x close, n/p next
// and previous, 0-9, , rename, < > scroll the bar, [ scroll back, d leave, ?
// help), Alt+1..9 and Alt+Left/Right, and the mouse on the bar. Ctrl+B is
// Tabs.Prefix=b; any letter can be the prefix instead.
//
// --- the shape --------------------------------------------------------------------
//
// THE MULTIPLEXER is the task that typed `tabs`: the console's shell, or an SSH
// login's. It reads that terminal's keys, hands them to the tab in front, and
// draws: the bar, and whatever in the tab in front has changed.
//
// EACH TAB is a task of its own on an 8 KB shell stack, running the line editor
// and every command typed, as an SSH session's shell does (sshd.cpp), with a
// TaskTerm of its own: keys from a small ring the multiplexer fills, a size
// that is the window less the bar, and `logout` closing the tab. What it prints
// goes (out_capture_begin_term) straight into an in-memory terminal
// (core/vterm.h) under the tab's lock; the multiplexer takes the rows that
// changed, a row at a time under the same lock, and sends them after letting
// go of it. So a tab nobody is looking at still has its screen kept up to date,
// switching to it is a repaint from memory, and nothing ever waits on the
// terminal while holding a tab's lock - a command printing inside a filesystem
// walk takes the lock for as long as it takes to update a few cells.
//
// The in-memory terminal is a movable block (heap_mh_*): a tab in the
// background does not pin a hole in the heap.
//
// PAGING (Swap.Auto, core/pager.h). A tab in the background whose shell is
// waiting at its prompt prints nothing until it is given a key, and only the
// tab in front is given keys. So while it is like that, its screen and its
// history are marked PAGEABLE, and when memory runs short the make-room ladder
// may write them to a page file and free them. Before anything can print into
// the tab again (it comes to the front, or a key reaches its shell), whoever
// gets there first - the multiplexer in switch_to, the tab's own task in
// le_getch - takes the mark off and brings them back (tab_unpage), from task
// level with no lock held. The screen is never paged otherwise: it is written
// from inside the output layer, which cannot wait for the flash, so a screen on
// flash there would be output lost (counted in `dropped`, and never expected).
//
// HISTORY. The real terminal is on its alternate screen and is repainted from
// the tabs' grids, with mouse reporting on for the bar, so its own scrollback
// never sees a line and its wheel arrives here as a mouse report. So each tab
// keeps the lines that scroll off its screen itself (core/scrollback.h, fed by
// vterm's scrolloff hook) in a second movable block, and the wheel, Ctrl+B [
// and Shift+PgUp scroll the tab in front back through them. Scrolled by the
// wheel, any key or new output returns to the live screen, as a terminal does;
// in the scroll mode Ctrl+B [ starts, the view stays on its lines until q (as
// tmux's copy mode). The ring starts at 1 KB at the first line that scrolls
// off and doubles up to Tabs.Scrollback while that leaves TABS_RESERVE free;
// when memory runs short it is given back, a tab's whole history at a time,
// after every idle package (apps_set_room_hook), and grows again afterwards.
//
// MEMORY: per tab, the 8 KB stack, the screen (2 bytes a cell: 3.6 KB at
// 80x23) and about 0.6 KB of the rest - about 12.4 KB at 80x24 - and the
// history, up to Tabs.Scrollback. A new tab is refused, saying so, when it
// would leave less than TABS_RESERVE free for the commands the tabs run.
#include "command.h"
#include "out.h"
#include "task.h"
#include "interrupt.h"
#include "lock.h"
#include "kernel.h"
#include "session.h"
#include "shell.h"
#include "lineedit.h"
#include "history.h"
#include "sudo.h"
#include "registry.h"
#include "logring.h"
#include "storage.h"
#include "iostat.h"
#include "apps.h"
#include "vterm.h"
#include "tabbar.h"
#include "scrollback.h"
#include "help.h"
#include "swap.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "pico/stdlib.h"
#include "pico/aon_timer.h"

#define TABS_MAX      8
#define TAB_IN        256         // keys waiting for a tab: a power of two
#define TABS_TX       512
#define TABS_DIVERT   512         // other tasks' console output, while at the console
#define TABS_FRAME_MS 25          // at most this often a repaint
#define TABS_PROBE_MS 2000        // the console's size is asked this often

// The largest screen a tab keeps, and what a new tab must leave free.
#if defined(PICO_RP2040) && PICO_RP2040
#define TABS_MAX_W    100
#define TABS_MAX_H    40
#define TABS_RESERVE  (12 * 1024)
#define TABS_LOW      (4 * 1024)
#else
#define TABS_MAX_W    132
#define TABS_MAX_H    50
#define TABS_RESERVE  (24 * 1024)
#define TABS_LOW      (8 * 1024)
#endif
// TABS_LOW: free memory below this and the multiplexer gives history back by
// itself, for allocations that never ask for room (a new login's stack).
#define TABS_SB_FIRST 1024         // a tab's history starts at this, and doubles
#define TABS_WHEEL    3            // lines a notch of the wheel moves

struct Mux;

struct Tab {
    Mux     *mux;
    RpcLock  lock;                 // the screen below
    int      vt;                   // the in-memory terminal: a movable block
    volatile uint16_t cols, rows;  // its size, what the tab's terminal reports
    int      sb;                   // its history: a movable block, or 0 (under `lock`)
    uint32_t sb_cap;               // the ring's size in that block, 0 with none
    int      pg_vt, pg_sb;         // the handles marked PAGEABLE now, 0 none (under `lock`)
    volatile bool maybe_out;       // a page-in did not finish: something may still be out
    uint32_t unpage_ms;            // when tab_unpage last had to give up
    uint32_t dropped;              // writes that found the screen paged out (never expected)
    TaskTerm term;
    int      pid;
    uint16_t dom;
    volatile bool hangup;          // close it
    volatile bool done;            // its task has finished
    volatile bool running;         // a command is running in it
    volatile bool front;           // it is the one on screen
    volatile bool activity, bell;
    bool     line_ended;
    bool     named;
    bool     hint;                 // the first tab says which keys to use
    char     name[TAB_NAME_MAX];   // given with Ctrl+B ,
    char     cmd[TAB_NAME_MAX];    // what is running, for the bar
    char     user[TASK_USER_MAX];
    // Keys, multiplexer to tab: one writer, one reader.
    uint8_t  in[TAB_IN];
    volatile uint32_t in_head, in_tail;
    char     fmt[192];             // where the output layer formats a line
};

enum { MODE_NORMAL = 0, MODE_RENAME, MODE_CLOSE, MODE_LEAVE, MODE_HELP };

struct Mux {
    Tab     *tab[TABS_MAX];
    uint8_t  n, front, last, first;
    bool     follow;               // the bar keeps the front tab in view
    uint16_t W, H;                 // the real terminal
    bool     console;              // drawing on the USB console (else a login)
    const TaskTerm *term;          // the login's terminal, or null
    bool     mouse;
    uint8_t  prefix;
    TabKeys  keys;
    TabBar   bar;
    int      mode;
    char     edit[TAB_NAME_MAX];
    char     msg[96];
    uint32_t msg_until;
    bool     armed_shown;
    bool     bar_dirty, full;
    // The tab in front, scrolled back through its history.
    uint32_t sb_max;               // Tabs.Scrollback, in bytes
    bool     view;                 // scrolled back (or in the scroll mode)
    bool     vmode;                // the scroll mode (Ctrl+B [): stays on its lines
    bool     vdirty;               // the view is to be drawn again
    uint32_t back;                 // lines above the live screen
    uint32_t vlines;               // lines the tab keeps, when last looked at
    uint32_t vtotal;               // the history's line count when last looked at
    uint32_t last_frame, last_widgets, last_probe, last_house;
    uint32_t seen_seq;
    // The widgets.
    char     wsel[8];              // which, in order: c p m f i
    uint8_t  nw;
    char     wtext[8][20];
    uint32_t cpu_busy, cpu_at;
    // Output.
    char     tx[TABS_TX];
    uint32_t txl;
    // History, shared by the tabs.
    RpcLock  hist_lock;
    HistRing hist;
    // What other tasks printed for the console while we own it.
    char     div[TABS_DIVERT];
    volatile uint32_t div_head, div_tail;
    uint32_t created;
    uint32_t leaving;              // when every tab was told to close, or 0
};

// --- the ring of keys ----------------------------------------------------------------

static uint32_t in_free(const Tab *t) {
    uint32_t h = __atomic_load_n(&t->in_head, __ATOMIC_ACQUIRE);
    uint32_t tl = __atomic_load_n(&t->in_tail, __ATOMIC_ACQUIRE);
    return TAB_IN - 1 - ((h - tl) & (TAB_IN - 1));
}

static bool in_put(Tab *t, const char *d, uint32_t n) {
    if (in_free(t) < n) return false;
    uint32_t h = t->in_head;
    for (uint32_t i = 0; i < n; i++) t->in[(h + i) & (TAB_IN - 1)] = (uint8_t)d[i];
    __atomic_store_n(&t->in_head, (h + n) & (TAB_IN - 1), __ATOMIC_RELEASE);
    return true;
}

static int in_get(Tab *t) {
    uint32_t tl = t->in_tail;
    if (tl == __atomic_load_n(&t->in_head, __ATOMIC_ACQUIRE)) return -1;
    int c = t->in[tl];
    __atomic_store_n(&t->in_tail, (tl + 1) & (TAB_IN - 1), __ATOMIC_RELEASE);
    return c;
}

// --- the screen, under the tab's lock --------------------------------------------------

// The in-memory terminal, locked and with its pointers put right (the block may
// have moved since). Hold the tab's lock around this and vt_unlock.
static VTerm *vt_lock(Tab *t) {
    VTerm *vt = (VTerm *)heap_mh_lock(t->vt);
    if (vt) vterm_rebind(vt);
    return vt;
}
static void vt_unlock(Tab *t) { heap_mh_unlock(t->vt); }

// A question the program in the tab asked the terminal (where is the cursor):
// the answer arrives as if typed.
// DEVICE-UNCONFIRMED: nothing in the OS asks from inside a tab (tuiterm asks the
// TaskTerm instead); vterm_test proves the answer, not a program reading it.
static void tab_reply(void *ctx, const char *s, uint32_t n) { in_put((Tab *)ctx, s, n); }

// Where everything the tab's shell and its commands print goes.
static void tab_sink(void *ctx, const char *d, uint32_t n) {
    Tab *t = (Tab *)ctx;
    LockGuard g(&t->lock);
    if (VTerm *vt = vt_lock(t)) {
        vterm_feed(vt, d, n);
        if (vt->bell) { vt->bell = false; if (!t->front) t->bell = true; }
        vt_unlock(t);
    } else {
        t->dropped++;
    }
    if (!t->front) t->activity = true;
}

// --- the history, under the tab's lock -------------------------------------------------

// The running multiplexers (the console's and SSH logins'), so memory running
// short can take history back from any of them. Their tab lists change only
// under this lock; a tab's ring only under the tab's own.
#define TABS_MUXES 4
static RpcLock g_mux_lock;
static Mux    *g_muxes[TABS_MUXES];

static SbRing *sb_lock(Tab *t) { return t->sb ? (SbRing *)heap_mh_lock(t->sb) : nullptr; }
static void    sb_unlock(Tab *t) { if (t->sb) heap_mh_unlock(t->sb); }

// The history in a ring of `cap` bytes (0: none), keeping the newest lines that
// fit. False, and the old one kept, when there is no memory for the new one.
static bool sb_resize(Tab *t, uint32_t cap) {
    int nid = 0;
    if (cap) {
        nid = heap_mh_alloc(sb_bytes(cap));
        if (!nid) return false;
        SbRing *old = sb_lock(t);
        sb_copy(heap_mh_lock(nid), sb_bytes(cap), old);    // a null old (paged out): empty
        heap_mh_unlock(nid);
        if (old) sb_unlock(t);
    }
    if (t->sb) heap_mh_free(t->sb);
    t->sb = nid;
    t->sb_cap = cap;
    t->pg_sb = 0;                  // a new ring is not marked (tab_pageable marks it)
    return true;
}

// A row leaving the top of the tab's screen (vterm's scrolloff), during
// tab_sink or a resize: under the tab's lock, with the screen locked. Never
// waits and never fails the output: with no memory the oldest lines go, or
// this one does.
static void tab_scrolled(void *ctx, const VtCell *row, uint16_t w) {
    Tab *t = (Tab *)ctx;
    uint32_t max = t->mux->sb_max;
    if (!max) return;
    uint32_t cost = sb_cost(row, w);
    bool room = false;
    SbRing *had = sb_lock(t);
    if (had) { room = had->cap - had->used >= cost; sb_unlock(t); }
    // In a page file (a quiet tab, core/pager.h): never replaced from here, which
    // would copy nothing into the new ring and free the old one. Nothing should
    // print into a paged tab at all (see PAGING above); if it does, this line
    // is not kept, and the history is.
    else if (t->sb) { t->dropped++; return; }
    if (!room && t->sb_cap < max) {
        // Grow while what it leaves is more than the tabs keep back for commands.
        uint32_t next = t->sb_cap ? t->sb_cap * 2 : TABS_SB_FIRST;
        if (next > max) next = max;
        if (heap_free() > TABS_RESERVE + sb_bytes(next)) sb_resize(t, next);
    }
    if (SbRing *r = sb_lock(t)) { sb_push(r, row, w); sb_unlock(t); }
}

// How many lines the tab keeps, and how many it has ever kept.
static void sb_count(Tab *t, uint32_t *lines, uint32_t *total) {
    LockGuard g(&t->lock);
    SbRing *r = sb_lock(t);
    *lines = r ? r->lines : 0;
    *total = r ? r->total : 0;
    if (r) sb_unlock(t);
}

// Memory is short: give back the largest history there is, whole. One step of
// apps_make_room_step, its last; true when something went. Whole, not halved:
// halving allocates during the shortage and frees a kilobyte or two a step,
// and a full-screen app on a Pico W needs its frame in the next few steps.
// Seen on a Pico W and a Pico, from tuiterm and a package's demand load.
// DEVICE-UNCONFIRMED: reached from an RP2350 package's own ABI call (an HTTPS
// open on the package's stack, in its sandbox).
static bool tabs_give_back(void) {
    LockGuard g(&g_mux_lock);
    Tab *big = nullptr;
    for (int i = 0; i < TABS_MUXES; i++) {
        Mux *m = g_muxes[i];
        if (!m) continue;
        for (uint8_t j = 0; j < m->n; j++)
            // In RAM only: one in a page file frees nothing by going.
            if (m->tab[j]->sb_cap > (big ? big->sb_cap : 0) && heap_mh_state(m->tab[j]->sb) == HEAP_MH_RESIDENT)
                big = m->tab[j];
    }
    if (!big) return false;
    LockGuard tg(&big->lock);
    if (!big->sb_cap) return false;
    uint32_t was = big->sb_cap;
    sb_resize(big, 0);
    log_addf(LOG_K_INFO, "tabs: a tab's history (%lu KB) given back to make room",
             (unsigned long)((was + 1023) / 1024));
    return true;
}

static void mux_register(Mux *m, bool on) {
    LockGuard g(&g_mux_lock);
    for (int i = 0; i < TABS_MUXES; i++) {
        if (on && !g_muxes[i]) { g_muxes[i] = m; return; }
        if (!on && g_muxes[i] == m) { g_muxes[i] = nullptr; return; }
    }
}

// --- the tab's shell ---------------------------------------------------------------------

static int  term_getkey(void *ctx) { return in_get((Tab *)ctx); }
static void term_hangup(void *ctx) { ((Tab *)ctx)->hangup = true; }
static bool term_size(void *ctx, uint16_t *cols, uint16_t *rows) {
    Tab *t = (Tab *)ctx;
    *cols = t->cols;
    *rows = t->rows;
    return true;          // a terminal, with a size: colour and escapes are kept
}

// --- paging a quiet tab (Swap.Auto) ----------------------------------------------------

// Mark this background tab's screen and history PAGEABLE: its shell is at the
// prompt with no key waiting. Cheap when already done (no lock).
static void tab_pageable(Tab *t) {
    if (t->pg_vt == t->vt && t->pg_sb == t->sb) return;
    LockGuard g(&t->lock);
    // Under the lock tab_unpage takes: a tab put in front meanwhile (switch_to,
    // which sets `front` before it unpages) is never marked after the unpage.
    if (t->front) return;
    if (t->pg_vt != t->vt) { heap_mh_set_flags(t->vt, HEAP_MH_PAGEABLE); t->pg_vt = t->vt; }
    if (t->sb && t->pg_sb != t->sb) { heap_mh_set_flags(t->sb, HEAP_MH_PAGEABLE); t->pg_sb = t->sb; }
}

// A blank screen in place of one whose page file could not be read back.
static void tab_new_screen(Tab *t) {
    LockGuard g(&t->lock);
    if (heap_mh_state(t->vt) != HEAP_MH_GONE) return;
    int nid = heap_mh_alloc(vterm_bytes(t->cols, t->rows));
    if (!nid) return;
    VTerm *vt = vterm_init(heap_mh_lock(nid), t->cols, t->rows);
    vt->reply = tab_reply;
    vt->reply_ctx = t;
    vt->scrolloff = tab_scrolled;
    vt->scrolloff_ctx = t;
    heap_mh_unlock(nid);
    heap_mh_free(t->vt);
    t->vt = nid;
    t->pg_vt = 0;
}

// Take the marks off and bring back whatever went to the page files, before
// the tab can print again. From task level, holding no lock (swap.h). False
// when its screen is still out (no memory for it yet): try again later.
static bool tab_unpage(Tab *t) {
    if (!t->pg_vt && !t->pg_sb && !t->maybe_out) return true;
    int vt, sb;
    {
        LockGuard g(&t->lock);
        if (t->pg_vt) { heap_mh_set_flags(t->pg_vt, 0); t->pg_vt = 0; }
        if (t->pg_sb) { heap_mh_set_flags(t->pg_sb, 0); t->pg_sb = 0; }
        vt = t->vt;
        sb = t->sb;
    }
    t->maybe_out = true;
    int r = swap_page_in(vt);
    if (r == 0) { t->unpage_ms = task_now_ms() | 1; return false; }
    if (r < 0) {
        tab_new_screen(t);
        log_addf(LOG_K_WARN, "tabs: a tab's screen could not be read back from its page file; it starts blank");
    }
    if (sb && swap_page_in(sb) != 1) {
        // Its history could not come back (no memory for it, or lost): let it
        // go rather than hold the tab up, as memory running short does anyway.
        LockGuard g(&t->lock);
        if (t->sb == sb && heap_mh_state(sb) != HEAP_MH_RESIDENT) {
            heap_mh_free(sb);
            t->sb = 0;
            t->sb_cap = 0;
            log_addf(LOG_K_INFO, "tabs: a tab's history stayed out of memory and was let go");
        }
    }
    t->maybe_out = false;
    return true;
}

static int le_getch(void *ctx, uint32_t) {
    Tab *t = (Tab *)ctx;
    bool key = t->in_tail != __atomic_load_n(&t->in_head, __ATOMIC_ACQUIRE);
    if (key || t->front || t->hangup) {
        // About to print (the key's echo) or to be looked at: the screen first.
        // A failed page-in is tried again at most twice a second.
        bool wait = t->maybe_out && t->unpage_ms && (uint32_t)(task_now_ms() - t->unpage_ms) < 500u;
        if ((wait || !tab_unpage(t)) && key && !t->hangup) {
            task_sleep_ms(5);
            return LE_NO_KEY;
        }
    } else {
        tab_pageable(t);
    }
    int c = in_get(t);
    if (c >= 0) return c;
    // Only a hangup ends the tab. A stop request at the prompt was aimed at the
    // command before (the watchdog asks a long flash copy to stop when it
    // finally yields): it ended a tab whose copy had simply been slow.
    if (t->hangup) { t->line_ended = true; return '\n'; }
    if (task_should_stop()) task_clear_stop();
    task_sleep_ms(5);
    return LE_NO_KEY;
}
static void le_putch(void *, char c) { out_write(&c, 1); }

static const char *tab_history(void *ctx, int depth) {
    Mux *m = ((Tab *)ctx)->mux;
    LockGuard g(&m->hist_lock);
    return hist_ring_get(&m->hist, depth);
}

static int tab_shell(void *arg) {
    Tab *t = (Tab *)arg;
    // FIRST: this task is a login of its own (TaskShell in task.h), for the
    // same person, with its own Ctrl+C. It also drops any sudo the `tabs`
    // command was run with.
    session_attach(t->user, &t->term, t->dom);
    if (out_capture_begin_term(t->fmt, sizeof(t->fmt), tab_sink, t)) {
        if (t->hint) {
            char p = (char)('a' + t->mux->prefix - 1);
            out_multi("%sTabs: Ctrl+%c c a new tab, Ctrl+%c n / p or Alt+1..9 to switch, Ctrl+%c ? the keys, Ctrl+%c d to leave.%s",
                      C_GRAY, p - 32, p - 32, p - 32, p - 32, C_RESET);
        }
        for (;;) {
            char prompt[96];
            shell_prompt_text(prompt, sizeof(prompt));
            LineEdit le{};
            le.io.getch = le_getch;
            le.io.putch = le_putch;
            le.io.ctx = t;
            le.complete = shell_complete;
            le.history = tab_history;
            le.history_ctx = t;
            le.prompt = prompt;
            char line[HIST_LINE_MAX];   // what history keeps whole
            t->line_ended = false;
            line_edit(&le, line, sizeof(line));
            if (t->hangup) break;
            if (line[0]) {
                {
                    LockGuard g(&t->mux->hist_lock);
                    hist_ring_add(&t->mux->hist, line);
                }
                // The first word, for the bar: "htop", "ping".
                const char *s = line;
                while (*s == ' ') s++;
                uint32_t k = 0;
                auto word_end = [](char c) { return !c || c == ' ' || c == ';' || c == '|' || c == '&' || c == '>'; };
                while (!word_end(s[k]) && k + 1 < sizeof(t->cmd)) k++;
                char w[TAB_NAME_MAX];
                memcpy(w, s, k);
                w[k] = 0;
                if (!strcmp(w, "sudo")) { s += k; while (*s == ' ') s++; k = 0;
                    while (!word_end(s[k]) && k + 1 < sizeof(w)) k++; memcpy(w, s, k); w[k] = 0; }
                memcpy(t->cmd, w, sizeof(w));
                intr_clear();
                t->running = true;
                shell_run_input(line);
                t->running = false;
                t->cmd[0] = 0;
            }
            if (!t->hangup) task_clear_stop();
            if (t->hangup || t->line_ended) break;
        }
        out_capture_end();
    }
    __atomic_store_n(&t->done, true, __ATOMIC_RELEASE);
    return 0;
}

// --- output to the real terminal -----------------------------------------------------------

static void tx_flush(Mux *m) {
    if (!m->txl) return;
    out_write(m->tx, m->txl);
    m->txl = 0;
}
static void tx(Mux *m, const char *d, uint32_t n) {
    if (m->txl + n > TABS_TX) tx_flush(m);
    if (n > TABS_TX) { out_write(d, n); return; }
    memcpy(m->tx + m->txl, d, n);
    m->txl += n;
}
static void txs(Mux *m, const char *s) { tx(m, s, (uint32_t)strlen(s)); }
static void tx_at(Mux *m, int x, int y) {
    char b[20];
    int n = snprintf(b, sizeof(b), "\033[%d;%dH", y + 1, x + 1);
    tx(m, b, (uint32_t)n);
}

// --- the size of things -----------------------------------------------------------------------

static void tab_size_for(const Mux *m, uint16_t *w, uint16_t *h) {
    uint16_t cw = m->W, ch = (uint16_t)(m->H > 1 ? m->H - 1 : 1);
    if (cw > TABS_MAX_W) cw = TABS_MAX_W;
    if (ch > TABS_MAX_H) ch = TABS_MAX_H;
    *w = cw; *h = ch;
}

// Give a tab a screen of the size the window now has. Kept as it was, smaller
// or larger than the window, when there is no memory for a new one.
static void tab_fit(Mux *m, Tab *t) {
    uint16_t w, h;
    tab_size_for(m, &w, &h);
    if (t->cols == w && t->rows == h) return;
    LockGuard g(&t->lock);
    // On flash (a quiet tab, paged out): resized when it comes back (switch_to).
    // The history too: a resize scrolls rows into it.
    if (heap_mh_state(t->vt) != HEAP_MH_RESIDENT || (t->sb && heap_mh_state(t->sb) != HEAP_MH_RESIDENT))
        return;
    int nid = heap_mh_alloc(vterm_bytes(w, h));
    if (!nid) return;
    VTerm *old = vt_lock(t);
    VTerm *nv = old ? vterm_copy(heap_mh_lock(nid), old, w, h) : nullptr;
    if (old) vt_unlock(t);
    heap_mh_unlock(nid);
    if (!nv) { heap_mh_free(nid); return; }
    heap_mh_free(t->vt);
    t->vt = nid;
    t->pg_vt = 0;
    t->cols = w;
    t->rows = h;
}

static void resize(Mux *m, uint16_t w, uint16_t h) {
    if (w < 20 || h < 5) return;
    if (w == m->W && h == m->H) return;
    m->W = w; m->H = h;
    for (uint8_t i = 0; i < m->n; i++) tab_fit(m, m->tab[i]);
    m->full = true;
}

// Ask the USB console how big it is: park the cursor far away and ask where it
// went. The answer comes back among the keys (core/tabbar.h, TA_SIZE).
static void probe(Mux *m) {
    txs(m, "\0337\033[999;999H\033[6n\0338");
    tx_flush(m);
    m->last_probe = task_now_ms();
}

// --- the bar --------------------------------------------------------------------------------

static void fmt_bytes(char *out, uint32_t cap, uint32_t b) {
    if (b >= 10u * 1024 * 1024) snprintf(out, cap, "%luM", (unsigned long)(b / (1024 * 1024)));
    else if (b >= 1024 * 1024) snprintf(out, cap, "%lu.%luM", (unsigned long)(b / (1024 * 1024)),
                                        (unsigned long)(b % (1024 * 1024) * 10 / (1024 * 1024)));
    else snprintf(out, cap, "%luK", (unsigned long)(b / 1024));
}

static void widgets_update(Mux *m) {
    uint32_t now = task_now_ms();
    uint32_t busy = task_busy_ms();
    uint32_t dt = now - m->cpu_at, db = busy >= m->cpu_busy ? busy - m->cpu_busy : 0;
    unsigned cores = task_core_count() ? task_core_count() : 1;
    unsigned cpu = dt ? (unsigned)((uint64_t)db * 100 / ((uint64_t)dt * cores)) : 0;
    if (cpu > 100) cpu = 100;
    m->cpu_busy = busy;
    m->cpu_at = now;
    for (uint8_t i = 0; i < m->nw; i++) {
        char *o = m->wtext[i];
        const uint32_t cap = sizeof(m->wtext[i]);
        switch (m->wsel[i]) {
            case 'c': {
                struct tm tmv;
                if (!strcmp(reg_get("System.Clock_Set", "false"), "true") && aon_timer_get_time_calendar(&tmv)) {
                    int off = (int)reg_get_int("System.TZ_Offset", 0);
                    int mins = (tmv.tm_hour * 60 + tmv.tm_min + off * 60) % 1440;
                    if (mins < 0) mins += 1440;
                    snprintf(o, cap, "%02d:%02d", mins / 60, mins % 60);
                } else {
                    // No clock set: how long it has been up, which is never wrong.
                    uint32_t s = now / 1000;
                    snprintf(o, cap, "up %lu:%02lu", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60));
                }
                break;
            }
            case 'p': snprintf(o, cap, "CPU %u%%", cpu); break;
            case 'm': {
                uint32_t t = heap_total(), f = heap_free();
                snprintf(o, cap, "Mem %u%%", t ? (unsigned)((uint64_t)(t - f) * 100 / t) : 0u);
                break;
            }
            case 'f': {
                char b[12];
                fmt_bytes(b, sizeof(b), storage_free_bytes_display());
                snprintf(o, cap, "Free %s", b);
                break;
            }
            case 'i': {
                IoRates r;
                iostat_rates(IO_FLASH, &r);
                snprintf(o, cap, "IO %u%%", (unsigned)((r.busy_permille + 5) / 10));
                break;
            }
            default: o[0] = 0; break;
        }
    }
    m->last_widgets = now;
    m->bar_dirty = true;
}

static void widgets_choose(Mux *m) {
    // Tabs.Widgets: names separated by commas, in the order wanted (the last
    // go first when the window is narrow).
    const char *spec = reg_get("Tabs.Widgets", "clock,cpu,mem,free,io");
    m->nw = 0;
    const char *p = spec;
    while (*p && m->nw < 8) {
        while (*p == ',' || *p == ' ') p++;
        const char *s = p;
        while (*p && *p != ',' && *p != ' ') p++;
        size_t n = (size_t)(p - s);
        char k = 0;
        if (n == 5 && !strncmp(s, "clock", 5)) k = 'c';
        else if (n == 3 && !strncmp(s, "cpu", 3)) k = 'p';
        else if ((n == 3 && !strncmp(s, "mem", 3)) || (n == 3 && !strncmp(s, "ram", 3))) k = 'm';
        else if ((n == 4 && !strncmp(s, "free", 4)) || (n == 4 && !strncmp(s, "disk", 4))) k = 'f';
        else if (n == 2 && !strncmp(s, "io", 2)) k = 'i';
        if (k) m->wsel[m->nw++] = k;
    }
}

static void tab_label(const Tab *t, TabLabel *l) {
    memset(l, 0, sizeof(*l));
    const char *nm = t->named ? t->name : t->cmd[0] ? t->cmd : "sh";
    snprintf(l->name, sizeof(l->name), "%s", nm);
    l->activity = t->activity;
    l->bell = t->bell;
}

static void draw_bar(Mux *m) {
    TabLabel labels[TABS_MAX];
    for (uint8_t i = 0; i < m->n; i++) tab_label(m->tab[i], &labels[i]);
    const char *w[8];
    for (uint8_t i = 0; i < m->nw; i++) w[i] = m->wtext[i];
    const char *msg = nullptr;
    char b[96];
    char p = (char)('A' + m->prefix - 1);
    if (m->mode == MODE_RENAME) { snprintf(b, sizeof(b), "Rename tab %u: %s_", m->front + 1, m->edit); msg = b; }
    else if (m->mode == MODE_CLOSE) { snprintf(b, sizeof(b), "A command is running in tab %u. Close it? (y/n)", m->front + 1); msg = b; }
    else if (m->mode == MODE_LEAVE) { snprintf(b, sizeof(b), "Close all %u tabs and leave? (y/n)", m->n); msg = b; }
    else if (m->keys.armed) {
        snprintf(b, sizeof(b), "^%c: c new  x close  n p 0-9 switch  , rename  [ scroll  d leave  ? help", p);
        msg = b;
    } else if (m->view) {
        // Where the view is, while it is not the live screen: lines up, of how
        // many. Before any message: what is on screen is not what is running.
        snprintf(b, sizeof(b), m->vmode ? "[%lu/%lu] Scroll mode: Up Down PgUp PgDn g G, q leaves"
                                        : "[%lu/%lu] Scrolled back: wheel Up Down PgUp PgDn, other keys return",
                 (unsigned long)m->back, (unsigned long)m->vlines);
        msg = b;
    } else if (m->msg[0] && (int32_t)(m->msg_until - task_now_ms()) > 0) msg = m->msg;
    uint8_t front = m->front;
    uint8_t first = m->first;
    if (!m->follow) front = (uint8_t)(first < m->n ? first : 0);   // laid out as if the first
    tabbar_layout(&m->bar, m->W, labels, m->n, m->follow ? m->front : front, first, w, m->nw, msg);
    if (!m->follow && m->front < m->n) {
        // Scrolled by hand: the front tab may be off the bar. Its label, where
        // it is shown, is still the one standing out.
        for (uint16_t x = 0; x < m->bar.width; x++) {
            int8_t h = m->bar.hit[x];
            uint8_t ch = VT_CH(m->bar.cells[x]);
            m->bar.cells[x] = h == (int8_t)m->front ? VT_CELL(ch, 6, VT_BOLD)
                            : (h >= 0 ? VT_CELL(ch, 0, VT_REV) : m->bar.cells[x]);
        }
    }
    m->first = m->bar.first;
    tx_at(m, 0, 0);
    uint16_t pen = VT_PEN_UNKNOWN;
    char out[TABS_TX];
    uint32_t at = 0;
    while (at < m->bar.width) {
        uint32_t done = 0;
        uint32_t len = vterm_render(m->bar.cells + at, m->bar.width - at, nullptr, 0, &pen, out, sizeof(out), &done);
        tx(m, out, len);
        at += done;
        if (!done) break;
    }
    // A window wider than the bar can be: the rest of the row, as the bar.
    if (m->W > m->bar.width) {
        txs(m, "\033[0;7m");
        for (uint16_t x = m->bar.width; x < m->W; x++) tx(m, " ", 1);
    }
    txs(m, "\033[0m");
    m->bar_dirty = false;
}

// --- the tab in front ---------------------------------------------------------------------

static void draw_help(Mux *m) {
    char p = (char)('A' + m->prefix - 1);
    char l[15][80];
    int n = 0;
    snprintf(l[n++], 80, "tabs - the keys (Ctrl+%c first, then):", p);
    snprintf(l[n++], 80, "  c        a new tab              x   close this tab");
    snprintf(l[n++], 80, "  n  p     next, previous         Right Left  the same");
    snprintf(l[n++], 80, "  1 .. 9   that tab, 0 the tenth  l   the last one used");
    snprintf(l[n++], 80, "  ,        rename this tab        < > scroll the bar");
    snprintf(l[n++], 80, "  [  PgUp  scroll back through this tab: Up Down PgUp PgDn g G, q leaves");
    snprintf(l[n++], 80, "  r        redraw (and re-measure the window)");
    snprintf(l[n++], 80, "  d        close every tab and leave");
    snprintf(l[n++], 80, "  Ctrl+%c   send Ctrl+%c to the tab", p, p);
    snprintf(l[n++], 80, "Without the prefix: Alt+1..9 and Alt+Left/Right switch,");
    snprintf(l[n++], 80, "a click on the bar picks a tab (Shift+drag to select text),");
    snprintf(l[n++], 80, "and the wheel (or Shift+PgUp) scrolls back; any key returns.");
    snprintf(l[n++], 80, "Tabs.Prefix, .Widgets, .Mouse, .Scrollback in the registry.");
    snprintf(l[n++], 80, "Any key closes this.");
    for (int i = 0; i < n && i + 2 < m->H; i++) {
        tx_at(m, 1, i + 2);
        txs(m, i == 0 ? "\033[0;1;36m" : "\033[0m");
        tx(m, l[i], (uint32_t)strnlen(l[i], (size_t)(m->W > 2 ? m->W - 2 : 1)));
        txs(m, "\033[0m\033[K");
    }
}

// Send what changed in the tab in front: whole when `full`.
static void draw_tab(Mux *m, bool full) {
    if (!m->n) return;
    Tab *t = m->tab[m->front];
    uint16_t rows = (uint16_t)(m->H - 1);
    uint16_t pen = VT_PEN_UNKNOWN;
    VtCell cells[TABS_MAX_W];
    uint32_t glyphs[VT_GLYPHS];
    uint8_t nglyph = 0;
    char out[TABS_TX];
    uint16_t vw = 0, vh = 0, cx = 0, cy = 0;
    bool cur_on = true;
    for (uint16_t y = 0; y < rows; y++) {
        uint16_t lo = 0, hi = 0;
        bool any;
        {
            LockGuard g(&t->lock);
            VTerm *vt = vt_lock(t);
            if (!vt) return;
            vw = vt->w; vh = vt->h;
            any = y < vt->h && vterm_take_dirty(vt, y, &lo, &hi);
            if (full) { lo = 0; hi = vt->w; any = y < vt->h; }
            if (any) {
                memcpy(cells, vt->cells + (uint32_t)y * vt->w + lo, (size_t)(hi - lo) * sizeof(VtCell));
                if (vt->nglyph != nglyph) { memcpy(glyphs, vt->glyph, vt->nglyph * sizeof(uint32_t)); nglyph = vt->nglyph; }
            }
            cx = vt->cx; cy = vt->cy; cur_on = vt->cursor_on;
            m->seen_seq = vt->seq;
            vt_unlock(t);
        }
        if (any) {
            tx_at(m, lo, y + 1);
            uint32_t at = 0, n = hi - lo;
            while (at < n) {
                uint32_t done = 0;
                uint32_t len = vterm_render(cells + at, n - at, glyphs, nglyph, &pen, out, sizeof(out), &done);
                tx(m, out, len);
                if (!done) break;
                at += done;
            }
        }
        // Past the tab's screen (a window wider or taller than a tab keeps).
        if (full && (y >= vh || vw < m->W)) {
            if (y >= vh) tx_at(m, 0, y + 1);
            txs(m, "\033[0m\033[K");
            pen = VT_PEN_UNKNOWN;
        }
    }
    txs(m, "\033[0m");
    // The cursor where the tab has it, as the tab has it.
    tx_at(m, cx < m->W ? cx : m->W - 1, cy + 1);
    txs(m, cur_on && m->mode != MODE_HELP ? "\033[?25h" : "\033[?25l");
}

// The tab in front, scrolled back `back` lines: its history above what is left
// of its screen. Every row, each sent whole and cleared to its end.
static void draw_view(Mux *m) {
    Tab *t = m->tab[m->front];
    uint16_t rows = (uint16_t)(m->H - 1);
    uint16_t pen = VT_PEN_UNKNOWN;
    VtCell cells[TABS_MAX_W];
    uint32_t glyphs[VT_GLYPHS];
    uint8_t nglyph = 0;
    char out[TABS_TX];
    for (uint16_t y = 0; y < rows; y++) {
        int used = 0;
        {
            LockGuard g(&t->lock);
            VTerm *vt = vt_lock(t);
            if (!vt) return;
            uint16_t vw = vt->w;
            SbRing *r = sb_lock(t);
            uint32_t lines = r ? r->lines : 0;
            if (m->back > lines) m->back = lines;           // given back meanwhile
            m->vlines = lines;
            int32_t d = (int32_t)y - (int32_t)m->back;     // the screen's row, or above it
            if (y >= vt->h) used = 0;
            else if (d < 0) used = r ? sb_line(r, (uint32_t)(-d - 1), cells, vw) : 0;
            else {
                memcpy(cells, vt->cells + (uint32_t)d * vw, (size_t)vw * sizeof(VtCell));
                used = vw;
                while (used && cells[used - 1] == VT_BLANK) used--;
            }
            if (used < 0) used = 0;
            if (r) sb_unlock(t);
            if (vt->nglyph != nglyph) { memcpy(glyphs, vt->glyph, vt->nglyph * sizeof(uint32_t)); nglyph = vt->nglyph; }
            m->seen_seq = vt->seq;
            vt_unlock(t);
        }
        tx_at(m, 0, y + 1);
        uint32_t at = 0;
        while (at < (uint32_t)used) {
            uint32_t done = 0;
            uint32_t len = vterm_render(cells + at, (uint32_t)used - at, glyphs, nglyph, &pen, out, sizeof(out), &done);
            tx(m, out, len);
            if (!done) break;
            at += done;
        }
        txs(m, "\033[0m\033[K");
        pen = VT_PEN_UNKNOWN;
    }
    txs(m, "\033[?25l");             // no cursor in the past
    m->vdirty = false;
}

static uint32_t tab_seq(Tab *t);
static uint32_t tab_seq(Tab *t) {
    LockGuard g(&t->lock);
    VTerm *vt = vt_lock(t);
    uint32_t s = vt ? vt->seq : 0;
    if (vt) vt_unlock(t);
    return s;
}

static uint8_t tab_mouse(Tab *t, bool *alt = nullptr) {
    LockGuard g(&t->lock);
    VTerm *vt = vt_lock(t);
    uint8_t s = vt ? vt->mouse : 0;
    if (alt) *alt = vt && vt->alt;
    if (vt) vt_unlock(t);
    return s;
}

// --- scrolled back ---------------------------------------------------------------------------

static void view_end(Mux *m) {
    if (!m->view) return;
    m->view = m->vmode = false;
    m->back = 0;
    m->full = true;
    m->bar_dirty = true;
}

static void say(Mux *m, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

// Start looking back at the tab in front. False, saying why, when there is
// nothing to look at.
static bool view_begin(Mux *m, bool mode) {
    if (!m->n) return false;
    if (m->view) { m->vmode = m->vmode || mode; m->bar_dirty = true; return true; }
    uint32_t lines, total;
    sb_count(m->tab[m->front], &lines, &total);
    if (!lines) {
        if (!m->sb_max) say(m, "No history is kept: Tabs.Scrollback is 0.");
        else say(m, "Nothing has scrolled off this tab yet.");
        return false;
    }
    m->view = true;
    m->vmode = mode;
    m->back = 0;
    m->vlines = lines;
    m->vtotal = total;
    m->vdirty = true;
    m->bar_dirty = true;
    return true;
}

// Move the view (SBN_*), `times` times. Back at the live screen, the wheel's
// view ends; the scroll mode's stays until q.
static void view_move(Mux *m, int nav, int times) {
    if (!m->view && (nav != SBN_UP && nav != SBN_PAGE_UP && nav != SBN_TOP)) return;
    if (!m->view && !view_begin(m, false)) return;
    uint32_t lines, total;
    sb_count(m->tab[m->front], &lines, &total);
    uint32_t was = m->back;
    for (int i = 0; i < times; i++) m->back = sb_nav_apply(nav, m->back, lines, (uint16_t)(m->H - 1));
    m->vlines = lines;
    if (!m->back && !m->vmode) { view_end(m); return; }
    if (m->back != was) m->vdirty = true;
    m->bar_dirty = true;
}

// New output in the tab in front while it is scrolled back.
static void view_output(Mux *m) {
    Tab *t = m->tab[m->front];
    if (!m->vmode) {
        // Scrolled by the wheel: back to the live screen, as a terminal does.
        view_end(m);
        return;
    }
    // The scroll mode: stay on the same lines while new ones arrive below.
    uint32_t lines, total;
    sb_count(t, &lines, &total);
    m->back += total - m->vtotal;
    m->vtotal = total;
    if (m->back > lines) m->back = lines;
    m->vlines = lines;
    m->vdirty = true;
    m->bar_dirty = true;
}

// A key while scrolled back. True when it was the view's; false and the view
// ended when it is to be handled as usual (typed into the tab).
static bool view_key(Mux *m, const TabKeyOut &k) {
    if (k.act != TA_BYTES) return false;
    int nav = sb_nav_key(k.bytes, k.n, m->vmode);
    if (nav == SBN_OTHER) { view_end(m); return false; }
    if (nav == SBN_QUIT || (nav == SBN_BOTTOM && !m->vmode)) { view_end(m); return true; }
    view_move(m, nav, 1);
    return true;
}

static void frame(Mux *m) {
    uint32_t now = task_now_ms();
    if ((uint32_t)(now - m->last_frame) < TABS_FRAME_MS && !m->full) return;
    bool tab_changed = m->n && tab_seq(m->tab[m->front]) != m->seen_seq;
    if (m->view && tab_changed && m->mode != MODE_HELP) {
        view_output(m);
        tab_changed = false;
    }
    if (!m->full && !m->bar_dirty && !tab_changed && !m->vdirty) return;
    txs(m, "\033[?25l");
    if (m->full) txs(m, "\033[0m\033[2J");
    draw_bar(m);
    if (m->mode == MODE_HELP) {
        draw_help(m);
        tx_flush(m);
        if (m->n) m->seen_seq = tab_seq(m->tab[m->front]);    // drawn again when help closes
        m->full = false;
        m->last_frame = now;
        return;
    }
    if (m->view) {
        if (m->full || m->vdirty) draw_view(m);
    } else {
        draw_tab(m, m->full);
    }
    tx_flush(m);
    m->full = false;
    m->last_frame = now;
}

// --- tabs coming and going ---------------------------------------------------------------------

static void say(Mux *m, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(Mux *m, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(m->msg, sizeof(m->msg), fmt, ap);
    va_end(ap);
    m->msg_until = task_now_ms() + 4000;
    m->bar_dirty = true;
}

static void switch_to(Mux *m, uint8_t i) {
    if (i >= m->n) return;
    view_end(m);
    if (i != m->front) m->last = m->front;
    if (m->front < m->n) m->tab[m->front]->front = false;
    m->front = i;
    Tab *t = m->tab[i];
    // In front first, so its own task (perhaps on the other core) stops marking
    // it pageable; then back from the page files if it went, and the size the
    // window has now. (Its own task also brings it back before it echoes a key.)
    t->front = true;
    tab_unpage(t);
    tab_fit(m, t);
    t->activity = false;
    t->bell = false;
    m->follow = true;
    m->full = true;
    // The real terminal's mouse reporting follows what the tab in front asked
    // for: drags only when it wants them, the clicks always (for the bar).
    uint8_t mm = tab_mouse(t);
    if (m->mouse) txs(m, (mm & VT_MOUSE_DRAG) ? "\033[?1002h" : "\033[?1002l");
}

static bool tab_new(Mux *m) {
    if (m->n >= TABS_MAX) { say(m, "Eight tabs is the most at once."); return false; }
    uint16_t w, h;
    tab_size_for(m, &w, &h);
    uint32_t need = TASK_STACK_SHELL + vterm_bytes(w, h) + (uint32_t)sizeof(Tab) + 256;
    uint32_t free_now = heap_free();
    if (free_now < need + TABS_RESERVE || heap_largest() < TASK_STACK_SHELL + 64) {
        say(m, "No memory for another tab: it needs %lu KB; %lu KB is free, %u KB kept back.",
            (unsigned long)((need + 1023) / 1024), (unsigned long)(free_now / 1024), TABS_RESERVE / 1024);
        return false;
    }
    Tab *t = (Tab *)calloc(1, sizeof(Tab));
    if (!t) { say(m, "No memory for another tab."); return false; }
    t->mux = m;
    t->vt = heap_mh_alloc(vterm_bytes(w, h));
    if (!t->vt) { free(t); say(m, "No memory for another tab's screen (%lu KB).", (unsigned long)(vterm_bytes(w, h) / 1024)); return false; }
    VTerm *vt = vterm_init(heap_mh_lock(t->vt), w, h);
    vt->reply = tab_reply;
    vt->reply_ctx = t;
    vt->scrolloff = tab_scrolled;
    vt->scrolloff_ctx = t;
    heap_mh_unlock(t->vt);
    t->cols = w;
    t->rows = h;
    t->term.getkey = term_getkey;
    t->term.hangup = term_hangup;
    t->term.size = term_size;
    t->term.ctx = t;
    t->term.hist = &m->hist;
    snprintf(t->user, sizeof(t->user), "%s", session_user());
    t->hint = (m->created == 0);
    t->dom = intr_domain_new();
    char name[TASK_NAME_MAX];
    snprintf(name, sizeof(name), "tab%lu-%.9s", (unsigned long)(m->created + 1), t->user);
    int pid = t->dom ? task_spawn(name, "(tabs)", tab_shell, t, TASK_STACK_SHELL, AFFINITY_ANY) : -1;
    if (pid < 0) {
        if (t->dom) intr_domain_free(t->dom);
        heap_mh_free(t->vt);
        free(t);
        if (task_count() >= TASK_MAX)
            say(m, "No room for another tab: the board runs at most %d tasks and has %lu. Close a tab or a job.",
                TASK_MAX, (unsigned long)task_count());
        else
            say(m, "Could not start another tab: no %u KB block for its stack (heap fragmented).",
                TASK_STACK_SHELL / 1024);
        return false;
    }
    t->pid = pid;
    m->created++;
    {
        LockGuard g(&g_mux_lock);
        m->tab[m->n++] = t;
    }
    switch_to(m, (uint8_t)(m->n - 1));
    return true;
}

static void tab_close(Tab *t) {
    t->hangup = true;
    if (t->dom) intr_raise_in(t->dom);         // whatever it runs stops at its next yield
    if (t->pid) task_kill(t->pid);
}

// Its task has ended: give everything back.
static void tab_free(Tab *t) {
    if (t->pid) { out_capture_reclaim(t->pid); task_reap(t->pid); }
    if (t->dom) { sudo_grace_forget(t->dom); intr_domain_free(t->dom); }
    {
        LockGuard g(&t->lock);
        if (VTerm *vt = vt_lock(t)) { vterm_drop(vt); vt_unlock(t); }
        sb_resize(t, 0);
    }
    heap_mh_free(t->vt);
    free(t);
    swap_housekeep();              // its page files, if it was closed while they were out
}

static void reap(Mux *m) {
    for (uint8_t i = 0; i < m->n; ) {
        Tab *t = m->tab[i];
        if (!__atomic_load_n(&t->done, __ATOMIC_ACQUIRE)) { i++; continue; }
        const TaskInfo *ti = task_find(t->pid);
        if (ti && ti->state != TASK_DONE) { i++; continue; }   // on its way out
        bool was_front = i == m->front;
        {
            // Out of the list first, so memory running short no longer looks at it.
            LockGuard g(&g_mux_lock);
            for (uint8_t j = i; j + 1 < m->n; j++) m->tab[j] = m->tab[j + 1];
            m->n--;
        }
        tab_free(t);
        if (m->last > i) m->last--;
        if (m->front > i) m->front--;
        if (m->last >= m->n) m->last = 0;
        if (m->n && (was_front || m->front >= m->n)) {
            uint8_t to = was_front ? (i < m->n ? i : (uint8_t)(m->n - 1)) : m->front;
            m->front = 0xFF;
            switch_to(m, to);
        }
        m->bar_dirty = true;
    }
}

// --- keys ----------------------------------------------------------------------------------------

// Ctrl+C for a tab: an interrupt for the command running in it; at its prompt,
// the byte, which the line editor takes as "abandon this line".
static void ctrl_c(Tab *t) {
    if (t->running) intr_raise_in(t->dom);
    else in_put(t, "\x03", 1);
}

static void to_tab(Mux *m, const char *d, uint32_t n) {
    if (!m->n) return;
    Tab *t = m->tab[m->front];
    for (uint32_t i = 0; i < n; i++) {
        if (d[i] == 0x03) { ctrl_c(t); continue; }
        // The ring was checked for room before the key was read.
        in_put(t, d + i, 1);
    }
}

static void leave_now(Mux *m) {
    for (uint8_t i = 0; i < m->n; i++) tab_close(m->tab[i]);
    if (!m->leaving) m->leaving = task_now_ms() | 1;
}

static void act(Mux *m, const TabKeyOut &k) {
    // A question on the bar takes the next key.
    if (m->mode == MODE_HELP && k.act != TA_NONE && k.act != TA_SIZE && k.act != TA_KEEP) {
        m->mode = MODE_NORMAL;
        m->full = true;
        return;
    }
    if (m->mode == MODE_CLOSE || m->mode == MODE_LEAVE) {
        if (k.act != TA_BYTES) return;
        char c = k.bytes[0];
        if (c == 'y' || c == 'Y') {
            if (m->mode == MODE_CLOSE && m->n) tab_close(m->tab[m->front]);
            else leave_now(m);
        }
        m->mode = MODE_NORMAL;
        m->bar_dirty = true;
        return;
    }
    if (m->mode == MODE_RENAME) {
        if (k.act != TA_BYTES) return;
        for (uint8_t i = 0; i < k.n; i++) {
            int r = tabedit_key(m->edit, sizeof(m->edit), (uint8_t)k.bytes[i]);
            if (r == TE_DONE && m->n) {
                Tab *t = m->tab[m->front];
                snprintf(t->name, sizeof(t->name), "%s", m->edit);
                t->named = m->edit[0] != 0;       // an empty name goes back to the command's
            }
            if (r != TE_EDITING) { m->mode = MODE_NORMAL; break; }
        }
        m->bar_dirty = true;
        return;
    }
    if (m->armed_shown && k.act != TA_PREFIX && k.act != TA_KEEP) { m->armed_shown = false; m->bar_dirty = true; }
    if (m->view && view_key(m, k)) return;
    switch (k.act) {
        case TA_BYTES: to_tab(m, k.bytes, k.n); break;
        case TA_PREFIX: m->armed_shown = true; m->bar_dirty = true; break;
        case TA_NEW: tab_new(m); break;
        case TA_CLOSE:
            if (m->n && m->tab[m->front]->running) { m->mode = MODE_CLOSE; m->bar_dirty = true; }
            else if (m->n) tab_close(m->tab[m->front]);
            break;
        case TA_NEXT: if (m->n) switch_to(m, (uint8_t)((m->front + 1) % m->n)); break;
        case TA_PREV: if (m->n) switch_to(m, (uint8_t)((m->front + m->n - 1) % m->n)); break;
        case TA_GOTO:
            if (k.arg < m->n) switch_to(m, (uint8_t)k.arg);
            else say(m, "There is no tab %d.", k.arg + 1);
            break;
        case TA_LAST: switch_to(m, m->last); break;
        case TA_RENAME:
            if (m->n) {
                Tab *t = m->tab[m->front];
                snprintf(m->edit, sizeof(m->edit), "%s", t->named ? t->name : "");
                m->mode = MODE_RENAME;
                m->bar_dirty = true;
            }
            break;
        case TA_SCROLL_LEFT:  if (m->first) m->first--; m->follow = false; m->bar_dirty = true; break;
        case TA_SCROLL_RIGHT: if (m->first + 1 < m->n) m->first++; m->follow = false; m->bar_dirty = true; break;
        case TA_REDRAW: if (m->console) probe(m); m->full = true; break;
        case TA_HELP: m->mode = MODE_HELP; m->full = true; break;
        case TA_LEAVE: {
            bool busy = false;
            for (uint8_t i = 0; i < m->n; i++) busy = busy || m->tab[i]->running;
            if (busy || m->n > 1) { m->mode = MODE_LEAVE; m->bar_dirty = true; }
            else leave_now(m);
            break;
        }
        case TA_SIZE: if (m->console) resize(m, k.x, k.y); break;
        case TA_HISTORY:
            if (k.arg == TH_MODE || k.arg == TH_MODE_PAGE) {
                if (view_begin(m, true) && k.arg == TH_MODE_PAGE) view_move(m, SBN_PAGE_UP, 1);
            } else {
                view_move(m, k.arg == TH_PAGE_UP ? SBN_PAGE_UP : SBN_PAGE_DOWN, 1);
            }
            break;
        case TA_MOUSE: {
            // The wheel: SGR buttons 64 and 65, with Shift, Alt and Ctrl in 4, 8, 16.
            uint16_t wb = (uint16_t)(k.button & ~(4 | 8 | 16));
            bool wheel = wb == 64 || wb == 65;
            if (m->view && !wheel && !k.release) view_end(m);   // a click: back to the live screen
            if (k.y == 0) {
                // The bar's: a press picks a tab or scrolls; the wheel scrolls
                // the tabs, or the history while it is shown (the bar says so).
                if (k.release) break;
                if (wheel && m->view) { view_move(m, wb == 64 ? SBN_UP : SBN_DOWN, TABS_WHEEL); break; }
                if (k.button == 64) { act(m, TabKeyOut{TA_SCROLL_LEFT, 0, 0, 0, 0, false, 0, {0}}); break; }
                if (k.button == 65) { act(m, TabKeyOut{TA_SCROLL_RIGHT, 0, 0, 0, 0, false, 0, {0}}); break; }
                if ((k.button & 3) != 0 || k.x >= m->bar.width) break;
                int8_t h = m->bar.hit[k.x];
                if (h >= 0) switch_to(m, (uint8_t)h);
                else if (h == TABHIT_LEFT) act(m, TabKeyOut{TA_SCROLL_LEFT, 0, 0, 0, 0, false, 0, {0}});
                else if (h == TABHIT_RIGHT) act(m, TabKeyOut{TA_SCROLL_RIGHT, 0, 0, 0, 0, false, 0, {0}});
                break;
            }
            if (!m->n) break;
            // Below the bar: the tab's, if it asked for the mouse, a row up.
            Tab *t = m->tab[m->front];
            bool alt = false;
            uint8_t mm = tab_mouse(t, &alt);
            if (wheel && !(mm & (VT_MOUSE_CLICK | VT_MOUSE_DRAG))) {
                if (k.release) break;
                if (alt && !m->view) {
                    // A full-screen app that did not ask for the mouse: the wheel as
                    // arrow keys, as VTE does (and xterm with alternateScroll set).
                    const char *a = wb == 64 ? "\033[A" : "\033[B";
                    for (int i = 0; i < TABS_WHEEL; i++) in_put(t, a, 3);
                    break;
                }
                // The shell: back through the tab's history.
                view_move(m, wb == 64 ? SBN_UP : SBN_DOWN, TABS_WHEEL);
                break;
            }
            bool drag = (k.button & 32) != 0;
            if (!(mm & VT_MOUSE_CLICK) && !(mm & VT_MOUSE_DRAG)) break;
            if (drag && !(mm & VT_MOUSE_DRAG)) break;
            char b[32];
            uint32_t n = tabkeys_mouse_encode(k.button, k.x, (uint16_t)(k.y - 1), k.release, b, sizeof(b));
            if (n) in_put(t, b, n);
            break;
        }
        default: break;
    }
}

// --- the console's other output ----------------------------------------------------------------

// Called by the output layer, on any task and either core: never waits.
// DEVICE-UNCONFIRMED: a background job's lines landing in the front tab has not
// been watched on a board.
static void divert(void *ctx, const char *d, uint32_t n) {
    Mux *m = (Mux *)ctx;
    lock_hw_enter();
    uint32_t h = m->div_head;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t nh = (h + 1) % TABS_DIVERT;
        if (nh == m->div_tail) break;                 // full: the rest is dropped
        m->div[h] = d[i];
        h = nh;
    }
    m->div_head = h;
    lock_hw_exit();
}

// Into the tab in front, as if it had printed it.
static void divert_drain(Mux *m) {
    if (m->div_head == m->div_tail || !m->n) return;
    char b[128];
    for (;;) {
        uint32_t n = 0;
        lock_hw_enter();
        while (m->div_tail != m->div_head && n < sizeof(b)) {
            b[n++] = m->div[m->div_tail];
            m->div_tail = (m->div_tail + 1) % TABS_DIVERT;
        }
        lock_hw_exit();
        if (!n) break;
        tab_sink(m->tab[m->front], b, n);
    }
}

// --- the command -----------------------------------------------------------------------------------

static bool in_a_tab(void) {
    const TaskTerm *t = task_shell()->term;
    return t && t->getkey == term_getkey;
}

static int cmd_tabs(int argc, char **argv) {
    if (argc > 1) { help_usage("tabs"); return 1; }
    if (in_a_tab()) { out_err("Already in tabs: Ctrl+B c opens another tab."); return 1; }
    const TaskTerm *term = task_shell()->term;
    if (!out_to_screen() || (!term && task_self() != task_shell_pid())) {
        out_err("tabs needs a terminal: the console's prompt, or an SSH login with one (ssh -t).");
        return 1;
    }
    Mux *m = (Mux *)calloc(1, sizeof(Mux));
    if (!m) { out_err("Not enough memory for tabs (%u KB).", (unsigned)((sizeof(Mux) + 1023) / 1024)); return 1; }
    m->console = term == nullptr;
    m->term = term;
    m->W = 80; m->H = 24;
    m->follow = true;
    const char *pf = reg_get("Tabs.Prefix", "b");
    char pc = pf[0] >= 'A' && pf[0] <= 'Z' ? (char)(pf[0] + 32) : pf[0];
    m->prefix = (pc >= 'a' && pc <= 'z' && !pf[1]) ? (uint8_t)(pc - 'a' + 1) : 0x02;
    if (m->prefix == 0x03 || m->prefix == 0x08 || m->prefix == 0x09 || m->prefix == 0x0a ||
        m->prefix == 0x0d) m->prefix = 0x02;           // Ctrl+C, Backspace, Tab, Enter stay theirs
    m->mouse = strcmp(reg_get("Tabs.Mouse", "true"), "false") != 0;
    int32_t kb = reg_get_int("Tabs.Scrollback", SB_DEFAULT_KB);
    if (kb < 0) kb = 0;
    if (kb > SB_MAX_KB) kb = SB_MAX_KB;
    m->sb_max = (uint32_t)kb * 1024;
    tabkeys_init(&m->keys, m->prefix);
    widgets_choose(m);
    m->cpu_busy = task_busy_ms();
    m->cpu_at = task_now_ms();

    // The alternate screen, so what was on the terminal comes back afterwards.
    txs(m, "\033[?1049h\033[0m\033[2J");
    if (m->mouse) txs(m, "\033[?1000h\033[?1006h");
    tx_flush(m);

    // How big the window is.
    if (term) {
        uint16_t c = 0, r = 0;
        if (term->size && term->size(term->ctx, &c, &r) && c >= 20 && r >= 5) { m->W = c; m->H = r; }
    } else {
        probe(m);
        uint32_t until = task_now_ms() + 300;
        while ((int32_t)(until - task_now_ms()) > 0) {
            int c = intr_getkey();
            if (c < 0) { task_sleep_ms(2); continue; }
            TabKeyOut k;
            if (tabkeys_feed(&m->keys, (uint8_t)c, task_now_ms(), &k) && k.act == TA_SIZE) {
                if (k.x >= 20 && k.y >= 5) { m->W = k.x; m->H = k.y; }
                break;
            }
        }
        m->last_probe = task_now_ms();
        out_console_divert(divert, m);
    }

    mux_register(m, true);
    if (!tab_new(m)) {
        // Not even one: say why on the normal screen.
        mux_register(m, false);
        if (m->console) out_console_divert(nullptr, nullptr);
        txs(m, "\033[?1000l\033[?1002l\033[?1006l\033[0m\033[?25h\033[?1049l");
        tx_flush(m);
        out_err("%s", m->msg);
        free(m);
        return 1;
    }
    widgets_update(m);
    m->full = true;
    swap_helper(true);             // page-outs for callers short of stack (swap.h)

    for (;;) {
        bool busy = false;
        uint32_t now = task_now_ms();
        swap_helper_tick();        // at the top: no lock held here

        // Asked to stop (the login closing under it, or `kill`): close the tabs
        // and go, without waiting for anyone to answer anything.
        if (task_should_stop()) { leave_now(m); task_clear_stop(); }

        // A login's Ctrl+C arrives as this task's interrupt, not a byte: it is
        // the tab's, never ours.
        if (intr_pending()) {
            intr_clear();
            if (m->n && m->mode == MODE_NORMAL) { view_end(m); ctrl_c(m->tab[m->front]); }
        }

        // Keys, while the tab in front has room for them: a paste waits on the
        // wire rather than being dropped.
        //
        // None once leaving: every tab is closing, and a key read now went to one
        // of them and was lost. Left on the wire, it reaches the shell `tabs`
        // returns to. Seen as the soak's Enter vanishing while a tab took its
        // time to stop.
        for (int i = 0; i < 64 && !m->leaving; i++) {
            if (m->n && in_free(m->tab[m->front]) < TABKEY_BUF + 8) break;
            int c = intr_getkey();
            if (c < 0) break;
            busy = true;
            TabKeyOut k;
            if (tabkeys_feed(&m->keys, (uint8_t)c, task_now_ms(), &k)) act(m, k);
        }
        {
            TabKeyOut k;
            if (tabkeys_timeout(&m->keys, task_now_ms(), &k)) { act(m, k); busy = true; }
        }
        if (m->console) divert_drain(m);

        // The window's size.
        if (term) {
            uint16_t c = 0, r = 0;
            if (term->size && term->size(term->ctx, &c, &r)) resize(m, c, r);
        } else if ((uint32_t)(now - m->last_probe) >= TABS_PROBE_MS && m->mode == MODE_NORMAL) {
            probe(m);
        }

        reap(m);
        if (!m->n) break;
        // One would not stop. Measured from now, not from the top of this pass:
        // leaving is set during it, and the difference went negative and huge.
        if (m->leaving && (int32_t)(task_now_ms() - m->leaving) > 5000) break;

        if ((uint32_t)(now - m->last_widgets) >= 1000) widgets_update(m);
        if (m->msg[0] && (int32_t)(m->msg_until - now) <= 0) { m->msg[0] = 0; m->bar_dirty = true; }
        frame(m);

        // What the console's prompt does while waiting for a key, since it is
        // not waiting for one now: the memory of finished jobs, idle packages.
        if ((uint32_t)(now - m->last_house) >= 500) {
            if (m->console) {
                task_release_finished();
                apps_housekeep();
            }
            // Memory nearly gone: the history goes before anything is refused.
            // DEVICE-UNCONFIRMED: never seen to fire; the boards tested stayed
            // above TABS_LOW, and a shortage that refuses goes through make-room.
            if (heap_free() < TABS_LOW) tabs_give_back();
            m->last_house = now;
        }
        if (busy) task_yield();
        else task_sleep_ms(5);
    }

    // Back to the terminal as it was.
    swap_helper(false);
    mux_register(m, false);
    if (m->console) out_console_divert(nullptr, nullptr);
    txs(m, "\033[?1000l\033[?1002l\033[?1006l\033[0m\033[?25h\033[?1049l");
    tx_flush(m);
    intr_clear();
    if (m->n) {
        // A tab whose task would not stop in time. Its memory, and this, stay
        // where they are rather than being freed under a task still using them.
        log_addf(LOG_K_WARN, "tabs: %u tab(s) did not stop; their memory is kept", m->n);
        out_warn("%u tab(s) did not stop in time; their memory is kept until a restart.", m->n);
        return 1;
    }
    free(m);
    return 0;
}

void tabs_register(void) {
    static const Command c{"tabs", "Several shells in this terminal, with a bar of tabs",
                           cmd_tabs, nullptr};
    cmd_register(&c);
    apps_set_room_hook(tabs_give_back);
}
