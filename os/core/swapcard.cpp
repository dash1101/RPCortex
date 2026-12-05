#include "swapcard.h"
#include <string.h>

static const char kMagic[8] = {'R', 'P', 'C', 'S', 'W', 'A', 'P', '1'};

static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

// The sector holding byte `off` of the file (header included).
static bool lba_of(const SwapCard *c, uint32_t off, uint32_t *lba) {
    uint32_t s = off / 512;
    for (uint32_t i = 0; i < c->next; i++) {
        if (s < c->ext[i].sectors) { *lba = c->ext[i].lba + s; return true; }
        s -= c->ext[i].sectors;
    }
    return false;
}

// One attempt, no retry: n bytes at `off` of the file.
static bool raw_io(SwapCard *c, uint32_t off, uint8_t *rbuf, const uint8_t *wbuf, uint32_t n) {
    uint32_t done = 0;
    while (done < n) {
        uint32_t at = off + done, lba;
        if (!lba_of(c, at, &lba)) return false;
        uint32_t so = at % 512, k = 512 - so;
        if (k > n - done) k = n - done;
        if (rbuf) {
            if (!c->ops.read(c->gen, lba, c->sec)) return false;
            memcpy(rbuf + done, c->sec + so, k);
        } else {
            // Part of a sector is read first; a whole one (every page, in practice)
            // is written straight.
            if (k < 512 && !c->ops.read(c->gen, lba, c->sec)) return false;
            memcpy(c->sec + so, wbuf + done, k);
            if (!c->ops.write(c->gen, lba, c->sec)) return false;
        }
        done += k;
    }
    return true;
}

static void header(const SwapCard *c, uint8_t *sec) {
    memset(sec, 0, 512);
    memcpy(sec, kMagic, 8);
    memcpy(sec + 8, c->id, 8);
    put32(sec + 16, c->size);
}

bool swapcard_open(SwapCard *c, const SwapCardOps *ops, const char *path, const uint8_t id[8],
                   uint32_t *usable, const char **why) {
    memset(c, 0, sizeof(*c));
    c->ops = *ops;
    size_t pl = strlen(path);
    if (pl >= sizeof(c->path)) { *why = "the path is too long"; return false; }
    memcpy(c->path, path, pl + 1);
    memcpy(c->id, id, 8);
    c->next = ops->extents(path, c->ext, SWAPCARD_MAX_EXTENTS, &c->size, &c->gen);
    if (!c->next) { *why = "not a file on the card"; return false; }
    if (c->next > SWAPCARD_MAX_EXTENTS) { *why = "in too many pieces on the card"; c->next = 0; return false; }
    if (c->size < SWAPCARD_DATA + 1024) { *why = "too small"; return false; }
    uint32_t lba;
    if (!lba_of(c, 0, &lba)) { *why = "not a file on the card"; return false; }
    header(c, c->sec);
    if (!ops->write(c->gen, lba, c->sec)) { *why = "the card refused a write"; return false; }
    c->state = SWAPCARD_OK;
    *usable = c->size - SWAPCARD_DATA;
    return true;
}

// The card is missing: is it back, and is it this swap's file, untouched?
static bool reattach(SwapCard *c, bool force) {
    if (c->state != SWAPCARD_GONE) return c->state == SWAPCARD_OK;
    uint32_t now = c->ops.now_ms();
    if (!force && now - c->last_try < SWAPCARD_RETRY_MS) return false;
    c->last_try = now;
    if (c->ops.poll) c->ops.poll();
    FatRoExtent ext[SWAPCARD_MAX_EXTENTS];
    uint32_t size = 0, gen = 0;
    uint32_t n = c->ops.extents(c->path, ext, SWAPCARD_MAX_EXTENTS, &size, &gen);
    if (!n) return false;                               // still out (or no such file yet)
    bool same = n == c->next && size == c->size;
    for (uint32_t i = 0; same && i < n; i++)
        same = ext[i].lba == c->ext[i].lba && ext[i].sectors == c->ext[i].sectors;
    uint8_t want[512];
    header(c, want);
    if (same) {
        uint8_t got[512];
        if (!c->ops.read(gen, c->ext[0].lba, got)) return false;   // there, but not answering yet
        same = memcmp(got, want, 24) == 0;
    }
    if (!same) {
        // Another card, or the file moved or was rewritten: what was on it is gone.
        c->state = SWAPCARD_LOST;
        c->event = SWAPCARD_EV_LOST;
        return false;
    }
    c->gen = gen;
    c->state = SWAPCARD_OK;
    c->back_count++;
    c->event = SWAPCARD_EV_BACK;
    return true;
}

static bool io(SwapCard *c, uint32_t off, uint8_t *rbuf, const uint8_t *wbuf, uint32_t n) {
    if (c->state == SWAPCARD_LOST) return false;
    if (c->state == SWAPCARD_GONE && !reattach(c, false)) return false;
    if (off > c->size - SWAPCARD_DATA || n > c->size - SWAPCARD_DATA - off) return false;
    if (raw_io(c, SWAPCARD_DATA + off, rbuf, wbuf, n)) return true;
    // Failed: the card was taken out, or swapped (a new generation refuses at once).
    c->state = SWAPCARD_GONE;
    c->gone_at = c->ops.now_ms();
    c->gone_count++;
    c->event = SWAPCARD_EV_GONE;
    // Straight away once: a card put back before anyone noticed is found here.
    if (!reattach(c, true)) return false;
    return raw_io(c, SWAPCARD_DATA + off, rbuf, wbuf, n);
}

bool swapcard_read(SwapCard *c, uint32_t off, void *buf, uint32_t n) {
    return io(c, off, (uint8_t *)buf, nullptr, n);
}
bool swapcard_write(SwapCard *c, uint32_t off, const void *buf, uint32_t n) {
    return io(c, off, nullptr, (const uint8_t *)buf, n);
}
bool swapcard_check(SwapCard *c) { return reattach(c, false); }

SwapCardEvent swapcard_event(SwapCard *c) {
    SwapCardEvent e = c->event;
    c->event = SWAPCARD_EV_NONE;
    return e;
}
