#include "tabbar.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// --- the bar ---------------------------------------------------------------------------

// The bar is drawn reversed, the way tmux and screen draw theirs, so it reads
// as a bar on any background; the active tab is the one cell run that is NOT
// reversed, in bold cyan, so it stands out of it.
#define BAR_CELL(ch)    VT_CELL(ch, 0, VT_REV)
#define ACTIVE_CELL(ch) VT_CELL(ch, 6, VT_BOLD)
#define MARK_CELL(ch)   VT_CELL(ch, 0, VT_REV | VT_BOLD)

static uint32_t label(char *out, uint32_t cap, const TabLabel &t, unsigned i) {
    int n = snprintf(out, cap, " %u:%.*s%s ", i + 1, TAB_NAME_MAX - 1, t.name,
                     t.bell ? "!" : t.activity ? "+" : "");
    return n < 0 ? 0 : (uint32_t)n >= cap ? cap - 1 : (uint32_t)n;
}

static uint32_t label_len(const TabLabel *tabs, unsigned i) {
    char b[TAB_NAME_MAX + 16];
    return label(b, sizeof(b), tabs[i], i);
}

static void put_text(TabBar *b, uint16_t x, uint16_t end, const char *s, VtCell style, int8_t hit) {
    for (; *s && x < end; s++, x++) {
        b->cells[x] = (VtCell)((style & 0xFF00) | (uint8_t)*s);
        b->hit[x] = hit;
    }
}

void tabbar_layout(TabBar *b, uint16_t width, const TabLabel *tabs, uint8_t n, uint8_t active,
                   uint8_t first, const char *const *widgets, uint8_t nwidgets, const char *msg) {
    uint16_t W = width > TABBAR_MAX_W ? TABBAR_MAX_W : width;
    b->width = W;
    for (uint16_t x = 0; x < W; x++) { b->cells[x] = BAR_CELL(' '); b->hit[x] = TABHIT_NONE; }

    // The tabs keep at least this much: two fifths of the window, 16 to 40
    // columns. The widgets have what is left, and lose from the right.
    uint16_t min_tabs = (uint16_t)(W * 2 / 5);
    if (min_tabs < 16) min_tabs = 16;
    if (min_tabs > 40) min_tabs = 40;
    // A message is read whole: the widgets make room for it rather than cut it.
    if (msg && strlen(msg) + 2 > min_tabs) min_tabs = (uint16_t)(strlen(msg) + 2);
    if (min_tabs > W) min_tabs = W;
    uint16_t area = 0;
    uint8_t shown = 0;
    for (uint8_t i = 0; i < nwidgets; i++) {
        uint16_t need = (uint16_t)(strlen(widgets[i]) + 2);
        if (W - area - need < min_tabs || area + need > W) break;
        area = (uint16_t)(area + need);
        shown++;
    }
    b->widgets_shown = shown;
    uint16_t x = (uint16_t)(W - area);
    for (uint8_t i = 0; i < shown; i++) {
        x++;
        put_text(b, x, W, widgets[i], BAR_CELL(' '), TABHIT_NONE);
        x = (uint16_t)(x + strlen(widgets[i]) + 1);
    }
    uint16_t tab_end = (uint16_t)(W - area);

    if (msg) {
        put_text(b, 1, tab_end, msg, MARK_CELL(' '), TABHIT_NONE);
        b->first = first;
        return;
    }
    if (!n) { b->first = 0; return; }
    if (active >= n) active = (uint8_t)(n - 1);
    if (first >= n) first = (uint8_t)(n - 1);
    if (active < first) first = active;
    // Scroll right until the active tab fits, with room for the arrows.
    for (;;) {
        uint32_t w = first > 0 ? 1 : 0;
        for (unsigned i = first; i <= active; i++) w += label_len(tabs, i);
        if (active + 1 < n) w++;
        if (w <= tab_end || first >= active) break;
        first++;
    }
    b->first = first;

    x = 0;
    if (first > 0 && tab_end > 0) { b->cells[0] = MARK_CELL('<'); b->hit[0] = TABHIT_LEFT; x = 1; }
    for (unsigned i = first; i < n; i++) {
        char lb[TAB_NAME_MAX + 16];
        uint32_t len = label(lb, sizeof(lb), tabs[i], i);
        uint32_t reserve = (i + 1 < n) ? 1 : 0;
        if (x + len + reserve > tab_end) {
            if (i == active) {
                // Too narrow for even this one: show what fits of it.
                put_text(b, x, tab_end, lb, ACTIVE_CELL(' '), (int8_t)i);
            } else if (tab_end > 0) {
                b->cells[tab_end - 1] = MARK_CELL('>');
                b->hit[tab_end - 1] = TABHIT_RIGHT;
            }
            break;
        }
        put_text(b, x, tab_end, lb, i == active ? ACTIVE_CELL(' ') : BAR_CELL(' '), (int8_t)i);
        if (i != active && (tabs[i].activity || tabs[i].bell))
            b->cells[x + len - 2] = MARK_CELL(tabs[i].bell ? '!' : '+');
        x = (uint16_t)(x + len);
    }
}

// --- keys ------------------------------------------------------------------------------

void tabkeys_init(TabKeys *k, uint8_t prefix) {
    memset(k, 0, sizeof(*k));
    k->prefix = prefix;
}

static bool emit(TabKeyOut *out, uint8_t act) {
    memset(out, 0, sizeof(*out));
    out->act = act;
    return true;
}

static bool pass(TabKeys *k, TabKeyOut *out) {
    emit(out, TA_BYTES);
    memcpy(out->bytes, k->buf, k->len);
    out->n = k->len;
    k->len = 0;
    return true;
}

static bool command(TabKeys *k, uint8_t c, TabKeyOut *out) {
    k->armed = false;
    if (c == k->prefix) {                     // the prefix twice: the key itself
        emit(out, TA_BYTES);
        out->bytes[0] = (char)c;
        out->n = 1;
        return true;
    }
    switch (c) {
        case 'c': return emit(out, TA_NEW);
        case 'x': case 'k': case '&': return emit(out, TA_CLOSE);
        case 'n': case ' ': return emit(out, TA_NEXT);
        case 'p': case 0x7f: case 0x08: return emit(out, TA_PREV);
        case 'l': return emit(out, TA_LAST);
        case ',': case 'A': return emit(out, TA_RENAME);
        case '<': return emit(out, TA_SCROLL_LEFT);
        case '>': return emit(out, TA_SCROLL_RIGHT);
        case '[': emit(out, TA_HISTORY); out->arg = TH_MODE; return true;
        case 'r': case 0x0c: return emit(out, TA_REDRAW);
        case '?': case 'h': return emit(out, TA_HELP);
        case 'd': case 'q': return emit(out, TA_LEAVE);
        default:
            if (c >= '0' && c <= '9') {
                emit(out, TA_GOTO);
                out->arg = c == '0' ? 9 : c - '1';
                return true;
            }
            return emit(out, TA_NONE);        // not a command: swallowed, not typed
    }
}

// The numbers in a CSI's parameters: up to three.
static int csi_params(const uint8_t *p, uint32_t n, unsigned *v) {
    int count = 0;
    unsigned cur = 0;
    bool any = false;
    for (uint32_t i = 0; i < n; i++) {
        if (p[i] >= '0' && p[i] <= '9') { cur = cur * 10 + (p[i] - '0'); any = true; if (cur > 99999) cur = 99999; }
        else if (p[i] == ';') { if (count < 3) v[count++] = cur; cur = 0; any = false; }
        else return -1;
    }
    if (any || count) { if (count < 3) v[count++] = cur; }
    return count;
}

// A sequence is complete in buf; what is it?
static bool classify(TabKeys *k, TabKeyOut *out) {
    const uint8_t *b = k->buf;
    uint32_t n = k->len;
    bool armed = k->armed;
    uint8_t final = b[n - 1];

    // While the prefix waits, a report the terminal sends by itself is not the user
    // changing their mind: mouse motion (mode 1003 sends one per movement) and a focus
    // change (CSI I, CSI O). Swallow it and stay armed; a click or any key still ends it.
    if (armed && b[1] == '[') {
        bool quiet = n == 3 && (final == 'I' || final == 'O');
        if (n >= 5 && b[2] == '<' && final == 'M') {
            unsigned v[3] = {0, 0, 0};
            if (csi_params(b + 3, n - 4, v) == 3 && (v[0] & 32) && !(v[0] & 64)) quiet = true;
        }
        if (quiet) { k->len = 0; return emit(out, TA_KEEP); }
    }
    k->armed = false;

    // PuTTY's Alt+arrow: ESC ESC [ C/D.
    if (n == 4 && b[1] == 0x1b && b[2] == '[' && (final == 'C' || final == 'D')) {
        k->len = 0;
        return emit(out, final == 'C' ? TA_NEXT : TA_PREV);
    }
    if (b[1] == '[' || b[1] == 'O') {
        const uint8_t *params = b + 2;
        uint32_t np = n - 3;
        if (b[1] == '[' && np > 0 && params[0] == '<' && (final == 'M' || final == 'm')) {
            unsigned v[3] = {0, 0, 0};
            if (csi_params(params + 1, np - 1, v) == 3 && v[1] >= 1 && v[2] >= 1) {
                k->len = 0;
                emit(out, TA_MOUSE);
                out->button = (uint16_t)v[0];
                out->x = (uint16_t)(v[1] - 1);
                out->y = (uint16_t)(v[2] - 1);
                out->release = final == 'm';
                return true;
            }
        }
        unsigned v[3] = {0, 0, 0};
        int nv = b[1] == '[' ? csi_params(params, np, v) : 0;
        if (final == 'R' && nv == 2 && v[0] >= 5 && v[1] >= 20) {
            // The answer to the size probe. Shift+F3 is CSI 1;2 R, which this
            // cannot be mistaken for: no window is one row high.
            k->len = 0;
            emit(out, TA_SIZE);
            out->x = (uint16_t)v[1];
            out->y = (uint16_t)v[0];
            return true;
        }
        if (final == '~' && b[1] == '[' && (v[0] == 5 || v[0] == 6) &&
            ((nv == 2 && v[1] == 2) || (armed && nv == 1 && v[0] == 5))) {
            // Shift+PgUp / Shift+PgDn (CSI 5;2~ 6;2~), or the prefix then PgUp.
            k->len = 0;
            emit(out, TA_HISTORY);
            out->arg = nv == 1 ? TH_MODE_PAGE : v[0] == 5 ? TH_PAGE_UP : TH_PAGE_DOWN;
            return true;
        }
        if ((final == 'C' || final == 'D') &&
            ((nv == 2 && v[0] == 1 && (v[1] == 3 || v[1] == 9)) || (armed && nv <= 0))) {
            // Alt+Right/Left (xterm: CSI 1;3 C), or the prefix then an arrow.
            k->len = 0;
            return emit(out, final == 'C' ? TA_NEXT : TA_PREV);
        }
    }
    if (armed) { k->len = 0; return emit(out, TA_NONE); }
    return pass(k, out);
}

bool tabkeys_feed(TabKeys *k, uint8_t c, uint32_t now_ms, TabKeyOut *out) {
    if (k->len) {
        k->buf[k->len++] = c;
        uint32_t n = k->len;
        if (n == 2) {
            if (c == '[' || c == 'O' || c == 0x1b) return false;      // more to come
            // Alt and a key: ESC then the key.
            bool armed = k->armed;
            k->armed = false;
            if (c >= '1' && c <= '9' && !armed) {
                k->len = 0;
                emit(out, TA_GOTO);
                out->arg = c - '1';
                return true;
            }
            if (armed) { k->len = 0; return emit(out, TA_NONE); }
            return pass(k, out);
        }
        if (k->buf[1] == 0x1b) {
            // ESC ESC: PuTTY's Alt in front of a sequence, or two Escapes.
            if (n == 3 && c != '[' && c != 'O') return pass(k, out);
            if (n >= 4 && c >= 0x40 && c <= 0x7e) return classify(k, out);
        } else if (k->buf[1] == 'O') {
            return classify(k, out);                               // SS3: one byte
        } else if (n >= 3 && c >= 0x40 && c <= 0x7e) {
            return classify(k, out);                               // CSI final
        }
        if (k->len >= TABKEY_BUF) { k->armed = false; return pass(k, out); }
        return false;
    }
    if (c == 0x1b) {
        k->buf[0] = c;
        k->len = 1;
        k->esc_ms = now_ms;
        return false;
    }
    if (k->armed) return command(k, c, out);
    if (c == k->prefix) {
        k->armed = true;
        return emit(out, TA_PREFIX);
    }
    emit(out, TA_BYTES);
    out->bytes[0] = (char)c;
    out->n = 1;
    return true;
}

// Long enough that a sequence a terminal sends all at once is never split (it
// arrives in one USB packet or one SSH message), short enough that a lone
// Escape still feels immediate.
#define TABKEY_ESC_MS 40

bool tabkeys_timeout(TabKeys *k, uint32_t now_ms, TabKeyOut *out) {
    if (!k->len || (uint32_t)(now_ms - k->esc_ms) < TABKEY_ESC_MS) return false;
    if (k->armed) { k->armed = false; k->len = 0; return emit(out, TA_NONE); }
    return pass(k, out);
}

uint32_t tabkeys_mouse_encode(uint16_t button, uint16_t x, uint16_t y, bool release, char *out, uint32_t cap) {
    int n = snprintf(out, cap, "\033[<%u;%u;%u%c", (unsigned)button, (unsigned)x + 1, (unsigned)y + 1,
                     release ? 'm' : 'M');
    return n < 0 || (uint32_t)n >= cap ? 0 : (uint32_t)n;
}

int tabedit_key(char *name, uint32_t cap, int key) {
    size_t len = strlen(name);
    if (key == '\r' || key == '\n') return TE_DONE;
    if (key == 0x1b || key == 0x03) return TE_CANCEL;
    if (key == 0x7f || key == 0x08) { if (len) name[len - 1] = 0; return TE_EDITING; }
    if (key == 0x15) { name[0] = 0; return TE_EDITING; }        // Ctrl+U
    if (key >= 0x20 && key < 0x7f && len + 1 < cap) { name[len] = (char)key; name[len + 1] = 0; }
    return TE_EDITING;
}
