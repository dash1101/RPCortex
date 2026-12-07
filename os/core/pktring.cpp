// A ring of variable-length packets (pktring.h).
//
// Each record is a 4-byte header (the length; SKIP for "the rest of the buffer is
// unused, go to the start") and the packet, padded to 4 bytes. `used` counts every
// byte between head and tail, so full and empty are never confused.
#include "pktring.h"

#define HDR  4u
#define SKIP 0xFFFFFFFFu

static uint32_t round4(uint32_t n) { return (n + 3u) & ~3u; }

static void put_u32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t get_u32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

void pktring_init(PktRing *r, void *buf, uint32_t size) {
    r->buf = (uint8_t *)buf;
    r->size = size & ~3u;
    r->head = r->tail = r->count = r->used = 0;
}

uint8_t *pktring_reserve(PktRing *r, uint32_t len) {
    uint32_t need = HDR + round4(len);
    if (!r->buf || !len || need > r->size) return nullptr;
    // Empty: start from the beginning, so a full-size packet always fits. The
    // writer does this, never pktring_pop: a writer filling a reserved record
    // while the reader empties the queue would have its tail moved from under it.
    if (!r->count) { r->head = r->tail = 0; r->used = 0; }
    uint32_t end = r->size - r->tail;          // contiguous room from tail to the end
    uint32_t extra = 0;
    if (end < need) extra = end;               // skip the end, start at 0
    // Free space is exactly size - used (skipped ends count as used), so this one
    // test covers both the room at the end and, when wrapping, the room before head.
    if (r->used + extra + need > r->size) return nullptr;
    if (extra) {
        if (end >= HDR) put_u32(r->buf + r->tail, SKIP);
        r->used += extra;
        r->tail = 0;
    }
    return r->buf + r->tail + HDR;
}

void pktring_commit(PktRing *r, uint32_t len) {
    put_u32(r->buf + r->tail, len);
    uint32_t need = HDR + round4(len);
    r->tail += need;
    if (r->tail == r->size) r->tail = 0;
    r->used += need;
    r->count++;
}

const uint8_t *pktring_peek(const PktRing *r, uint32_t *len) {
    if (!r->count) return nullptr;
    uint32_t h = r->head;
    if (r->size - h < HDR || get_u32(r->buf + h) == SKIP) h = 0;
    *len = get_u32(r->buf + h);
    return r->buf + h + HDR;
}

void pktring_pop(PktRing *r) {
    if (!r->count) return;
    uint32_t end = r->size - r->head;
    if (end < HDR || get_u32(r->buf + r->head) == SKIP) {
        r->used -= end;
        r->head = 0;
    }
    uint32_t need = HDR + round4(get_u32(r->buf + r->head));
    r->head += need;
    if (r->head == r->size) r->head = 0;
    r->used -= need;
    r->count--;
}
