#include "vterm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { ST_GROUND = 0, ST_ESC, ST_CSI, ST_STR, ST_STR_ESC, ST_SKIP1 };


uint32_t vterm_bytes(uint16_t w, uint16_t h) {
    return (uint32_t)(sizeof(VTerm) + (size_t)w * h * sizeof(VtCell) + (size_t)h * 2 * sizeof(uint16_t));
}

void vterm_rebind(VTerm *vt) {
    uint8_t *p = (uint8_t *)vt + sizeof(VTerm);
    vt->cells = (VtCell *)p;
    p += (size_t)vt->w * vt->h * sizeof(VtCell);
    vt->dlo = (uint16_t *)p;
    vt->dhi = vt->dlo + vt->h;
}

static void mark(VTerm *vt, uint16_t y, uint16_t x0, uint16_t x1) {
    if (y >= vt->h || x0 >= x1) return;
    if (x1 > vt->w) x1 = vt->w;
    if (vt->dlo[y] == 0xFFFF || x0 < vt->dlo[y]) vt->dlo[y] = x0;
    if (vt->dlo[y] != 0xFFFF && x1 > vt->dhi[y]) vt->dhi[y] = x1;
    vt->seq++;
}
static void mark_rows(VTerm *vt, uint16_t y0, uint16_t y1) {     // inclusive
    for (uint16_t y = y0; y <= y1 && y < vt->h; y++) mark(vt, y, 0, vt->w);
}

void vterm_touch_all(VTerm *vt) { if (vt->h) mark_rows(vt, 0, (uint16_t)(vt->h - 1)); }

static void clear_cells(VtCell *c, uint32_t n) { for (uint32_t i = 0; i < n; i++) c[i] = VT_BLANK; }

static void reset_state(VTerm *vt) {
    vt->cx = vt->cy = 0;
    vt->wrap_pending = false;
    vt->fg = vt->at = 0;
    vt->sx = vt->sy = 0;
    vt->sfg = vt->sat = 0;
    vt->top = 0;
    vt->bot = (uint16_t)(vt->h - 1);
    vt->cursor_on = true;
    vt->mouse = 0;
    vt->st = 0;
    vt->u8need = 0;
}

VTerm *vterm_init(void *mem, uint16_t w, uint16_t h) {
    if (!mem || w < 1 || h < 1) return nullptr;
    VTerm *vt = (VTerm *)mem;
    memset(vt, 0, sizeof(*vt));
    vt->w = w; vt->h = h;
    vterm_rebind(vt);
    clear_cells(vt->cells, (uint32_t)w * h);
    for (uint16_t y = 0; y < h; y++) { vt->dlo[y] = 0xFFFF; vt->dhi[y] = 0; }
    reset_state(vt);
    return vt;
}

VTerm *vterm_new(uint16_t w, uint16_t h) {
    if (w < 1 || h < 1) return nullptr;
    return vterm_init(malloc(vterm_bytes(w, h)), w, h);
}

void vterm_free(VTerm *vt) {
    if (!vt) return;
    vterm_drop(vt);
    free(vt);
}

void vterm_drop(VTerm *vt) {
    free(vt->alt_save);
    vt->alt_save = nullptr;
}

VTerm *vterm_copy(void *mem, VTerm *old, uint16_t w, uint16_t h) {
    if (!mem || !old || w < 1 || h < 1) return nullptr;
    VTerm *vt = (VTerm *)mem;
    *vt = *old;                       // the pen, the parser, the glyphs, the modes
    vt->w = w; vt->h = h;
    vterm_rebind(vt);
    clear_cells(vt->cells, (uint32_t)w * h);
    // Keep the cursor's row on screen: a shell shrunk from the bottom keeps its
    // prompt, and loses the oldest lines instead.
    uint16_t shift = old->cy >= h ? (uint16_t)(old->cy - h + 1) : 0;
    // The rows cut off the top go to the history, as if they had scrolled off.
    if (old->scrolloff && !old->alt)
        for (uint16_t y = 0; y < shift && y < old->h; y++)
            old->scrolloff(old->scrolloff_ctx, old->cells + (uint32_t)y * old->w, old->w);
    for (uint16_t y = 0; y < h && y + shift < old->h; y++) {
        uint16_t n = w < old->w ? w : old->w;
        memcpy(vt->cells + (uint32_t)y * w, old->cells + (uint32_t)(y + shift) * old->w, n * sizeof(VtCell));
    }
    vt->cy = (uint16_t)(old->cy - shift);
    if (vt->cx >= w) vt->cx = (uint16_t)(w - 1);
    if (vt->sx >= w) vt->sx = (uint16_t)(w - 1);
    if (vt->sy >= h) vt->sy = (uint16_t)(h - 1);
    vt->wrap_pending = false;
    vt->top = 0;
    vt->bot = (uint16_t)(h - 1);
    // The saved main screen was the old size. Rather than fit it, let it go: the
    // shell behind a full-screen app comes back cleared after a resize.
    vt->alt_save = nullptr;
    vterm_drop(old);
    for (uint16_t y = 0; y < h; y++) { vt->dlo[y] = 0xFFFF; vt->dhi[y] = 0; }
    vterm_touch_all(vt);
    return vt;
}

VTerm *vterm_resize(VTerm *old, uint16_t w, uint16_t h) {
    if (!old || w < 1 || h < 1) return nullptr;
    if (w == old->w && h == old->h) return old;
    void *mem = malloc(vterm_bytes(w, h));
    if (!mem) return nullptr;
    VTerm *vt = vterm_copy(mem, old, w, h);
    free(old);
    return vt;
}

VtCell vterm_at(const VTerm *vt, int x, int y) {
    if (x < 0 || y < 0 || x >= vt->w || y >= vt->h) return VT_BLANK;
    return vt->cells[(uint32_t)y * vt->w + x];
}

bool vterm_take_dirty(VTerm *vt, uint16_t y, uint16_t *lo, uint16_t *hi) {
    if (y >= vt->h || vt->dlo[y] == 0xFFFF) return false;
    *lo = vt->dlo[y];
    *hi = vt->dhi[y];
    vt->dlo[y] = 0xFFFF;
    vt->dhi[y] = 0;
    return true;
}

// --- the grid operations -------------------------------------------------------------

static VtCell *row(VTerm *vt, uint16_t y) { return vt->cells + (uint32_t)y * vt->w; }

static void scroll_up(VTerm *vt, uint16_t top, uint16_t bot, uint16_t n) {
    if (top > bot || bot >= vt->h) return;
    uint16_t span = (uint16_t)(bot - top + 1);
    if (n > span) n = span;
    if (n < span)
        memmove(row(vt, top), row(vt, (uint16_t)(top + n)), (size_t)(span - n) * vt->w * sizeof(VtCell));
    clear_cells(row(vt, (uint16_t)(bot - n + 1)), (uint32_t)n * vt->w);
    mark_rows(vt, top, bot);
}

static void scroll_down(VTerm *vt, uint16_t top, uint16_t bot, uint16_t n) {
    if (top > bot || bot >= vt->h) return;
    uint16_t span = (uint16_t)(bot - top + 1);
    if (n > span) n = span;
    if (n < span)
        memmove(row(vt, (uint16_t)(top + n)), row(vt, top), (size_t)(span - n) * vt->w * sizeof(VtCell));
    clear_cells(row(vt, top), (uint32_t)n * vt->w);
    mark_rows(vt, top, bot);
}

// The top n rows are about to scroll off: hand them to whoever keeps history.
// Only the main screen with the region at the top, as xterm saves lines.
static void scroll_off(VTerm *vt, uint16_t n) {
    if (!vt->scrolloff || vt->alt || vt->top != 0) return;
    uint16_t span = (uint16_t)(vt->bot - vt->top + 1);
    if (n > span) n = span;
    for (uint16_t y = 0; y < n; y++) vt->scrolloff(vt->scrolloff_ctx, row(vt, y), vt->w);
}

// Down a line, scrolling the region when at its bottom.
static void line_feed(VTerm *vt) {
    vt->wrap_pending = false;
    if (vt->cy == vt->bot) { scroll_off(vt, 1); scroll_up(vt, vt->top, vt->bot, 1); }
    else if (vt->cy + 1 < vt->h) vt->cy++;
}

static void reverse_index(VTerm *vt) {
    vt->wrap_pending = false;
    if (vt->cy == vt->top) scroll_down(vt, vt->top, vt->bot, 1);
    else if (vt->cy) vt->cy--;
}

static void erase(VTerm *vt, uint16_t y, uint16_t x0, uint16_t x1) {
    if (y >= vt->h) return;
    if (x1 > vt->w) x1 = vt->w;
    if (x0 >= x1) return;
    clear_cells(row(vt, y) + x0, (uint32_t)(x1 - x0));
    mark(vt, y, x0, x1);
}

static void put(VTerm *vt, uint8_t ch) {
    if (vt->wrap_pending) {
        // Wrap only when another character comes: a line exactly as wide as the
        // screen followed by a newline must not leave a blank line between.
        vt->cx = 0;
        line_feed(vt);
    }
    row(vt, vt->cy)[vt->cx] = VT_CELL(ch, vt->fg, vt->at);
    mark(vt, vt->cy, vt->cx, (uint16_t)(vt->cx + 1));
    if (vt->cx + 1 >= vt->w) vt->wrap_pending = true;
    else vt->cx++;
}

static uint8_t intern(VTerm *vt, uint32_t cp) {
    for (uint8_t i = 0; i < vt->nglyph; i++)
        if (vt->glyph[i] == cp) return (uint8_t)(0x80 + i);
    if (vt->nglyph >= VT_GLYPHS) return '?';
    vt->glyph[vt->nglyph] = cp;
    return (uint8_t)(0x80 + vt->nglyph++);
}

static void move_to(VTerm *vt, int x, int y) {
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= vt->w) x = vt->w - 1;
    if (y >= vt->h) y = vt->h - 1;
    vt->cx = (uint16_t)x;
    vt->cy = (uint16_t)y;
    vt->wrap_pending = false;
}

static void alt_screen(VTerm *vt, bool on, bool keep_cursor) {
    if (on == vt->alt) return;
    uint32_t n = (uint32_t)vt->w * vt->h;
    if (on) {
        if (keep_cursor) { vt->alt_cx = vt->cx; vt->alt_cy = vt->cy; }
        // The main screen is kept only while the app runs, and only when there is
        // room for it: without, the shell comes back to a cleared screen, which is
        // a lesser thing than a refused app.
        vt->alt_save = (VtCell *)malloc(n * sizeof(VtCell));
        if (vt->alt_save) memcpy(vt->alt_save, vt->cells, n * sizeof(VtCell));
        clear_cells(vt->cells, n);
    } else {
        if (vt->alt_save) {
            memcpy(vt->cells, vt->alt_save, n * sizeof(VtCell));
            free(vt->alt_save);
            vt->alt_save = nullptr;
        } else {
            clear_cells(vt->cells, n);
        }
        if (keep_cursor) move_to(vt, vt->alt_cx, vt->alt_cy);
    }
    vt->alt = on;
    vt->top = 0;
    vt->bot = (uint16_t)(vt->h - 1);
    vterm_touch_all(vt);
}

// SGR 30-37 / 90-97 to the 4-bit colour a cell keeps.
static uint8_t colour_from_sgr(unsigned p) {
    if (p >= 31 && p <= 37) return (uint8_t)(p - 30);
    if (p == 30 || p == 90) return 8;
    if (p >= 91 && p <= 97) return (uint8_t)(p - 82);
    return 0;
}

static void sgr(VTerm *vt) {
    if (vt->np == 0) { vt->fg = 0; vt->at = 0; return; }
    for (uint8_t i = 0; i < vt->np; i++) {
        unsigned p = vt->par[i];
        switch (p) {
            case 0:  vt->fg = 0; vt->at = 0; break;
            case 1:  vt->at |= VT_BOLD; break;
            case 2:  vt->at |= VT_DIM; break;
            case 4:  vt->at |= VT_UNDER; break;
            case 7:  vt->at |= VT_REV; break;
            case 22: vt->at &= (uint8_t)~(VT_BOLD | VT_DIM); break;
            case 24: vt->at &= (uint8_t)~VT_UNDER; break;
            case 27: vt->at &= (uint8_t)~VT_REV; break;
            case 39: vt->fg = 0; break;
            case 38: case 48: {
                // 38;5;n and 38;2;r;g;b. A foreground from the first sixteen
                // keeps its colour; the rest have no slot here and go default.
                // Backgrounds are not kept at all.
                if (i + 1 < vt->np && vt->par[i + 1] == 5 && i + 2 < vt->np) {
                    unsigned n = vt->par[i + 2];
                    if (p == 38) vt->fg = n < 8 ? colour_from_sgr(30 + n) : n < 16 ? colour_from_sgr(90 + n - 8) : 0;
                    i = (uint8_t)(i + 2);
                } else if (i + 1 < vt->np && vt->par[i + 1] == 2) {
                    if (p == 38) vt->fg = 0;
                    i = (uint8_t)(i + 4 < vt->np ? i + 4 : vt->np - 1);
                }
                break;
            }
            default:
                if ((p >= 30 && p <= 37) || (p >= 90 && p <= 97)) vt->fg = colour_from_sgr(p);
                break;                           // backgrounds and the rest
        }
    }
}

static void reply(VTerm *vt, const char *s) {
    if (vt->reply) vt->reply(vt->reply_ctx, s, (uint32_t)strlen(s));
}

static void private_mode(VTerm *vt, bool set) {
    for (uint8_t i = 0; i < vt->np; i++) {
        switch (vt->par[i]) {
            case 25:   vt->cursor_on = set; break;
            case 1049: alt_screen(vt, set, true); break;
            case 47: case 1047: alt_screen(vt, set, false); break;
            case 1000: vt->mouse = set ? (uint8_t)(vt->mouse | VT_MOUSE_CLICK) : (uint8_t)(vt->mouse & ~VT_MOUSE_CLICK); break;
            case 1002: case 1003:
                vt->mouse = set ? (uint8_t)(vt->mouse | VT_MOUSE_DRAG) : (uint8_t)(vt->mouse & ~VT_MOUSE_DRAG); break;
            case 1006: vt->mouse = set ? (uint8_t)(vt->mouse | VT_MOUSE_SGR) : (uint8_t)(vt->mouse & ~VT_MOUSE_SGR); break;
            default: break;                      // application cursor keys, bracketed paste...
        }
    }
}

static void csi(VTerm *vt, uint8_t final) {
    unsigned p0 = vt->np > 0 ? vt->par[0] : 0;
    unsigned p1 = vt->np > 1 ? vt->par[1] : 0;
    unsigned n = p0 ? p0 : 1;                    // the usual "0 or missing means 1"
    if (vt->priv == '?') {
        if (final == 'h') private_mode(vt, true);
        else if (final == 'l') private_mode(vt, false);
        return;
    }
    if (vt->priv) return;                        // '>' '<' '=': nothing kept
    switch (final) {
        case 'A': move_to(vt, vt->cx, (int)vt->cy - (int)n); break;
        case 'B': case 'e': move_to(vt, vt->cx, vt->cy + (int)n); break;
        case 'C': case 'a': move_to(vt, vt->cx + (int)n, vt->cy); break;
        case 'D': move_to(vt, (int)vt->cx - (int)n, vt->cy); break;
        case 'E': move_to(vt, 0, vt->cy + (int)n); break;
        case 'F': move_to(vt, 0, (int)vt->cy - (int)n); break;
        case 'G': case '`': move_to(vt, (int)n - 1, vt->cy); break;
        case 'd': move_to(vt, vt->cx, (int)n - 1); break;
        case 'H': case 'f': move_to(vt, (p1 ? (int)p1 : 1) - 1, (int)n - 1); break;
        case 'J':
            if (p0 == 0) {
                erase(vt, vt->cy, vt->cx, vt->w);
                for (uint16_t y = (uint16_t)(vt->cy + 1); y < vt->h; y++) erase(vt, y, 0, vt->w);
            } else if (p0 == 1) {
                for (uint16_t y = 0; y < vt->cy; y++) erase(vt, y, 0, vt->w);
                erase(vt, vt->cy, 0, (uint16_t)(vt->cx + 1));
            } else {
                for (uint16_t y = 0; y < vt->h; y++) erase(vt, y, 0, vt->w);
            }
            break;
        case 'K':
            if (p0 == 0) erase(vt, vt->cy, vt->cx, vt->w);
            else if (p0 == 1) erase(vt, vt->cy, 0, (uint16_t)(vt->cx + 1));
            else erase(vt, vt->cy, 0, vt->w);
            vt->wrap_pending = false;
            break;
        case 'X': erase(vt, vt->cy, vt->cx, (uint16_t)(vt->cx + n)); break;
        case 'L':
            if (vt->cy >= vt->top && vt->cy <= vt->bot) scroll_down(vt, vt->cy, vt->bot, (uint16_t)n);
            break;
        case 'M':
            if (vt->cy >= vt->top && vt->cy <= vt->bot) scroll_up(vt, vt->cy, vt->bot, (uint16_t)n);
            break;
        case 'P': {                                  // delete characters
            VtCell *r = row(vt, vt->cy);
            uint16_t x = vt->cx, left = (uint16_t)(vt->w - x);
            if (n > left) n = left;
            memmove(r + x, r + x + n, (size_t)(left - n) * sizeof(VtCell));
            clear_cells(r + vt->w - n, n);
            mark(vt, vt->cy, x, vt->w);
            break;
        }
        case '@': {                                  // insert blanks
            VtCell *r = row(vt, vt->cy);
            uint16_t x = vt->cx, left = (uint16_t)(vt->w - x);
            if (n > left) n = left;
            memmove(r + x + n, r + x, (size_t)(left - n) * sizeof(VtCell));
            clear_cells(r + x, n);
            mark(vt, vt->cy, x, vt->w);
            break;
        }
        case 'S': scroll_off(vt, (uint16_t)n); scroll_up(vt, vt->top, vt->bot, (uint16_t)n); break;
        case 'T': scroll_down(vt, vt->top, vt->bot, (uint16_t)n); break;
        case 'm': sgr(vt); break;
        case 'r': {
            unsigned t = p0 ? p0 : 1, b = p1 ? p1 : vt->h;
            if (t < b && b <= vt->h) { vt->top = (uint16_t)(t - 1); vt->bot = (uint16_t)(b - 1); }
            else { vt->top = 0; vt->bot = (uint16_t)(vt->h - 1); }
            move_to(vt, 0, 0);
            break;
        }
        case 's': vt->sx = vt->cx; vt->sy = vt->cy; vt->sfg = vt->fg; vt->sat = vt->at; break;
        case 'u': move_to(vt, vt->sx, vt->sy); vt->fg = vt->sfg; vt->at = vt->sat; break;
        case 'n':
            if (p0 == 5) reply(vt, "\033[0n");
            else if (p0 == 6) {
                char b[24];
                snprintf(b, sizeof(b), "\033[%u;%uR", (unsigned)vt->cy + 1, (unsigned)vt->cx + 1);
                reply(vt, b);
            }
            break;
        case 'c': if (p0 == 0) reply(vt, "\033[?1;2c"); break;
        default: break;
    }
}

static void esc_final(VTerm *vt, uint8_t c) {
    vt->st = ST_GROUND;
    switch (c) {
        case '[': vt->st = ST_CSI; vt->np = 0; vt->priv = 0; memset(vt->par, 0, sizeof(vt->par)); break;
        case ']': case 'P': case 'X': case '^': case '_': vt->st = ST_STR; break;
        case '(': case ')': case '*': case '+': case '#': case '%': vt->st = ST_SKIP1; break;
        case '7': vt->sx = vt->cx; vt->sy = vt->cy; vt->sfg = vt->fg; vt->sat = vt->at; break;
        case '8': move_to(vt, vt->sx, vt->sy); vt->fg = vt->sfg; vt->at = vt->sat; break;
        case 'D': line_feed(vt); break;
        case 'E': vt->cx = 0; line_feed(vt); break;
        case 'M': reverse_index(vt); break;
        case 'c': {
            if (vt->alt) alt_screen(vt, false, false);
            clear_cells(vt->cells, (uint32_t)vt->w * vt->h);
            reset_state(vt);
            vterm_touch_all(vt);
            break;
        }
        default: break;                          // ESC =, ESC >, and the rest
    }
}

void vterm_feed(VTerm *vt, const char *data, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)data[i];
        switch (vt->st) {
        case ST_ESC:
            esc_final(vt, c);
            continue;
        case ST_CSI:
            if (c >= '0' && c <= '9') {
                if (vt->np == 0) vt->np = 1;
                uint16_t &p = vt->par[vt->np - 1];
                if (p < 10000) p = (uint16_t)(p * 10 + (c - '0'));
            } else if (c == ';' || c == ':') {
                if (vt->np == 0) vt->np = 1;          // ";5H": the first was empty
                if (vt->np < 8) vt->np++;
            } else if (c == '?' || c == '>' || c == '<' || c == '=') {
                vt->priv = c;
            } else if (c >= 0x40 && c <= 0x7e) {
                vt->st = ST_GROUND;
                csi(vt, c);
            } else if (c == 0x1b) {
                vt->st = ST_ESC;                      // abandoned: a new sequence
            } else if (c < 0x20) {
                // A control character inside a sequence still acts, as a terminal does.
                if (c == '\n') { vt->cx = 0; line_feed(vt); }
                else if (c == '\r') { vt->cx = 0; vt->wrap_pending = false; }
            }
            // 0x20-0x2f are intermediates: kept by nothing, consumed
            continue;
        case ST_STR:                                  // OSC, DCS...: to BEL or ST
            if (c == 0x07) vt->st = ST_GROUND;
            else if (c == 0x1b) vt->st = ST_STR_ESC;
            continue;
        case ST_STR_ESC:
            vt->st = (c == '\\') ? ST_GROUND : ST_STR;
            continue;
        case ST_SKIP1:
            vt->st = ST_GROUND;
            continue;
        default:
            break;
        }

        // Ground.
        if (vt->u8need) {
            if ((c & 0xC0) == 0x80) {
                vt->u8cp = (vt->u8cp << 6) | (c & 0x3F);
                if (--vt->u8need == 0) put(vt, vt->u8cp < 0x80 ? '?' : intern(vt, vt->u8cp));
                continue;
            }
            vt->u8need = 0;
            put(vt, '?');                             // a broken sequence; carry on with c
        }
        if (c >= 0x20 && c < 0x7f) { put(vt, c); continue; }
        if (c >= 0x80) {
            if ((c & 0xE0) == 0xC0)      { vt->u8cp = c & 0x1F; vt->u8need = 1; }
            else if ((c & 0xF0) == 0xE0) { vt->u8cp = c & 0x0F; vt->u8need = 2; }
            else if ((c & 0xF8) == 0xF0) { vt->u8cp = c & 0x07; vt->u8need = 3; }
            else put(vt, '?');
            continue;
        }
        switch (c) {
            case 0x1b: vt->st = ST_ESC; break;
            case '\r': vt->cx = 0; vt->wrap_pending = false; break;
            case '\n': case 0x0b: case 0x0c: vt->cx = 0; line_feed(vt); break;
            case '\b': if (vt->wrap_pending) vt->wrap_pending = false; else if (vt->cx) vt->cx--; break;
            case '\t': {
                uint16_t nx = (uint16_t)((vt->cx / 8 + 1) * 8);
                vt->cx = nx >= vt->w ? (uint16_t)(vt->w - 1) : nx;
                vt->wrap_pending = false;
                break;
            }
            case 0x07: vt->bell = true; vt->seq++; break;
            default: break;
        }
    }
}

uint32_t vterm_glyph(const uint32_t *glyphs, uint8_t nglyph, VtCell c, char out[4]) {
    uint8_t ch = VT_CH(c);
    if (ch < 0x80) { out[0] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : ' '; return 1; }
    uint8_t i = (uint8_t)(ch - 0x80);
    if (i >= nglyph) { out[0] = '?'; return 1; }
    uint32_t cp = glyphs[i];
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

void vterm_row_text(const VTerm *vt, int y, char *out, uint32_t cap) {
    if (!cap) return;
    uint32_t o = 0, keep = 0;
    for (int x = 0; x < vt->w; x++) {
        char g[4];
        uint32_t n = vterm_glyph(vt->glyph, vt->nglyph, vterm_at(vt, x, y), g);
        if (o + n + 1 > cap) break;
        memcpy(out + o, g, n);
        o += n;
        if (!(n == 1 && g[0] == ' ')) keep = o;
    }
    out[keep] = 0;
}

uint32_t vterm_sgr(uint8_t at, uint8_t fg, char *out, uint32_t cap) {
    char b[32];
    int n = snprintf(b, sizeof(b), "\033[0");
    if (at & VT_BOLD)  n += snprintf(b + n, sizeof(b) - n, ";1");
    if (at & VT_DIM)   n += snprintf(b + n, sizeof(b) - n, ";2");
    if (at & VT_UNDER) n += snprintf(b + n, sizeof(b) - n, ";4");
    if (at & VT_REV)   n += snprintf(b + n, sizeof(b) - n, ";7");
    if (fg >= 1 && fg <= 7) n += snprintf(b + n, sizeof(b) - n, ";%u", 30u + fg);
    else if (fg >= 8)       n += snprintf(b + n, sizeof(b) - n, ";%u", 82u + fg);
    n += snprintf(b + n, sizeof(b) - n, "m");
    if ((uint32_t)n > cap) return 0;
    memcpy(out, b, (size_t)n);
    return (uint32_t)n;
}

uint32_t vterm_render(const VtCell *cells, uint32_t n, const uint32_t *glyphs, uint8_t nglyph,
                      uint16_t *pen, char *out, uint32_t cap, uint32_t *done) {
    uint32_t o = 0, i = 0;
    for (; i < n; i++) {
        VtCell c = cells[i];
        uint16_t want = (uint16_t)(c & 0xFF00);
        char sg[32];
        uint32_t sl = 0;
        if (want != *pen) sl = vterm_sgr(VT_AT(c), VT_FG(c), sg, sizeof(sg));
        char g[4];
        uint32_t gl = vterm_glyph(glyphs, nglyph, c, g);
        if (o + sl + gl > cap) break;
        if (sl) { memcpy(out + o, sg, sl); o += sl; *pen = want; }
        memcpy(out + o, g, gl);
        o += gl;
    }
    if (done) *done = i;
    return o;
}
