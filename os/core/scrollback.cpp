#include "scrollback.h"

#include <string.h>

// In a record, this byte and the next set the pen (a cell's upper byte: colour
// and attributes) for the characters after it. Never a character: a cell holds
// 0x20..0x7e or 0x80 and up.
#define SB_PEN 0x01
#define SB_MAX 255

static uint8_t *data(SbRing *r) { return (uint8_t *)(r + 1); }
static const uint8_t *data(const SbRing *r) { return (const uint8_t *)(r + 1); }

static uint32_t wrap(const SbRing *r, uint32_t i) { return i >= r->cap ? i - r->cap : i; }
static uint32_t back_by(const SbRing *r, uint32_t i, uint32_t n) { return i >= n ? i - n : i + r->cap - n; }

uint32_t sb_bytes(uint32_t cap) { return (uint32_t)sizeof(SbRing) + cap; }

SbRing *sb_init(void *mem, uint32_t bytes) {
    if (!mem || bytes < sizeof(SbRing) + 3) return nullptr;
    SbRing *r = (SbRing *)mem;
    memset(r, 0, sizeof(*r));
    r->cap = bytes - (uint32_t)sizeof(SbRing);
    return r;
}

// A row as record payload. Returns its length (at most SB_MAX).
static uint32_t encode(const VtCell *cells, uint16_t w, uint8_t *out, bool pens) {
    uint16_t end = w;
    while (end && cells[end - 1] == VT_BLANK) end--;
    uint32_t o = 0;
    uint8_t pen = 0;
    for (uint16_t x = 0; x < end; x++) {
        uint8_t want = (uint8_t)(cells[x] >> 8);
        uint8_t ch = VT_CH(cells[x]);
        if (ch < 0x20 || ch == 0x7f) ch = ' ';
        if (pens && want != pen) {
            if (o + 2 > SB_MAX) return SB_MAX + 1;
            out[o++] = SB_PEN;
            out[o++] = want;
            pen = want;
        }
        if (o + 1 > SB_MAX) return pens ? SB_MAX + 1 : o;
        out[o++] = ch;
    }
    return o;
}

static uint32_t encode_fit(const VtCell *cells, uint16_t w, uint8_t *out) {
    uint32_t n = encode(cells, w, out, true);
    if (n > SB_MAX) n = encode(cells, w, out, false);     // too colourful: the text alone
    return n;
}

uint32_t sb_cost(const VtCell *cells, uint16_t w) {
    uint8_t b[SB_MAX + 2];
    return encode_fit(cells, w, b) + 2;
}

// Drop the oldest record.
static void evict(SbRing *r) {
    if (!r->lines) return;
    uint32_t tail = back_by(r, r->head, r->used);
    uint32_t n = data(r)[tail];
    r->used -= n + 2;
    r->lines--;
}

static void put_bytes(SbRing *r, const uint8_t *b, uint32_t n) {
    uint8_t *d = data(r);
    for (uint32_t i = 0; i < n; i++) {
        d[r->head] = b[i];
        r->head = wrap(r, r->head + 1);
    }
}

void sb_push(SbRing *r, const VtCell *cells, uint16_t w) {
    if (!r) return;
    uint8_t b[SB_MAX + 2];
    uint32_t n = encode_fit(cells, w, b + 1);
    if (n + 2 > r->cap) return;
    while (r->cap - r->used < n + 2) evict(r);
    b[0] = (uint8_t)n;
    b[n + 1] = (uint8_t)n;
    put_bytes(r, b, n + 2);
    r->used += n + 2;
    r->lines++;
    r->total++;
}

// Where record k back from the newest starts (its leading length byte).
static uint32_t seek(const SbRing *r, uint32_t k) {
    uint32_t at = r->head;
    for (uint32_t i = 0; i <= k; i++) {
        uint32_t n = data(r)[back_by(r, at, 1)];
        at = back_by(r, at, n + 2);
    }
    return at;
}

int sb_line(const SbRing *r, uint32_t k, VtCell *out, uint16_t w) {
    for (uint16_t x = 0; x < w; x++) out[x] = VT_BLANK;
    if (!r || k >= r->lines) return -1;
    const uint8_t *d = data(r);
    uint32_t at = seek(r, k);
    uint32_t n = d[at];
    at = wrap(r, at + 1);
    uint16_t pen = 0;
    int x = 0, used = 0;
    for (uint32_t i = 0; i < n; i++, at = wrap(r, at + 1)) {
        uint8_t c = d[at];
        if (c == SB_PEN && i + 1 < n) {
            i++;
            at = wrap(r, at + 1);
            pen = (uint16_t)(d[at] << 8);
            continue;
        }
        if (x < w) {
            out[x] = (VtCell)(pen | c);
            x++;
            if (out[x - 1] != VT_BLANK) used = x;
        }
    }
    return used;
}

SbRing *sb_copy(void *mem, uint32_t bytes, const SbRing *src) {
    SbRing *r = sb_init(mem, bytes);
    if (!r) return nullptr;
    if (!src) return r;
    // How many of the newest fit.
    uint32_t k = 0, size = 0, at = src->head;
    while (k < src->lines) {
        uint32_t n = data(src)[back_by(src, at, 1)];
        if (size + n + 2 > r->cap) break;
        size += n + 2;
        at = back_by(src, at, n + 2);
        k++;
    }
    // Oldest first, as they were.
    const uint8_t *s = data(src);
    for (uint32_t i = 0; i < size; i++, at = wrap(src, at + 1)) data(r)[i] = s[at];
    r->head = wrap(r, size);
    r->used = size;
    r->lines = k;
    r->total = src->total;
    return r;
}

// --- keys ------------------------------------------------------------------------------

static bool is(const char *b, uint32_t n, const char *s) {
    return n == strlen(s) && !memcmp(b, s, n);
}

int sb_nav_key(const char *b, uint32_t n, bool mode) {
    if (!n) return SBN_OTHER;
    // Arrows in either form (CSI, or SS3 with the keypad in application mode).
    if (is(b, n, "\033[A") || is(b, n, "\033OA")) return SBN_UP;
    if (is(b, n, "\033[B") || is(b, n, "\033OB")) return SBN_DOWN;
    if (is(b, n, "\033[5~") || is(b, n, "\033[5;2~")) return SBN_PAGE_UP;
    if (is(b, n, "\033[6~") || is(b, n, "\033[6;2~")) return SBN_PAGE_DOWN;
    // Home and End: CSI H / F, SS3 H / F, CSI 1~ / 4~, and rxvt's 7~ / 8~.
    if (is(b, n, "\033[H") || is(b, n, "\033OH") || is(b, n, "\033[1~") || is(b, n, "\033[7~"))
        return SBN_TOP;
    if (is(b, n, "\033[F") || is(b, n, "\033OF") || is(b, n, "\033[4~") || is(b, n, "\033[8~"))
        return SBN_BOTTOM;
    if (is(b, n, "\033")) return SBN_QUIT;
    if (mode && n == 1) {
        switch (b[0]) {
            case 'k': return SBN_UP;
            case 'j': return SBN_DOWN;
            case 'b': case 0x15: return SBN_PAGE_UP;      // and Ctrl+U, Ctrl+D, Ctrl+F as less has them
            case ' ': case 'f': case 0x06: case 0x04: return SBN_PAGE_DOWN;
            case 'g': return SBN_TOP;
            case 'G': return SBN_BOTTOM;
            case 'q': return SBN_QUIT;
            default: break;
        }
    }
    return SBN_OTHER;
}

uint32_t sb_nav_apply(int nav, uint32_t back, uint32_t lines, uint16_t rows) {
    uint32_t page = rows > 2 ? (uint32_t)rows - 1 : 1;
    switch (nav) {
        case SBN_UP: back += 1; break;
        case SBN_DOWN: back = back > 1 ? back - 1 : 0; break;
        case SBN_PAGE_UP: back += page; break;
        case SBN_PAGE_DOWN: back = back > page ? back - page : 0; break;
        case SBN_TOP: back = lines; break;
        default: back = 0; break;
    }
    return back > lines ? lines : back;
}
