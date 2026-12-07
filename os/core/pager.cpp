// The pager. See pager.h.
#include "pager.h"

#include <string.h>

namespace {
struct Held {
    Pager *pg;
    uint32_t s;
    explicit Held(Pager *p) : pg(p), s(p->hold ? p->hold() : 0) {}
    ~Held() { if (pg->unhold) pg->unhold(s); }
};
}

uint32_t pager_sum(const void *p, uint32_t n) {
    // FNV-1a over the bytes, four at a time where it can: what it must catch is
    // a file that is short, torn or someone else's, not an adversary.
    const uint8_t *b = (const uint8_t *)p;
    uint32_t h = 2166136261u ^ n;
    uint32_t i = 0;
    for (; i + 4 <= n; i += 4) {
        uint32_t w;
        memcpy(&w, b + i, 4);
        h = (h ^ w) * 16777619u;
    }
    for (; i < n; i++) h = (h ^ b[i]) * 16777619u;
    return h;
}

int pager_pick(Pager *pg, uint32_t min_idle_ms, uint32_t max_bytes, bool *discard, uint32_t *bytes) {
    Held held(pg);
    int id = rheap_mh_pick(pg->heap, min_idle_ms, max_bytes);
    if (id) {
        const RheapHandle *m = &pg->heap->mh[id - 1];
        if (discard) *discard = m->flags & RHEAP_MH_DISCARDABLE;
        if (bytes) *bytes = m->bytes;
    }
    return id;
}

uint32_t pager_discard(Pager *pg, int id) {
    uint32_t n;
    {
        Held held(pg);
        n = rheap_mh_size(pg->heap, id);
        if (!rheap_mh_discard(pg->heap, id)) return 0;
    }
    pg->st.discards++;
    pg->st.discard_kb += (n + 1023u) / 1024u;
    return n ? n : 1;
}

uint32_t pager_out(Pager *pg, int id) {
    RheapOut o;
    void *p;
    uint32_t key;
    {
        Held held(pg);
        key = ++pg->next_key;
        if (!key) key = ++pg->next_key;          // 0 means "no file"
        p = rheap_mh_out_begin(pg->heap, id, key, &o);
    }
    if (!p) return 0;
    // Outside the heap's lock from here: the write waits on the flash. The block
    // stays where it is (the compactor skips an OUT block) and stays usable; a
    // lock meanwhile makes the commit give up.
    uint32_t sum = pager_sum(p, o.bytes);
    bool wrote = pg->store.write(pg->store.ctx, key, p, o.bytes);
    bool done = false;
    {
        Held held(pg);
        if (wrote) done = rheap_mh_out_commit(pg->heap, id, &o, sum);
        else {
            // Back to RESIDENT (the commit's "used meanwhile" path does that).
            RheapOut never = o;
            never.touches = (uint16_t)(o.touches + 1);
            rheap_mh_out_commit(pg->heap, id, &never, 0);
        }
    }
    if (!done) {
        pg->store.remove(pg->store.ctx, key);
        if (wrote) pg->st.aborts++; else pg->st.write_fails++;
        return 0;
    }
    pg->st.outs++;
    pg->st.out_kb += (o.bytes + 1023u) / 1024u;
    return o.bytes ? o.bytes : 1;
}

int pager_in(Pager *pg, int id) {
    uint32_t bytes = 0, key = 0, sum = 0;
    void *p;
    {
        Held held(pg);
        int st = rheap_mh_state(pg->heap, id);
        if (st == RHEAP_MH_RESIDENT || st == RHEAP_MH_OUT) return PAGER_IN_OK;
        if (st != RHEAP_MH_PAGED) return st == RHEAP_MH_IN ? PAGER_IN_NOMEM : PAGER_IN_LOST;
        p = rheap_mh_in_begin(pg->heap, id, &bytes, &key, &sum);
    }
    if (!p) return PAGER_IN_NOMEM;
    // The block is IN: nobody can lock it, the compactor leaves it, and a free
    // meanwhile waits for the commit.
    bool ok = pg->store.read(pg->store.ctx, key, p, bytes) && pager_sum(p, bytes) == sum;
    bool resident;
    {
        Held held(pg);
        resident = rheap_mh_in_commit(pg->heap, id, ok);
    }
    pg->store.remove(pg->store.ctx, key);
    if (!ok) { pg->st.lost++; return PAGER_IN_LOST; }
    if (!resident) return PAGER_IN_LOST;        // freed by its owner meanwhile
    pg->st.ins++;
    pg->st.in_kb += (bytes + 1023u) / 1024u;
    return PAGER_IN_OK;
}

static bool keep_key(void *ctx, uint32_t key) {
    Pager *pg = (Pager *)ctx;
    Held held(pg);
    return rheap_mh_key_live(pg->heap, key);
}

uint32_t pager_sweep(Pager *pg, bool force) {
    uint32_t orphans;
    {
        Held held(pg);
        orphans = rheap_mh_take_orphans(pg->heap);
    }
    if (!orphans && !force) return 0;
    uint32_t n = pg->store.sweep(pg->store.ctx, keep_key, pg);
    pg->st.swept += n;
    return n;
}

void pager_paged(Pager *pg, uint32_t *bytes, uint32_t *blocks) {
    uint32_t b = 0, k = 0;
    {
        Held held(pg);
        for (int i = 0; i < RHEAP_NHANDLE; i++) {
            const RheapHandle *m = &pg->heap->mh[i];
            if (m->used && m->state == RHEAP_MH_PAGED) { b += m->bytes; k++; }
        }
    }
    if (bytes) *bytes = b;
    if (blocks) *blocks = k;
}
