// The heap. See rheap.h for what it is for and why it is shaped like this.
//
// A block is a 4-byte header (its size, a multiple of 8, and three flags) and
// its payload, which starts on an 8-byte boundary. A free block also holds its
// list links after the header and its size again in its last word (the footer),
// so the block after it can find where it starts. Neighbouring free blocks are
// always merged, so a free block's neighbours are in use (or the arena's ends).
//
//   used:  [size|flags] payload...
//   free:  [size|flags] [next] [prev] ... [size]
//
// The wilderness is a free block like the others, kept out of the lists:
// [w_lo, w_hi). Free blocks below it are the low side's holes, above it the
// high side's. When it is empty the two offsets are equal and mark the line.
#include "rheap.h"

#include <string.h>

#define F_USED     1u
#define F_PREVUSED 2u
#define F_MOVABLE  4u
#define FLAGS      7u
#define MIN_BLOCK  16u
#define MH_PREFIX  8u          // a movable block's handle number, before the payload

// --- words -----------------------------------------------------------------------

static inline uint32_t rd(const RHeap *h, uint32_t off) {
    uint32_t v; memcpy(&v, h->base + off, 4); return v;
}
static inline void wr(RHeap *h, uint32_t off, uint32_t v) { memcpy(h->base + off, &v, 4); }

static inline uint32_t bsize(const RHeap *h, uint32_t b) { return rd(h, b) & ~FLAGS; }
static inline bool     bused(const RHeap *h, uint32_t b) { return rd(h, b) & F_USED; }
static inline uint32_t nextf(const RHeap *h, uint32_t b) { return rd(h, b + 4); }
static inline uint32_t prevf(const RHeap *h, uint32_t b) { return rd(h, b + 8); }

static inline bool w_present(const RHeap *h) { return h->w_hi > h->w_lo; }
static inline bool is_w(const RHeap *h, uint32_t b) { return w_present(h) && b == h->w_lo; }
static inline int  side_of(const RHeap *h, uint32_t b) { return b < h->w_lo ? RHEAP_LOW : RHEAP_HIGH; }

// The block a request of n bytes needs: header, rounded to 8, at least the
// smallest a free block can be. 0 when n is absurd.
static uint32_t need(uint32_t n) {
    if (n > 0x7FFFFF00u) return 0;
    uint32_t b = (n + 4u + 7u) & ~7u;
    return b < MIN_BLOCK ? MIN_BLOCK : b;
}

// --- size classes ------------------------------------------------------------------
//
// Below 256 bytes, one class per 8 bytes (exact). From 256 up, eight classes per
// power of two (TLSF's second level), so a class's blocks differ by at most an
// eighth. Class 127 takes everything from 1 MB up.
static uint32_t cls(uint32_t s) {
    if (s < 256) return s >> 3;
    uint32_t fl = 31u - (uint32_t)__builtin_clz(s);
    if (fl > 19) return RHEAP_NCLASS - 1;
    uint32_t c = 32u + (fl - 8u) * 8u + ((s >> (fl - 3u)) & 7u);
    return c < RHEAP_NCLASS ? c : RHEAP_NCLASS - 1;
}

static void list_insert(RHeap *h, int side, uint32_t b) {
    uint32_t c = cls(bsize(h, b));
    uint32_t first = h->head[side][c];
    wr(h, b + 4, first);
    wr(h, b + 8, 0);
    if (first) wr(h, first + 8, b);
    h->head[side][c] = b;
    h->map[side][c >> 5] |= 1u << (c & 31);
}

static void list_remove(RHeap *h, int side, uint32_t b) {
    uint32_t c = cls(bsize(h, b));
    uint32_t n = nextf(h, b), p = prevf(h, b);
    if (p) wr(h, p + 4, n);
    else   h->head[side][c] = n;
    if (n) wr(h, n + 8, p);
    if (!h->head[side][c]) h->map[side][c >> 5] &= ~(1u << (c & 31));
}

// The first non-empty class at or above c, or RHEAP_NCLASS.
static uint32_t next_class(const RHeap *h, int side, uint32_t c) {
    while (c < RHEAP_NCLASS) {
        uint32_t w = h->map[side][c >> 5] & (~0u << (c & 31));
        if (w) return (c & ~31u) + (uint32_t)__builtin_ctz(w);
        c = (c & ~31u) + 32u;
    }
    return RHEAP_NCLASS;
}

// A hole on `side` holding at least bs bytes: the smallest of the first few in
// its own class, else the first in the next class up that has one.
static uint32_t find(const RHeap *h, int side, uint32_t bs) {
    uint32_t c = cls(bs);
    uint32_t best = 0, k = 0;
    for (uint32_t b = h->head[side][c]; b && k < 8; b = nextf(h, b), k++) {
        uint32_t s = bsize(h, b);
        if (s >= bs && (!best || s < bsize(h, best))) best = b;
    }
    if (best) return best;
    for (c = next_class(h, side, c + 1); c < RHEAP_NCLASS; c = next_class(h, side, c + 1))
        for (uint32_t b = h->head[side][c]; b; b = nextf(h, b))
            if (bsize(h, b) >= bs) return b;
    return 0;
}

// --- blocks ------------------------------------------------------------------------

// Write a free block's header and footer, and tell the block after it.
static void make_free(RHeap *h, uint32_t b, uint32_t size, uint32_t prev_used) {
    wr(h, b, size | prev_used);
    wr(h, b + size - 4, size);
    wr(h, b + size, rd(h, b + size) & ~F_PREVUSED);
}

static void make_used(RHeap *h, uint32_t b, uint32_t size, uint32_t prev_used) {
    wr(h, b, size | F_USED | prev_used);
    wr(h, b + size, rd(h, b + size) | F_PREVUSED);
}

// Take bs bytes from hole b on `side`: the used part at the end away from the
// wilderness, the rest left free next to it.
static uint32_t carve_hole(RHeap *h, uint32_t b, uint32_t bs, int side) {
    list_remove(h, side, b);
    uint32_t fs = bsize(h, b), pu = rd(h, b) & F_PREVUSED;
    if (fs - bs < MIN_BLOCK) { make_used(h, b, fs, pu); h->free_bytes -= fs; return b; }
    h->free_bytes -= bs;
    if (side == RHEAP_LOW) {
        make_used(h, b, bs, pu);
        make_free(h, b + bs, fs - bs, F_PREVUSED);
        list_insert(h, side, b + bs);
        return b;
    }
    make_free(h, b, fs - bs, pu);
    list_insert(h, side, b);
    make_used(h, b + fs - bs, bs, 0);
    return b + fs - bs;
}

// Take bs bytes from the wilderness's edge on `side`.
static uint32_t carve_w(RHeap *h, uint32_t bs, int side) {
    uint32_t b = h->w_lo, ws = h->w_hi - h->w_lo, pu = rd(h, b) & F_PREVUSED;
    if (ws - bs < MIN_BLOCK) {
        make_used(h, b, ws, pu);
        h->free_bytes -= ws;
        if (side == RHEAP_LOW) h->w_lo = h->w_hi; else h->w_hi = h->w_lo;
        return b;
    }
    h->free_bytes -= bs;
    if (side == RHEAP_LOW) {
        make_used(h, b, bs, pu);
        h->w_lo = b + bs;
        make_free(h, h->w_lo, ws - bs, F_PREVUSED);
        return b;
    }
    uint32_t a = h->w_hi - bs;
    h->w_hi = a;
    make_free(h, b, ws - bs, pu);
    make_used(h, a, bs, 0);
    return a;
}

static uint32_t take(RHeap *h, uint32_t bs, int side) {
    int other = side == RHEAP_LOW ? RHEAP_HIGH : RHEAP_LOW;
    uint32_t b = find(h, side, bs);
    if (b) return carve_hole(h, b, bs, side);
    if (w_present(h) && h->w_hi - h->w_lo >= bs) return carve_w(h, bs, side);
    b = find(h, other, bs);
    if (b) return carve_hole(h, b, bs, other);
    return 0;
}

// Make the free block at `start` the wilderness, and put every other free block
// (the old wilderness included) on the list for its side of it.
static void rewild(RHeap *h, uint32_t start, uint32_t total) {
    h->w_lo = start;
    h->w_hi = start + total;
    memset(h->head, 0, sizeof(h->head));
    memset(h->map, 0, sizeof(h->map));
    for (uint32_t b = 4; b < h->end; b += bsize(h, b))
        if (!bused(h, b) && b != start) list_insert(h, side_of(h, b), b);
}

// Give block b back, merging it with free neighbours; the result joins the
// wilderness when it touches it.
static void release(RHeap *h, uint32_t b) {
    uint32_t s = bsize(h, b), pu = rd(h, b) & F_PREVUSED;
    uint32_t start = b, total = s;
    bool joins_w = false;
    h->free_bytes += s;
    uint32_t n = b + s;
    if (!bused(h, n)) {
        if (is_w(h, n)) joins_w = true;
        else list_remove(h, side_of(h, n), n);
        total += bsize(h, n);
    }
    if (!pu) {
        uint32_t ps = rd(h, b - 4), p = b - ps;
        if (is_w(h, p)) joins_w = true;
        else list_remove(h, side_of(h, p), p);
        start = p;
        total += ps;
        pu = rd(h, p) & F_PREVUSED;
    }
    if (!w_present(h) && (start + total == h->w_lo || start == h->w_hi)) joins_w = true;
    make_free(h, start, total, pu);
    if (joins_w) { h->w_lo = start; h->w_hi = start + total; return; }
    // BIGGER THAN THE MIDDLE: it becomes the middle. When the heap was once full
    // (memfrag, or a busy Pico W), the wilderness was used up at some point and
    // the space freed since need never touch that point again: all of it then
    // sat in "holes", small blocks fell through to the top side, and the two
    // ends mixed for good. The largest free block is the middle by definition,
    // so make it so, and sort every hole onto its side again (a walk of the
    // heap, only when the middle has shrunk below some hole).
    if (total > h->w_hi - h->w_lo) { rewild(h, start, total); return; }
    list_insert(h, side_of(h, start), start);
}

// --- the interface ---------------------------------------------------------------

bool rheap_init(RHeap *h, void *mem, uint32_t size, uint32_t large_min) {
    memset(h, 0, sizeof(*h));
    uintptr_t a = ((uintptr_t)mem + 7u) & ~(uintptr_t)7u;
    uintptr_t e = ((uintptr_t)mem + size) & ~(uintptr_t)7u;
    if (e < a + 64) return false;
    h->base = (uint8_t *)a;
    h->end = (uint32_t)(e - a) - 4u;               // the end sentinel's header
    h->large_min = large_min ? large_min : RHEAP_LARGE_MIN_DEFAULT;
    wr(h, h->end, 0 | F_USED);                      // size 0, never free
    h->w_lo = 4;
    h->w_hi = h->end;
    make_free(h, 4, h->end - 4, F_PREVUSED);       // nothing before the first block
    h->free_bytes = h->end - 4;
    return true;
}

static uint32_t off_of(const RHeap *h, const void *p) {
    return (uint32_t)((const uint8_t *)p - h->base) - 4u;
}

bool rheap_owns(const RHeap *h, const void *p) {
    if (!p || !h->base) return false;
    const uint8_t *q = (const uint8_t *)p;
    if (q < h->base + 8 || q >= h->base + h->end) return false;
    uint32_t b = off_of(h, p);
    if (b & 7u) {
        if ((b & 7u) != 4u) return false;
    }
    // Walk to it: the only sure way to know a header is one. Used by checks and
    // tests, not by free.
    for (uint32_t x = 4; x < h->end; x += bsize(h, x)) {
        if (x == b) return bused(h, x) && !(rd(h, x) & F_MOVABLE);
        if (x > b) return false;
    }
    return false;
}

void *rheap_alloc_side(RHeap *h, uint32_t n, RheapSide side) {
    uint32_t bs = need(n);
    if (!bs) return nullptr;
    int s = side == RHEAP_AUTO ? (n >= h->large_min ? RHEAP_HIGH : RHEAP_LOW) : side;
    uint32_t b = take(h, bs, s);
    if (!b) return nullptr;
    h->used_blocks++;
    return h->base + b + 4;
}

void *rheap_alloc(RHeap *h, uint32_t n) { return rheap_alloc_side(h, n, RHEAP_AUTO); }

void rheap_free(RHeap *h, void *p) {
    if (!p) return;
    uint32_t b = off_of(h, p);
    h->used_blocks--;
    release(h, b);
}

uint32_t rheap_usable(const RHeap *h, const void *p) {
    uint32_t b = off_of(h, p);
    return bsize(h, b) - 4u - ((rd(h, b) & F_MOVABLE) ? MH_PREFIX : 0u);
}

bool rheap_resize(RHeap *h, void *p, uint32_t n) {
    uint32_t b = off_of(h, p);
    uint32_t hdr = rd(h, b), s = hdr & ~FLAGS;
    uint32_t bs = need(n);
    if (!bs) return false;
    if (bs <= s) {
        if (s - bs < MIN_BLOCK) return true;
        // The tail becomes a block of its own and is freed, merging with what
        // follows. The block itself stays where it is: memfrag depends on that.
        wr(h, b, bs | (hdr & FLAGS));
        wr(h, b + bs, (s - bs) | F_USED | F_PREVUSED);
        h->free_bytes -= 0;
        release(h, b + bs);
        return true;
    }
    uint32_t nb = b + s;
    if (bused(h, nb)) return false;
    uint32_t ns = bsize(h, nb);
    if (s + ns < bs) return false;
    uint32_t rest = s + ns - bs;
    bool w = is_w(h, nb);
    if (!w) list_remove(h, side_of(h, nb), nb);
    if (rest < MIN_BLOCK) {
        wr(h, b, (s + ns) | (hdr & FLAGS));
        wr(h, b + s + ns, rd(h, b + s + ns) | F_PREVUSED);
        h->free_bytes -= ns;
        if (w) h->w_lo = h->w_hi = b + s + ns;
        return true;
    }
    wr(h, b, bs | (hdr & FLAGS));
    h->free_bytes -= bs - s;
    make_free(h, b + bs, rest, F_PREVUSED);
    if (w) h->w_lo = b + bs;
    else list_insert(h, side_of(h, b + bs), b + bs);
    return true;
}

uint32_t rheap_largest(const RHeap *h) {
    uint32_t big = w_present(h) ? h->w_hi - h->w_lo : 0;
    for (int side = 0; side < 2; side++) {
        // Classes are ordered by size, so the highest non-empty one holds the
        // biggest hole: scan that one list.
        for (int c = RHEAP_NCLASS - 1; c >= 0; c--) {
            if (!(h->map[side][c >> 5] & (1u << (c & 31)))) continue;
            for (uint32_t b = h->head[side][c]; b; b = nextf(h, b))
                if (bsize(h, b) > big) big = bsize(h, b);
            break;
        }
    }
    return big >= 8 ? big - 4u : 0;
}

void rheap_walk(const RHeap *h, RheapWalkFn fn, void *ctx) {
    for (uint32_t b = 4; b < h->end; ) {
        uint32_t hdr = rd(h, b), s = hdr & ~FLAGS;
        bool mov = hdr & F_MOVABLE;
        if (!fn(ctx, h->base + b + 4 + (mov ? MH_PREFIX : 0), s, hdr & F_USED, mov)) return;
        b += s;
    }
}

void rheap_stats(const RHeap *h, RheapStats *st) {
    memset(st, 0, sizeof(*st));
    st->total = h->end - 4;
    st->free = h->free_bytes;
    st->largest = rheap_largest(h);
    st->wilderness = w_present(h) ? h->w_hi - h->w_lo : 0;
    for (uint32_t b = 4; b < h->end; b += bsize(h, b)) {
        uint32_t hdr = rd(h, b), s = hdr & ~FLAGS;
        if (hdr & F_USED) st->used_blocks++;
        else {
            st->free_blocks++;
            if (b < h->w_lo) st->low_holes += s;
            else if (b >= h->w_hi) st->high_holes += s;
        }
    }
    for (int i = 0; i < RHEAP_NHANDLE; i++)
        if (h->mh[i].blk) { st->movable++; if (h->mh[i].locks) st->movable_locked++; }
}

const char *rheap_check(const RHeap *h) {
    uint32_t free_sum = 0, used = 0;
    bool prev_used = true, prev_free = false;
    uint32_t listed = 0;
    for (uint32_t b = 4; ; ) {
        if (b > h->end) return "a block runs past the end";
        uint32_t hdr = rd(h, b), s = hdr & ~FLAGS;
        if (b == h->end) {
            if (s != 0 || !(hdr & F_USED)) return "the end sentinel is damaged";
            if (((hdr & F_PREVUSED) != 0) != prev_used) return "the end's prev-used flag is wrong";
            break;
        }
        if (s < MIN_BLOCK || (s & 7u)) return "a block size is not a multiple of 8 of at least 16";
        if (((hdr & F_PREVUSED) != 0) != prev_used) return "a prev-used flag disagrees with the block before";
        if (hdr & F_USED) { used++; prev_used = true; prev_free = false; }
        else {
            if (prev_free) return "two free blocks next to each other";
            if (rd(h, b + s - 4) != s) return "a free block's footer disagrees with its header";
            free_sum += s;
            bool w = (b == h->w_lo && w_present(h));
            if (w && b + s != h->w_hi) return "the wilderness block and its bounds disagree";
            if (!w) {
                if (b >= h->w_lo && b < h->w_hi) return "a hole inside the wilderness";
                int side = side_of(h, b);
                uint32_t c = cls(s);
                bool found = false;
                for (uint32_t x = h->head[side][c]; x; x = nextf(h, x)) if (x == b) { found = true; break; }
                if (!found) return "a free block is missing from its list";
                listed++;
            }
            prev_used = false; prev_free = true;
        }
        b += s;
    }
    if (w_present(h) && (bused(h, h->w_lo) || bsize(h, h->w_lo) != h->w_hi - h->w_lo))
        return "the wilderness is not a free block";
    if (free_sum != h->free_bytes) return "the free count disagrees with the blocks";
    if (used != h->used_blocks + 0) {
        // handle blocks are counted as used blocks too
        return "the used-block count disagrees with the blocks";
    }
    uint32_t in_lists = 0;
    for (int side = 0; side < 2; side++)
        for (uint32_t c = 0; c < RHEAP_NCLASS; c++) {
            bool bit = h->map[side][c >> 5] & (1u << (c & 31));
            if (bit != (h->head[side][c] != 0)) return "a class bitmap bit disagrees with its list";
            uint32_t prev = 0;
            for (uint32_t x = h->head[side][c]; x; x = nextf(h, x)) {
                if (bused(h, x)) return "a used block is on a free list";
                if (cls(bsize(h, x)) != c) return "a block is on the wrong class's list";
                if (side_of(h, x) != side) return "a block is on the wrong side's list";
                if (prevf(h, x) != prev) return "a list's back link is wrong";
                prev = x;
                if (++in_lists > listed) return "a list has more blocks than the heap has holes";
            }
        }
    if (in_lists != listed) return "the lists and the heap's holes disagree";
    for (int i = 0; i < RHEAP_NHANDLE; i++) {
        const RheapHandle *m = &h->mh[i];
        uint32_t b = m->blk;
        if (!m->used) {
            if (b) return "a free handle slot still names a block";
            continue;
        }
        bool has_block = m->state == RHEAP_MH_RESIDENT || m->state == RHEAP_MH_OUT || m->state == RHEAP_MH_IN;
        if (has_block != (b != 0)) return "a handle's state and its block disagree";
        if (!b) continue;
        if (!bused(h, b) || !(rd(h, b) & F_MOVABLE)) return "a handle names a block that is not movable";
        if (rd(h, b + 4) != (uint32_t)(i + 1)) return "a movable block names another handle";
    }
    return nullptr;
}

// --- movable blocks ----------------------------------------------------------------
//
// COLD marks what runs only when memory is short (paging) or rarely (a handle
// allocated): optimised for size on an -O3 image, where the rest of the heap is
// on every allocation's path.
#define COLD __attribute__((cold, noinline))

static RheapHandle *slot(RHeap *h, int id) {
    if (id < 1 || id > RHEAP_NHANDLE || !h->mh[id - 1].used) return nullptr;
    return &h->mh[id - 1];
}
static const RheapHandle *cslot(const RHeap *h, int id) { return slot((RHeap *)h, id); }

// A block for handle slot i, n bytes of contents. 0 when there is no room.
static uint32_t mh_block(RHeap *h, int i, uint32_t n) {
    if (n > 0x7FFFFF00u - MH_PREFIX) return 0;
    uint32_t bs = need(n + MH_PREFIX);
    int side = n >= h->large_min ? RHEAP_HIGH : RHEAP_LOW;
    uint32_t b = take(h, bs, side);
    if (!b) return 0;
    h->used_blocks++;
    wr(h, b, rd(h, b) | F_MOVABLE);
    wr(h, b + 4, (uint32_t)(i + 1));
    wr(h, b + 8, 0);
    return b;
}

// Give a handle's block back to the heap; the handle keeps its slot.
static void mh_unblock(RHeap *h, RheapHandle *m) {
    uint32_t b = m->blk;
    if (!b) return;
    m->blk = 0;
    wr(h, b, rd(h, b) & ~F_MOVABLE);
    h->used_blocks--;
    release(h, b);
}

static void *payload(RHeap *h, const RheapHandle *m) { return h->base + m->blk + 4 + MH_PREFIX; }

COLD int rheap_mh_alloc_flags(RHeap *h, uint32_t n, uint8_t flags) {
    int i = 0;
    while (i < RHEAP_NHANDLE && h->mh[i].used) i++;
    if (i == RHEAP_NHANDLE) return 0;
    uint32_t b = mh_block(h, i, n);
    if (!b) return 0;
    RheapHandle *m = &h->mh[i];
    uint16_t gen = m->gen;
    memset(m, 0, sizeof(*m));
    m->gen = gen;
    m->used = 1;
    m->blk = b;
    m->bytes = n;
    m->flags = flags;
    m->stamp = h->clock;
    return i + 1;
}

int rheap_mh_alloc(RHeap *h, uint32_t n) { return rheap_mh_alloc_flags(h, n, 0); }

COLD void rheap_mh_set_flags(RHeap *h, int id, uint8_t flags) {
    if (RheapHandle *m = slot(h, id)) { m->flags = flags; m->stamp = h->clock; }
}

int rheap_mh_state(const RHeap *h, int id) {
    const RheapHandle *m = cslot(h, id);
    return m ? m->state : -1;
}

void *rheap_mh_lock(RHeap *h, int id) {
    RheapHandle *m = slot(h, id);
    // OUT is still in its block and usable: the page-out notices and gives up.
    if (!m || (m->state != RHEAP_MH_RESIDENT && m->state != RHEAP_MH_OUT)) return nullptr;
    m->locks++;
    m->touches++;
    m->stamp = h->clock;
    return payload(h, m);
}

void rheap_mh_unlock(RHeap *h, int id) {
    RheapHandle *m = slot(h, id);
    if (m && m->locks) { m->locks--; m->stamp = h->clock; }
}

COLD void rheap_mh_free(RHeap *h, int id) {
    RheapHandle *m = slot(h, id);
    if (!m) return;
    if (m->state == RHEAP_MH_IN) {
        // Being read into: the reader still writes to the block. It is given up
        // when the read ends (rheap_mh_in_commit).
        m->freeing = 1;
        return;
    }
    if (m->state == RHEAP_MH_PAGED) h->orphans++;
    // An OUT block goes now: the copy still being made from it is thrown away at
    // the commit, which sees the generation change.
    mh_unblock(h, m);
    uint16_t gen = (uint16_t)(m->gen + 1);
    memset(m, 0, sizeof(*m));
    m->gen = gen;
}

uint32_t rheap_mh_size(const RHeap *h, int id) {
    const RheapHandle *m = cslot(h, id);
    return m ? m->bytes : 0;
}

COLD int rheap_mh_pick(const RHeap *h, uint32_t min_idle_ms, uint32_t max_bytes) {
    int best = 0;
    bool best_disc = false;
    uint32_t best_age = 0;
    for (int i = 0; i < RHEAP_NHANDLE; i++) {
        const RheapHandle *m = &h->mh[i];
        if (!m->used || m->locks || m->state != RHEAP_MH_RESIDENT) continue;
        if (!(m->flags & (RHEAP_MH_PAGEABLE | RHEAP_MH_DISCARDABLE))) continue;
        uint32_t age = h->clock - m->stamp;
        if (age < min_idle_ms) continue;
        bool disc = m->flags & RHEAP_MH_DISCARDABLE;
        if (!disc && max_bytes && m->bytes > max_bytes) continue;
        bool better;
        if (!best) better = true;
        else if (disc != best_disc) better = disc;
        else if (age != best_age) better = age > best_age;
        else better = m->bytes > h->mh[best - 1].bytes;
        if (better) { best = i + 1; best_disc = disc; best_age = age; }
    }
    return best;
}

COLD void *rheap_mh_out_begin(RHeap *h, int id, uint32_t key, RheapOut *o) {
    RheapHandle *m = slot(h, id);
    if (!m || m->locks || m->state != RHEAP_MH_RESIDENT || !(m->flags & RHEAP_MH_PAGEABLE)) return nullptr;
    m->state = RHEAP_MH_OUT;
    m->key = key;
    o->gen = m->gen;
    o->touches = m->touches;
    o->bytes = m->bytes;
    return payload(h, m);
}

COLD bool rheap_mh_out_commit(RHeap *h, int id, const RheapOut *o, uint32_t sum) {
    RheapHandle *m = slot(h, id);
    if (!m || m->gen != o->gen || m->state != RHEAP_MH_OUT) return false;    // freed meanwhile
    if (m->locks || m->touches != o->touches || !(m->flags & RHEAP_MH_PAGEABLE)) {
        m->state = RHEAP_MH_RESIDENT;          // used meanwhile: it stays
        m->key = 0;
        return false;
    }
    mh_unblock(h, m);
    m->state = RHEAP_MH_PAGED;
    m->sum = sum;
    return true;
}

COLD bool rheap_mh_discard(RHeap *h, int id) {
    RheapHandle *m = slot(h, id);
    if (!m || m->locks || m->state != RHEAP_MH_RESIDENT || !(m->flags & RHEAP_MH_DISCARDABLE)) return false;
    mh_unblock(h, m);
    m->state = RHEAP_MH_GONE;
    return true;
}

COLD uint32_t rheap_mh_discard_idle(RHeap *h, uint32_t min_idle_ms) {
    for (int i = 0; i < RHEAP_NHANDLE; i++) {
        RheapHandle *m = &h->mh[i];
        if (!m->used || m->locks || m->state != RHEAP_MH_RESIDENT || !(m->flags & RHEAP_MH_DISCARDABLE) ||
            (uint32_t)(h->clock - m->stamp) < min_idle_ms)
            continue;
        mh_unblock(h, m);
        m->state = RHEAP_MH_GONE;
        return m->bytes ? m->bytes : 1;
    }
    return 0;
}

COLD void *rheap_mh_in_begin(RHeap *h, int id, uint32_t *bytes, uint32_t *key, uint32_t *sum) {
    RheapHandle *m = slot(h, id);
    if (!m || m->state != RHEAP_MH_PAGED) return nullptr;
    uint32_t b = mh_block(h, id - 1, m->bytes);
    if (!b) return nullptr;
    m->blk = b;
    m->state = RHEAP_MH_IN;
    *bytes = m->bytes;
    *key = m->key;
    *sum = m->sum;
    return payload(h, m);
}

COLD bool rheap_mh_in_commit(RHeap *h, int id, bool ok) {
    RheapHandle *m = slot(h, id);
    if (!m || m->state != RHEAP_MH_IN) return false;
    if (m->freeing) {
        mh_unblock(h, m);
        uint16_t gen = (uint16_t)(m->gen + 1);
        memset(m, 0, sizeof(*m));
        m->gen = gen;
        return false;
    }
    m->key = 0;
    m->sum = 0;
    if (!ok) { mh_unblock(h, m); m->state = RHEAP_MH_GONE; return false; }
    m->state = RHEAP_MH_RESIDENT;
    m->touches = 0;
    m->stamp = h->clock;
    return true;
}

COLD bool rheap_mh_key_live(const RHeap *h, uint32_t key) {
    for (int i = 0; i < RHEAP_NHANDLE; i++) {
        const RheapHandle *m = &h->mh[i];
        if (m->used && m->key == key && (m->state == RHEAP_MH_OUT || m->state == RHEAP_MH_PAGED ||
                                         m->state == RHEAP_MH_IN))
            return true;
    }
    return false;
}

COLD uint32_t rheap_mh_take_orphans(RHeap *h) {
    uint32_t n = h->orphans;
    h->orphans = 0;
    return n;
}

// The hole furthest from the wilderness, on m's side and further out than m,
// that holds bs bytes. A walk: this runs when the heap is idle or about to
// refuse an allocation, never on an ordinary one.
static uint32_t far_hole(const RHeap *h, uint32_t m, uint32_t bs, int side) {
    uint32_t best = 0;
    if (side == RHEAP_HIGH) {
        for (uint32_t b = m + bsize(h, m); b < h->end; b += bsize(h, b))
            if (!bused(h, b) && bsize(h, b) >= bs) best = b;      // the last is the furthest
    } else {
        for (uint32_t b = 4; b < m; b += bsize(h, b))
            if (!bused(h, b) && !is_w(h, b) && bsize(h, b) >= bs) return b;   // the first is
    }
    return best;
}

uint32_t rheap_compact_step(RHeap *h) {
    for (int i = 0; i < RHEAP_NHANDLE; i++) {
        RheapHandle *mh = &h->mh[i];
        // Only RESIDENT: an OUT block is being copied from where it is, an IN
        // block read into where it is.
        if (!mh->blk || mh->locks || mh->state != RHEAP_MH_RESIDENT) continue;
        uint32_t m = mh->blk, s = bsize(h, m);
        int side = side_of(h, m);
        uint32_t to = far_hole(h, m, s, side);
        if (!to) continue;
        // Only a move that leaves fewer pieces: the space it vacates must join a
        // free neighbour (or the wilderness), or the hole must be filled
        // exactly. Otherwise a hole far out becomes a hole further in, which is
        // work for nothing.
        bool next_free = !bused(h, m + s);
        bool prev_free = !(rd(h, m) & F_PREVUSED);
        if (!next_free && !prev_free && bsize(h, to) - s >= MIN_BLOCK) continue;
        uint32_t nb = carve_hole(h, to, s, side);
        // The hole may have been a little bigger and too small to split; the
        // block then takes all of it, and copies only what it had.
        memcpy(h->base + nb + 4, h->base + m + 4, s - 4);
        wr(h, nb, rd(h, nb) | F_MOVABLE);
        mh->blk = nb;
        wr(h, m, rd(h, m) & ~F_MOVABLE);
        release(h, m);
        h->moved_blocks++;
        h->moved_bytes += s;
        return s;
    }
    return 0;
}
