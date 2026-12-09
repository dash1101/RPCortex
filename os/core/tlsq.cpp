// The TLS handshake pump's bookkeeping. What it is for: core/tlsq.h.
#include "tlsq.h"

#include <stddef.h>

static void unlink(TlsQ *q, TlsQNode *n) {
    TlsQNode *prev = nullptr;
    for (TlsQNode *p = q->head; p; prev = p, p = p->next) {
        if (p != n) continue;
        if (prev) prev->next = p->next; else q->head = p->next;
        if (q->tail == p) q->tail = prev;
        p->next = nullptr;
        return;
    }
}

static void not_live(TlsQ *q, TlsQNode *n) {
    if (!(n->flags & TLSQ_LIVE)) return;
    n->flags &= (uint8_t)~TLSQ_LIVE;
    if (q->live) q->live--;
}

void tlsq_open(TlsQ *q, TlsQNode *n) {
    n->next = nullptr;
    n->flags = TLSQ_LIVE;
    q->live++;
}

bool tlsq_kick(TlsQ *q, TlsQNode *n) {
    if (n->flags & TLSQ_DEAD) return false;
    if (n->flags & TLSQ_QUEUED) return true;
    n->flags |= TLSQ_QUEUED;
    n->next = nullptr;
    if (q->tail) q->tail->next = n; else q->head = n;
    q->tail = n;
    return true;
}

TlsQNode *tlsq_take(TlsQ *q) {
    TlsQNode *n = q->head;
    if (!n) return nullptr;
    q->head = n->next;
    if (!q->head) q->tail = nullptr;
    n->next = nullptr;
    n->flags = (uint8_t)((n->flags & ~TLSQ_QUEUED) | TLSQ_BUSY);
    q->busy++;
    return n;
}

bool tlsq_turn_done(TlsQ *q, TlsQNode *n) {
    if (n->flags & TLSQ_BUSY) {
        n->flags &= (uint8_t)~TLSQ_BUSY;
        if (q->busy) q->busy--;
    }
    return (n->flags & TLSQ_DEAD) != 0;
}

void tlsq_finished(TlsQ *q, TlsQNode *n) { not_live(q, n); }

bool tlsq_teardown(TlsQ *q, TlsQNode *n) {
    if (n->flags & TLSQ_QUEUED) {
        unlink(q, n);
        n->flags &= (uint8_t)~TLSQ_QUEUED;
    }
    not_live(q, n);
    if (n->flags & TLSQ_BUSY) {
        n->flags |= TLSQ_DEAD;      // the pump frees it when its turn ends
        return false;
    }
    return true;
}

bool tlsq_idle(const TlsQ *q) { return !q->head && !q->busy && !q->live; }

bool tlsq_yield_now(bool is_pump, bool in_exception, bool holds_lock,
                    uint32_t now_us, uint32_t resumed_us, uint32_t slice_us) {
    if (!is_pump || in_exception || holds_lock) return false;
    return (uint32_t)(now_us - resumed_us) >= slice_us;     // wraps correctly
}
