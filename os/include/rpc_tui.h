// rpc_tui.h: widgets for a package's full-screen app, on top of the fw_tui_* calls.
//
// fw_tui_* gives a package text, boxes, fills and events. Every app then writes
// the same things on top of them, a little differently each time: a list that
// keeps its selection on screen, a line of text to type into, a "are you sure"
// box, a progress bar, the line of key hints along the bottom. This is those,
// written once.
//
// Header only. Include it in one .cpp of a package and nothing else changes:
// there is no new firmware call, so it works on every firmware with the TUI
// (API 1.13 and later), and only the widgets a package uses take any space in it.
//
// Widgets are drawn every frame from a rectangle the app passes in, rather than
// remembering where they were put. So when the window changes size (FW_EV_RESIZE,
// or Ctrl+L on a serial line) an app only works out its rectangles again; nothing
// has to be told. A widget's state (a list's selection, an input's text) is a
// small struct the app owns.
//
// Event handlers return what happened:
//   RT_NONE     the event was not for this widget
//   RT_USED     it was, and nothing else needs doing (the selection moved, a key typed)
//   RT_CHOSEN   Enter, or a click on what was already selected
//   RT_CANCEL   Escape
//
// The dialogs (rt_menu, rt_confirm, rt_message, rt_prompt) run their own small
// event loop and return when answered. The app draws its own screen again
// afterwards, as it does every frame.
//
// A sketch:
//
//   RtList list; rt_list_init(&list, n);
//   for (;;) {
//       int w, h; fw_tui_size(&w, &h);
//       RtRect body = {0, 1, w, h - 2};
//       rt_list_draw(&list, body, label_of, ctx);
//       rt_hints(h - 1, w, "Enter open  d delete  q quit");
//       fw_tui_present();
//       FwTuiEvent e;
//       if (!fw_tui_poll(&e)) { fw_task_sleep_ms(15); continue; }
//       if (rt_list_event(&list, body, &e) == RT_CHOSEN) open(list.sel);
//       else if (e.kind == 1 && e.key == 'd' && rt_confirm("Delete", "Delete it?")) ...
//   }
#ifndef RPC_TUI_H
#define RPC_TUI_H

#include "rpc_app.h"
#include <stdio.h>
#include <string.h>

enum { RT_NONE = 0, RT_USED = 1, RT_CHOSEN = 2, RT_CANCEL = 3 };

#define RT_EV_KEY   1
#define RT_EV_MOUSE 2

typedef struct { int x, y, w, h; } RtRect;

// --- drawing helpers ---------------------------------------------------------------

// Text cut to `w` columns (ASCII; a UTF-8 character counts once per byte, so keep
// labels plain or leave room).
static inline void rt_text(int x, int y, int w, const char *s, unsigned char attr, unsigned char fg) {
    if (w <= 0 || !s) return;
    char buf[161];
    int n = (int)strlen(s);
    if (n > w) n = w;
    if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
    memcpy(buf, s, (size_t)n);
    buf[n] = 0;
    fw_tui_text(x, y, buf, attr, fg);
}

// The rectangle `w` by `h` in the middle of the screen, made to fit.
static inline RtRect rt_center(int w, int h) {
    int sw = 0, sh = 0;
    fw_tui_size(&sw, &sh);
    if (w > sw) w = sw;
    if (h > sh) h = sh;
    RtRect r = {(sw - w) / 2, (sh - h) / 2, w, h};
    return r;
}

static inline int rt_inside(RtRect r, int x, int y) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

// The bar of key hints along a row, in reverse video.
static inline void rt_hints(int y, int w, const char *hints) {
    fw_tui_fill(0, y, w, 1, ' ', FW_ATTR_REVERSE, 0);
    rt_text(1, y, w - 2, hints, FW_ATTR_REVERSE, 0);
}

// A progress bar `w` wide: [#####.....]  42%  label
static inline void rt_progress(int x, int y, int w, unsigned long done, unsigned long total, const char *label) {
    if (w < 8) return;
    int pct = total ? (int)((done > total ? total : done) * 100 / total) : 0;
    char tail[48];
    snprintf(tail, sizeof(tail), " %3d%%%s%s", pct, label && label[0] ? "  " : "", label ? label : "");
    int tl = (int)strlen(tail);
    int bar = w - 2 - tl;
    if (bar < 4) { bar = w - 2; tl = 0; }
    int fill = bar * pct / 100;
    fw_tui_text(x, y, "[", FW_ATTR_NORMAL, 0);
    if (fill) fw_tui_fill(x + 1, y, fill, 1, '#', FW_ATTR_BOLD, 2);
    if (bar - fill) fw_tui_fill(x + 1 + fill, y, bar - fill, 1, '.', FW_ATTR_DIM, 0);
    fw_tui_text(x + 1 + bar, y, "]", FW_ATTR_NORMAL, 0);
    if (tl) rt_text(x + 2 + bar, y, w - 2 - bar, tail, FW_ATTR_NORMAL, 0);
}

// --- list --------------------------------------------------------------------------
//
// It holds no items: the app answers "what is item i called" through `label`, so a
// five-row menu and a 4000-line file use the same widget without either copying.

typedef struct { int count, sel, top; } RtList;
typedef void (*RtLabel)(void *ctx, int index, char *out, unsigned cap);

static inline void rt_list_init(RtList *l, int count) { l->count = count; l->sel = 0; l->top = 0; }

// Keep the selection inside the list and on screen, `rows` tall.
static inline void rt_list_clamp(RtList *l, int rows) {
    if (rows < 1) rows = 1;
    if (l->count <= 0) { l->sel = 0; l->top = 0; return; }
    if (l->sel >= l->count) l->sel = l->count - 1;
    if (l->sel < 0) l->sel = 0;
    if (l->sel < l->top) l->top = l->sel;
    if (l->sel >= l->top + rows) l->top = l->sel - rows + 1;
    int max_top = l->count - rows;
    if (max_top < 0) max_top = 0;
    if (l->top > max_top) l->top = max_top;
    if (l->top < 0) l->top = 0;
}

static inline void rt_list_draw(RtList *l, RtRect r, RtLabel label, void *ctx) {
    if (r.w <= 0 || r.h <= 0) return;
    rt_list_clamp(l, r.h);
    int bar = l->count > r.h;            // a scrollbar in the last column
    int tw = r.w - (bar ? 1 : 0);
    char line[161];
    for (int row = 0; row < r.h; row++) {
        int i = l->top + row;
        unsigned char attr = i == l->sel ? FW_ATTR_REVERSE : FW_ATTR_NORMAL;
        fw_tui_fill(r.x, r.y + row, tw, 1, ' ', i < l->count ? attr : FW_ATTR_NORMAL, 0);
        if (i < l->count && label) {
            line[0] = 0;
            label(ctx, i, line, sizeof(line));
            rt_text(r.x + 1, r.y + row, tw - 1, line, attr, 0);
        }
    }
    if (bar) {
        int len = r.h * r.h / l->count;
        if (len < 1) len = 1;
        int span = l->count - r.h;
        int at = span ? (r.h - len) * l->top / span : 0;
        for (int row = 0; row < r.h; row++)
            fw_tui_text(r.x + r.w - 1, r.y + row, row >= at && row < at + len ? "#" : "|", FW_ATTR_DIM, 0);
    }
}

static inline int rt_list_event(RtList *l, RtRect r, const FwTuiEvent *e) {
    if (l->count <= 0) return e->kind == RT_EV_KEY && e->key == FW_KEY_ESC ? RT_CANCEL : RT_NONE;
    int page = r.h > 1 ? r.h - 1 : 1;
    if (e->kind == RT_EV_KEY) {
        switch (e->key) {
        case FW_KEY_UP:   l->sel--; break;
        case FW_KEY_DOWN: l->sel++; break;
        case FW_KEY_PGUP: l->sel -= page; break;
        case FW_KEY_PGDN: l->sel += page; break;
        case FW_KEY_HOME: l->sel = 0; break;
        case FW_KEY_END:  l->sel = l->count - 1; break;
        case '\r': case '\n': return RT_CHOSEN;
        case FW_KEY_ESC: return RT_CANCEL;
        default: return RT_NONE;
        }
        rt_list_clamp(l, r.h);
        return RT_USED;
    }
    if (e->kind == RT_EV_MOUSE) {
        if (e->mouse == 3 || e->mouse == 4) {          // the wheel scrolls; the selection follows into view
            if (!rt_inside(r, e->x, e->y)) return RT_NONE;
            l->sel += e->mouse == 3 ? -3 : 3;
            rt_list_clamp(l, r.h);
            return RT_USED;
        }
        if (e->mouse != 0 || !rt_inside(r, e->x, e->y)) return RT_NONE;
        int i = l->top + (e->y - r.y);
        if (i >= l->count) return RT_USED;
        if (i == l->sel) return RT_CHOSEN;           // a click on the selected row opens it
        l->sel = i;
        return RT_USED;
    }
    return RT_NONE;
}

// --- one line of text to type into ------------------------------------------------

typedef struct {
    char    *buf;
    unsigned cap;   // including the terminating zero
    unsigned len, cur, off;
} RtInput;

static inline void rt_input_init(RtInput *in, char *buf, unsigned cap) {
    in->buf = buf; in->cap = cap;
    if (cap) buf[cap - 1] = 0;
    in->len = cap ? (unsigned)strlen(buf) : 0;
    in->cur = in->len; in->off = 0;
}

// `secret` draws dots instead of the text.
static inline void rt_input_draw(RtInput *in, int x, int y, int w, int focused, int secret) {
    if (w < 2) return;
    if (in->cur < in->off) in->off = in->cur;
    if (in->cur >= in->off + (unsigned)w) in->off = in->cur - (unsigned)w + 1;
    fw_tui_fill(x, y, w, 1, '_', FW_ATTR_DIM, 0);
    char vis[161];
    unsigned n = in->len > in->off ? in->len - in->off : 0;
    if (n > (unsigned)w) n = (unsigned)w;
    if (n > sizeof(vis) - 1) n = sizeof(vis) - 1;
    for (unsigned i = 0; i < n; i++) vis[i] = secret ? '*' : in->buf[in->off + i];
    vis[n] = 0;
    if (n) fw_tui_text(x, y, vis, FW_ATTR_NORMAL, 0);
    if (focused) {
        char c[2] = {in->cur < in->len ? (secret ? '*' : in->buf[in->cur]) : ' ', 0};
        fw_tui_text(x + (int)(in->cur - in->off), y, c, FW_ATTR_REVERSE, 0);
    }
}

static inline int rt_input_event(RtInput *in, const FwTuiEvent *e) {
    if (e->kind != RT_EV_KEY) return RT_NONE;
    int k = e->key;
    if (k == '\r' || k == '\n') return RT_CHOSEN;
    if (k == FW_KEY_ESC) return RT_CANCEL;
    if (k == FW_KEY_LEFT)  { if (in->cur) in->cur--; return RT_USED; }
    if (k == FW_KEY_RIGHT) { if (in->cur < in->len) in->cur++; return RT_USED; }
    if (k == FW_KEY_HOME || k == 1)  { in->cur = 0; return RT_USED; }          // Ctrl+A too
    if (k == FW_KEY_END  || k == 5)  { in->cur = in->len; return RT_USED; }    // Ctrl+E too
    if (k == 8 || k == 127) {                                                  // backspace
        if (!in->cur) return RT_USED;
        memmove(in->buf + in->cur - 1, in->buf + in->cur, in->len - in->cur + 1);
        in->cur--; in->len--;
        return RT_USED;
    }
    if (k == FW_KEY_DELETE) {
        if (in->cur == in->len) return RT_USED;
        memmove(in->buf + in->cur, in->buf + in->cur + 1, in->len - in->cur);
        in->len--;
        return RT_USED;
    }
    if (k == 21) { in->buf[0] = 0; in->len = in->cur = in->off = 0; return RT_USED; }   // Ctrl+U clears
    if (k >= 32 && k < 127) {
        if (in->len + 1 >= in->cap) return RT_USED;         // full: the key is taken, nothing added
        memmove(in->buf + in->cur + 1, in->buf + in->cur, in->len - in->cur + 1);
        in->buf[in->cur++] = (char)k;
        in->len++;
        return RT_USED;
    }
    return RT_NONE;
}

// --- dialogs -----------------------------------------------------------------------
//
// Each runs until it is answered. A resize while one is open moves it back to the
// middle; whatever the app had on screen is left as it was behind the box.

// Asked to stop (Ctrl+C, `kill`, or the SSH connection the app was drawn on has
// gone) while a dialog is open: it is answered as Esc, which every dialog takes
// as "cancel". Waiting for a key that can no longer come kept a full-screen app
// running on a dead session for good, using a sixth of a core.
static inline int rt__wait(FwTuiEvent *e) {
    while (!fw_tui_poll(e)) {
        if (fw_task_should_stop()) {
            e->kind = RT_EV_KEY;
            e->key = FW_KEY_ESC;
            return 1;
        }
        fw_task_sleep_ms(15);
    }
    return 1;
}

// Words of `text` wrapped to `w`, drawn from (x, y); returns the lines used. With
// draw 0 it only counts, so a dialog can size itself first.
static inline int rt__wrap(const char *text, int x, int y, int w, int maxl, int draw) {
    int lines = 0;
    const char *p = text ? text : "";
    while (*p && lines < maxl) {
        int n = 0, cut = 0;
        while (p[n] && p[n] != '\n' && n < w) { if (p[n] == ' ') cut = n; n++; }
        if (p[n] && p[n] != '\n' && n == w && cut > 0) n = cut;  // break at the last space
        if (draw) {
            char line[161];
            int k = n < (int)sizeof(line) - 1 ? n : (int)sizeof(line) - 1;
            memcpy(line, p, (size_t)k); line[k] = 0;
            fw_tui_text(x, y + lines, line, FW_ATTR_NORMAL, 0);
        }
        lines++;
        p += n;
        while (*p == ' ') p++;
        if (*p == '\n') p++;
    }
    return lines;
}

// Buttons along the bottom of a box. Returns the one clicked, or -1.
static inline int rt__buttons(RtRect r, const char *const *names, int n, int focus, const FwTuiEvent *e) {
    int total = 0;
    for (int i = 0; i < n; i++) total += (int)strlen(names[i]) + 4 + (i ? 2 : 0);
    int x = r.x + (r.w - total) / 2, y = r.y + r.h - 2, hit = -1;
    for (int i = 0; i < n; i++) {
        if (i) x += 2;
        int bw = (int)strlen(names[i]) + 4;
        if (!e) {
            char b[40];
            snprintf(b, sizeof(b), "[ %s ]", names[i]);
            fw_tui_text(x, y, b, i == focus ? FW_ATTR_REVERSE : FW_ATTR_NORMAL, 0);
        } else if (e->kind == RT_EV_MOUSE && e->mouse == 0 && e->y == y && e->x >= x && e->x < x + bw) {
            hit = i;
        }
        x += bw;
    }
    return hit;
}

static inline RtRect rt__box(const char *title, int body_w, int body_h) {
    RtRect r = rt_center(body_w + 4, body_h + 4);
    fw_tui_fill(r.x, r.y, r.w, r.h, ' ', FW_ATTR_NORMAL, 0);
    fw_tui_box(r.x, r.y, r.w, r.h, title, FW_ATTR_BOLD, 6);
    return r;
}

static inline int rt__text_width(const char *text, int max) {
    int best = 0, run = 0;
    for (const char *p = text ? text : ""; ; p++) {
        if (!*p || *p == '\n') { if (run > best) best = run; run = 0; if (!*p) break; }
        else run++;
    }
    return best < max ? best : max;
}

// One button, OK.
static inline void rt_message(const char *title, const char *text) {
    static const char *const ok[] = {"OK"};
    for (;;) {
        int sw, sh; fw_tui_size(&sw, &sh);
        int bw = rt__text_width(text, sw - 8);
        if (bw < 20) bw = 20;
        int lines = rt__wrap(text, 0, 0, bw, sh - 6, 0);
        RtRect r = rt__box(title, bw, lines + 2);
        rt__wrap(text, r.x + 2, r.y + 2, bw, lines, 1);
        rt__buttons(r, ok, 1, 0, 0);
        fw_tui_present();
        FwTuiEvent e; rt__wait(&e);
        if (e.kind == RT_EV_KEY && (e.key == '\r' || e.key == '\n' || e.key == FW_KEY_ESC || e.key == ' ')) return;
        if (rt__buttons(r, ok, 1, 0, &e) == 0) return;
    }
}

// Yes or No: 1 or 0. Escape is No; y and n answer at once; Tab and the arrows move.
static inline int rt_confirm(const char *title, const char *text) {
    static const char *const yn[] = {"Yes", "No"};
    int focus = 1;                                   // No first: the safe answer is the easy one
    for (;;) {
        int sw, sh; fw_tui_size(&sw, &sh);
        int bw = rt__text_width(text, sw - 8);
        if (bw < 24) bw = 24;
        int lines = rt__wrap(text, 0, 0, bw, sh - 6, 0);
        RtRect r = rt__box(title, bw, lines + 2);
        rt__wrap(text, r.x + 2, r.y + 2, bw, lines, 1);
        rt__buttons(r, yn, 2, focus, 0);
        fw_tui_present();
        FwTuiEvent e; rt__wait(&e);
        if (e.kind == RT_EV_KEY) {
            if (e.key == 'y' || e.key == 'Y') return 1;
            if (e.key == 'n' || e.key == 'N' || e.key == FW_KEY_ESC) return 0;
            if (e.key == '\t' || e.key == FW_KEY_LEFT || e.key == FW_KEY_RIGHT) focus = !focus;
            if (e.key == '\r' || e.key == '\n') return focus == 0;
        }
        int hit = rt__buttons(r, yn, 2, focus, &e);
        if (hit >= 0) return hit == 0;
    }
}

// Pick one of `n` items: its index, or -1 for Escape.
static inline void rt__menu_label(void *ctx, int i, char *out, unsigned cap) {
    snprintf(out, cap, "%s", ((const char *const *)ctx)[i]);
}
static inline int rt_menu(const char *title, const char *const *items, int n, int sel) {
    RtList l; rt_list_init(&l, n); l.sel = sel;
    for (;;) {
        int sw, sh; fw_tui_size(&sw, &sh);
        int bw = (int)strlen(title ? title : "") + 4;
        for (int i = 0; i < n; i++) { int k = (int)strlen(items[i]) + 2; if (k > bw) bw = k; }
        if (bw > sw - 6) bw = sw - 6;
        int rows = n < sh - 6 ? n : sh - 6;
        if (rows < 1) rows = 1;
        RtRect box = rt__box(title, bw, rows);
        RtRect body = {box.x + 2, box.y + 2, bw, rows};
        rt_list_draw(&l, body, rt__menu_label, (void *)items);
        fw_tui_present();
        FwTuiEvent e; rt__wait(&e);
        int r = rt_list_event(&l, body, &e);
        if (r == RT_CHOSEN) return l.sel;
        if (r == RT_CANCEL) return -1;
        if (e.kind == RT_EV_MOUSE && e.mouse == 0 && !rt_inside(box, e.x, e.y)) return -1;   // a click outside closes it
    }
}

// A line of text: 1 with `buf` filled in, 0 when cancelled (buf is left as it was).
// Whatever is in `buf` to begin with is offered as the answer.
static inline int rt_prompt(const char *title, const char *label, char *buf, unsigned cap, int secret) {
    char work[161];
    unsigned wc = cap < sizeof(work) ? cap : (unsigned)sizeof(work);
    snprintf(work, wc, "%s", buf ? buf : "");
    RtInput in; rt_input_init(&in, work, wc);
    for (;;) {
        int sw, sh; fw_tui_size(&sw, &sh);
        int bw = sw - 8 < 50 ? sw - 8 : 50;
        if (bw < 10) bw = 10;
        RtRect r = rt__box(title, bw, 3);
        rt_text(r.x + 2, r.y + 1, bw, label, FW_ATTR_NORMAL, 0);
        rt_input_draw(&in, r.x + 2, r.y + 2, bw, 1, secret);
        rt_text(r.x + 2, r.y + 3, bw, "Enter to accept, Esc to cancel", FW_ATTR_DIM, 0);
        fw_tui_present();
        FwTuiEvent e; rt__wait(&e);
        int k = rt_input_event(&in, &e);
        if (k == RT_CHOSEN) { snprintf(buf, cap, "%s", work); return 1; }
        if (k == RT_CANCEL) return 0;
    }
}

#endif  // RPC_TUI_H
