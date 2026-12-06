// The heap trace ring. See heaptrace.h.
#include "heaptrace.h"

#define HT_TICK_MS 20

void ht_init(HtRing *r, HtEvent *storage, uint32_t slots) {
    r->ev = storage;
    r->slots = slots;
    r->head = r->tail = 0;
    r->dropped = 0;
    r->last_tick_ms = 0;
    r->tick_due = false;
    r->staged = 0;
    r->elided = 0;
}

static bool room(const HtRing *r, uint32_t n) {
    return r->ev && r->slots && (r->head - r->tail) + n <= r->slots;
}

static void put_raw(HtRing *r, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
    HtEvent *e = &r->ev[r->head & (r->slots - 1)];
    e->w0 = w0; e->w1 = w1; e->w2 = w2; e->w3 = w3;
    // The event is whole before the reader can see it: the reader runs on the
    // other core as often as not.
    __atomic_thread_fence(__ATOMIC_RELEASE);
    r->head = r->head + 1;
}

// Into the ring, with a TICK first when one is due.
static bool commit(HtRing *r, uint32_t now_ms, const HtEvent &e) {
    bool tick = r->tick_due || (uint32_t)(now_ms - r->last_tick_ms) >= HT_TICK_MS;
    if (!room(r, tick ? 2 : 1)) {
        r->dropped++;
        r->tick_due = true;
        return false;
    }
    if (tick) {
        put_raw(r, HT_TICK, now_ms, r->elided, r->dropped);
        r->last_tick_ms = now_ms;
        r->tick_due = false;
    }
    put_raw(r, e.w0, e.w1, e.w2, e.w3);
    return true;
}

void ht_flush(HtRing *r) {
    for (uint32_t i = 0; i < r->staged; i++) commit(r, r->stage_ms[i], r->stage[i]);
    r->staged = 0;
}

bool ht_put(HtRing *r, uint32_t now_ms, uint32_t op, uint32_t size,
            uint32_t w1, uint32_t w2, uint32_t w3) {
    if (!r->ev || !r->slots) { r->dropped++; return false; }
    // A mark describes the heap as it is: everything before it goes out first,
    // and nothing after it can take back an allocation it saw.
    if (op == HT_MARK) {
        ht_flush(r);
        HtEvent m = {(op & 0xFFu) | (size << 8), w1, w2, w3};
        return commit(r, now_ms, m);
    }
    // A free of a block whose allocation is still staged: both go.
    if (op == HT_FREE) {
        for (uint32_t i = r->staged; i-- > 0;) {
            uint32_t o = r->stage[i].w0 & 0xFFu;
            if ((o == HT_ALLOC || o == HT_CALLOC || o == HT_MEMALIGN || o == HT_REALLOC)
                && r->stage[i].w1 == w1) {
                if (o == HT_REALLOC) break;      // it replaced a recorded block: keep both
                for (uint32_t j = i + 1; j < r->staged; j++) {
                    r->stage[j - 1] = r->stage[j];
                    r->stage_ms[j - 1] = r->stage_ms[j];
                }
                r->staged--;
                r->elided++;
                return true;
            }
        }
    }
    bool ok = true;
    if (r->staged == HT_STAGE) {
        ok = commit(r, r->stage_ms[0], r->stage[0]);
        for (uint32_t j = 1; j < r->staged; j++) {
            r->stage[j - 1] = r->stage[j];
            r->stage_ms[j - 1] = r->stage_ms[j];
        }
        r->staged--;
    }
    HtEvent e = {(op & 0xFFu) | (size << 8), w1, w2, w3};
    r->stage_ms[r->staged] = now_ms;
    r->stage[r->staged++] = e;
    return ok;
}

uint32_t ht_pending(const HtRing *r) { return r->head - r->tail; }

uint32_t ht_peek(const HtRing *r, HtEvent *out, uint32_t max) {
    uint32_t head = r->head;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint32_t n = head - r->tail;
    if (n > max) n = max;
    for (uint32_t i = 0; i < n; i++) out[i] = r->ev[(r->tail + i) & (r->slots - 1)];
    return n;
}

void ht_consume(HtRing *r, uint32_t n) {
    __atomic_thread_fence(__ATOMIC_RELEASE);
    r->tail = r->tail + n;
}
