// The pager (core/pager) over the real heap (core/rheap) and a page store in
// memory: what goes out comes back byte for byte; a block used while its copy
// is being written stays in RAM; a block freed at any point leaves no file
// behind; a file that is short, torn or missing makes the block LOST, never
// garbage; a cache is discarded, not written; and nothing that is not marked
// pageable or discardable is ever touched.
#include "../core/pager.h"
#include "../core/rheap.h"

#include <stdio.h>
#include <string.h>
#include <map>
#include <vector>

static int checks, fails;
static void ck(bool c, const char *w) {
    checks++;
    if (!c) { printf("  FAIL: %s\n", w); fails++; }
}
static void ok_heap(const RHeap *h, const char *when) {
    const char *e = rheap_check(h);
    checks++;
    if (e) { printf("  FAIL: %s: %s\n", when, e); fails++; }
}

// --- a store in memory, with hooks to act in the middle of a write --------------

struct MemStore {
    std::map<uint32_t, std::vector<uint8_t>> files;
    bool fail_write = false;
    void (*during_write)(void *) = nullptr;   // runs while a page file is being written
    void *during_ctx = nullptr;
    uint32_t writes = 0, removes = 0;
};

static bool ms_write(void *c, uint32_t key, const void *d, uint32_t n) {
    MemStore *s = (MemStore *)c;
    s->writes++;
    if (s->during_write) { auto f = s->during_write; s->during_write = nullptr; f(s->during_ctx); }
    if (s->fail_write) return false;
    s->files[key].assign((const uint8_t *)d, (const uint8_t *)d + n);
    return true;
}
static bool ms_read(void *c, uint32_t key, void *buf, uint32_t n) {
    MemStore *s = (MemStore *)c;
    auto it = s->files.find(key);
    if (it == s->files.end() || it->second.size() != n) return false;
    memcpy(buf, it->second.data(), n);
    return true;
}
static void ms_remove(void *c, uint32_t key) { MemStore *s = (MemStore *)c; s->removes++; s->files.erase(key); }
static uint32_t ms_sweep(void *c, bool (*keep)(void *, uint32_t), void *kctx) {
    MemStore *s = (MemStore *)c;
    uint32_t n = 0;
    for (auto it = s->files.begin(); it != s->files.end();) {
        if (!keep(kctx, it->first)) { it = s->files.erase(it); n++; }
        else ++it;
    }
    return n;
}

alignas(8) static uint8_t mem[128 * 1024];
static RHeap H;
static MemStore S;
static Pager P;

static void reset(void) {
    rheap_init(&H, mem, sizeof(mem), 2048);
    S = MemStore();
    memset(&P, 0, sizeof(P));
    P.heap = &H;
    P.store = PageStore{&S, ms_write, ms_read, ms_remove, ms_sweep};
}

static int make(uint32_t n, uint8_t flags, uint8_t tag) {
    int id = rheap_mh_alloc_flags(&H, n, flags);
    uint8_t *p = (uint8_t *)rheap_mh_lock(&H, id);
    for (uint32_t i = 0; i < n; i++) p[i] = (uint8_t)(tag + i * 7);
    rheap_mh_unlock(&H, id);
    return id;
}
static bool intact(int id, uint8_t tag) {
    uint8_t *p = (uint8_t *)rheap_mh_lock(&H, id);
    if (!p) return false;
    uint32_t n = rheap_mh_size(&H, id);
    bool ok = true;
    for (uint32_t i = 0; i < n && ok; i++) ok = p[i] == (uint8_t)(tag + i * 7);
    rheap_mh_unlock(&H, id);
    return ok;
}

static int g_victim;
static void lock_it(void *) { void *p = rheap_mh_lock(&H, g_victim); if (p) { ((uint8_t *)p)[0] ^= 1; rheap_mh_unlock(&H, g_victim); } }
static void free_it(void *) { rheap_mh_free(&H, g_victim); }
static void unpage_it(void *) { rheap_mh_set_flags(&H, g_victim, 0); }
// Compaction during the write, then whatever is freed scribbled on: a block the
// compactor had moved would leave the copy reading the scribble.
static void compact_it(void *) {
    while (rheap_compact_step(&H)) {}
    std::vector<void *> v;
    for (int i = 0; i < 64; i++) { void *p = rheap_alloc(&H, 3000); if (!p) break; memset(p, 0xEE, 3000); v.push_back(p); }
    for (void *p : v) rheap_free(&H, p);
}

int main(void) {
    printf("pager_test - movable blocks out to page files and back\n");

    // --- out and back, byte for byte -------------------------------------------------
    reset();
    H.clock = 1000;
    int a = make(9000, RHEAP_MH_PAGEABLE, 3);
    int plain = make(5000, 0, 9);
    uint32_t free0 = H.free_bytes;
    H.clock = 1000 + 4000;
    bool disc = true; uint32_t bytes = 0;
    ck(pager_pick(&P, 5000, 0, &disc, &bytes) == 0, "a block used 4 s ago is not picked with a 5 s idle rule");
    H.clock = 1000 + 6000;
    ck(pager_pick(&P, 5000, 0, &disc, &bytes) == a && !disc && bytes == 9000,
       "the idle pageable block is picked, to be written, not one that is only movable");
    ck(pager_pick(&P, 5000, 8000, &disc, &bytes) == 0, "nor when it is bigger than may be written now");
    uint32_t got = pager_out(&P, a);
    ok_heap(&H, "after a page-out");
    ck(got == 9000 && rheap_mh_state(&H, a) == RHEAP_MH_PAGED, "it is PAGED, and its bytes are counted as given back");
    ck(H.free_bytes > free0 + 9000, "its block really is free");
    ck(S.files.size() == 1 && S.files.begin()->second.size() == 9000, "one page file, the contents and nothing else");
    ck(rheap_mh_lock(&H, a) == nullptr, "locking a paged block gives null and does no I/O");
    uint32_t pb = 0, pk = 0;
    pager_paged(&P, &pb, &pk);
    ck(pb == 9000 && pk == 1, "what is paged out is counted");
    RheapStats st; rheap_stats(&H, &st);
    ck(st.movable == 1, "and the heap counts only the block still in it as movable");
    ck(pager_pick(&P, 0, 0, &disc, &bytes) == 0, "a paged block is not picked again");
    ck(pager_in(&P, a) == PAGER_IN_OK && rheap_mh_state(&H, a) == RHEAP_MH_RESIDENT, "it comes back");
    ok_heap(&H, "after a page-in");
    ck(intact(a, 3), "every byte as it was");
    ck(S.files.empty(), "and its page file is gone");
    ck(pager_in(&P, a) == PAGER_IN_OK, "bringing back a resident block is a no-op that says OK");
    ck(intact(plain, 9), "the unmarked block was never touched");
    ck(P.st.outs == 1 && P.st.ins == 1, "counted");

    // --- the compactor leaves OUT and IN blocks alone ------------------------------
    reset();
    H.clock = 0;
    int f1 = make(8000, 0, 1);
    int b = make(6000, RHEAP_MH_PAGEABLE, 5);
    rheap_mh_free(&H, f1);                       // a hole the compactor would move b into
    H.clock = 100000;
    g_victim = b;
    S.during_write = compact_it;
    ck(pager_out(&P, b) == 6000, "a compaction attempt during the write does not disturb it");
    ok_heap(&H, "compacted during a page-out");
    ck(pager_in(&P, b) == PAGER_IN_OK && intact(b, 5), "and what was written is what comes back");

    // --- used while being written: it stays ------------------------------------------
    reset();
    H.clock = 0;
    int c = make(7000, RHEAP_MH_PAGEABLE, 11);
    H.clock = 60000;
    g_victim = c;
    S.during_write = lock_it;
    ck(pager_out(&P, c) == 0, "a block locked while its copy was written is not paged");
    ck(rheap_mh_state(&H, c) == RHEAP_MH_RESIDENT, "it is RESIDENT, in the block it was in");
    ck(S.files.empty() && P.st.aborts == 1, "the copy is deleted and the abort counted");
    {
        uint8_t *p = (uint8_t *)rheap_mh_lock(&H, c);
        ck(p && p[0] == (uint8_t)(11 ^ 1), "and the change made meanwhile is there");
        rheap_mh_unlock(&H, c);
    }
    ok_heap(&H, "after an aborted page-out");

    // --- made unpageable while being written: it stays -------------------------------
    H.clock += 60000;
    S.during_write = unpage_it;
    ck(pager_out(&P, c) == 0 && rheap_mh_state(&H, c) == RHEAP_MH_RESIDENT,
       "an owner that clears PAGEABLE during the write keeps its block");
    ck(S.files.empty(), "no file left");

    // --- freed while being written: no file, no block ------------------------------
    reset();
    H.clock = 0;
    int d = make(5000, RHEAP_MH_PAGEABLE, 13);
    H.clock = 60000;
    g_victim = d;
    S.during_write = free_it;
    ck(pager_out(&P, d) == 0, "a block freed during its page-out is not paged");
    ck(rheap_mh_state(&H, d) == -1 && S.files.empty(), "the handle is free and no file is left");
    ok_heap(&H, "freed during a page-out");
    int d2 = rheap_mh_alloc_flags(&H, 100, 0);
    ck(d2 == d && rheap_mh_state(&H, d2) == RHEAP_MH_RESIDENT, "and the slot is used again cleanly");

    // --- a failed write: it stays ------------------------------------------------------
    reset();
    H.clock = 0;
    int e = make(4000, RHEAP_MH_PAGEABLE, 17);
    H.clock = 60000;
    S.fail_write = true;
    ck(pager_out(&P, e) == 0 && rheap_mh_state(&H, e) == RHEAP_MH_RESIDENT && intact(e, 17),
       "a write that fails leaves the block where it was");
    ck(P.st.write_fails == 1 && S.files.empty(), "counted, and nothing on the store");
    S.fail_write = false;

    // --- the file goes bad while it is out: LOST, never garbage ------------------------
    H.clock += 60000;
    ck(pager_out(&P, e) == 4000, "out again");
    S.files.begin()->second[100] ^= 0x40;
    ck(pager_in(&P, e) == PAGER_IN_LOST, "a changed page file is LOST");
    ck(rheap_mh_state(&H, e) == RHEAP_MH_GONE && rheap_mh_lock(&H, e) == nullptr,
       "the handle is GONE: it gives nothing, not the wrong bytes");
    ck(S.files.empty() && P.st.lost == 1, "the bad file is removed and the loss counted");
    ok_heap(&H, "after a lost page-in");
    rheap_mh_free(&H, e);
    ck(rheap_mh_state(&H, e) == -1, "a GONE handle frees like any other");
    int e2 = make(4000, RHEAP_MH_PAGEABLE, 19);
    H.clock += 60000;
    ck(pager_out(&P, e2) == 4000, "out");
    S.files.begin()->second.resize(3000);
    ck(pager_in(&P, e2) == PAGER_IN_LOST, "a short page file is LOST");
    rheap_mh_free(&H, e2);
    int e3 = make(4000, RHEAP_MH_PAGEABLE, 21);
    H.clock += 60000;
    ck(pager_out(&P, e3) == 4000, "out");
    S.files.clear();
    ck(pager_in(&P, e3) == PAGER_IN_LOST, "a missing page file is LOST");
    rheap_mh_free(&H, e3);
    ok_heap(&H, "after the losses");

    // --- no memory to come back: it stays paged ----------------------------------------
    reset();
    H.clock = 0;
    int g = make(20000, RHEAP_MH_PAGEABLE, 23);
    H.clock = 60000;
    ck(pager_out(&P, g) == 20000, "out");
    std::vector<void *> filler;
    for (;;) { void *p = rheap_alloc(&H, 1024); if (!p) break; filler.push_back(p); }
    ck(pager_in(&P, g) == PAGER_IN_NOMEM && rheap_mh_state(&H, g) == RHEAP_MH_PAGED,
       "with no block for it, a page-in says NOMEM and the block stays paged");
    ck(S.files.size() == 1, "its file is kept");
    for (void *p : filler) rheap_free(&H, p);
    ck(pager_in(&P, g) == PAGER_IN_OK && intact(g, 23), "and comes back once there is room");

    // --- freed while paged: the file is swept --------------------------------------------
    H.clock += 60000;
    ck(pager_out(&P, g) == 20000, "out again");
    rheap_mh_free(&H, g);
    ck(S.files.size() == 1, "freeing a paged handle cannot delete its file (that takes I/O)");
    ck(pager_sweep(&P, false) == 1 && S.files.empty(), "the sweep removes it");
    ck(pager_sweep(&P, false) == 0, "and a sweep with nothing to do does nothing");
    S.files[99999].assign(10, 0);
    ck(pager_sweep(&P, false) == 0, "an unforced sweep only runs after a free");
    ck(pager_sweep(&P, true) == 1 && S.files.empty(), "a forced one (at boot) removes any file nobody wants");

    // --- freed while being read back ------------------------------------------------------
    // The read is synchronous here, so free it from inside the store's read: the
    // block being written into must not be released under the reader.
    reset();
    H.clock = 0;
    int k = make(8000, RHEAP_MH_PAGEABLE, 29);
    H.clock = 60000;
    ck(pager_out(&P, k) == 8000, "out");
    {
        uint32_t bytes2, key, sum;
        void *p = rheap_mh_in_begin(&H, k, &bytes2, &key, &sum);
        ck(p && rheap_mh_state(&H, k) == RHEAP_MH_IN, "a page-in has a block and is IN");
        ck(rheap_mh_lock(&H, k) == nullptr, "an IN block cannot be locked yet");
        ck(rheap_mh_pick(&H, 0, 0) == 0, "nor picked");
        rheap_mh_free(&H, k);
        ck(rheap_mh_state(&H, k) == RHEAP_MH_IN, "freed meanwhile, it waits for the read to end");
        ok_heap(&H, "freed while IN");
        ck(!rheap_mh_in_commit(&H, k, true), "and the commit gives it up instead");
        ck(rheap_mh_state(&H, k) == -1, "the slot is free");
        ok_heap(&H, "after the commit of a freed IN block");
    }

    // --- the stand-in's whole rung: drop one idle cache (swappage_off.cpp) -----------------
    reset();
    H.clock = 0;
    int pg1 = make(9000, RHEAP_MH_PAGEABLE, 51);
    int c1 = make(6000, RHEAP_MH_DISCARDABLE, 53);
    H.clock = 3000;
    ck(rheap_mh_discard_idle(&H, 5000) == 0, "a cache used 3 s ago is not dropped with a 5 s rule");
    H.clock = 10000;
    {
        void *p = rheap_mh_lock(&H, c1);
        ck(rheap_mh_discard_idle(&H, 5000) == 0, "nor one that is locked");
        rheap_mh_unlock(&H, c1);
    }
    H.clock = 20000;
    uint32_t fr = H.free_bytes;
    ck(rheap_mh_discard_idle(&H, 5000) == 6000 && rheap_mh_state(&H, c1) == RHEAP_MH_GONE,
       "an idle cache is dropped, its size returned");
    ck(H.free_bytes > fr + 6000 && rheap_mh_lock(&H, c1) == nullptr, "its block is free and it gives nothing");
    ck(rheap_mh_discard_idle(&H, 5000) == 0 && intact(pg1, 51), "and a pageable block is never dropped");
    ok_heap(&H, "after dropping a cache");
    rheap_mh_free(&H, c1);

    // --- caches are discarded, first --------------------------------------------------------
    reset();
    H.clock = 0;
    int pa = make(9000, RHEAP_MH_PAGEABLE, 31);
    int ca = make(6000, RHEAP_MH_DISCARDABLE, 37);
    H.clock = 60000;
    ck(pager_pick(&P, 0, 0, &disc, &bytes) == ca && disc, "a cache goes before anything that must be written");
    ck(pager_discard(&P, ca) == 6000 && S.writes == 0, "discarding writes nothing");
    ck(rheap_mh_state(&H, ca) == RHEAP_MH_GONE && pager_in(&P, ca) == PAGER_IN_LOST,
       "a discarded block is GONE; asking for it back says so");
    ck(pager_discard(&P, pa) == 0, "a pageable block is not discarded");
    ck(pager_pick(&P, 0, 0, &disc, &bytes) == pa && !disc, "then the pageable one is next");
    rheap_mh_free(&H, ca);
    {
        void *p = rheap_mh_lock(&H, pa);
        ck(pager_pick(&P, 0, 0, &disc, &bytes) == 0, "a locked block is never picked");
        RheapOut o2;
        ck(rheap_mh_out_begin(&H, pa, 1, &o2) == nullptr, "nor begun");
        rheap_mh_unlock(&H, pa);
        (void)p;
    }
    // Least recently used first.
    int old1 = make(3000, RHEAP_MH_PAGEABLE, 41);
    H.clock = 70000;
    int new1 = make(3000, RHEAP_MH_PAGEABLE, 43);
    H.clock = 200000;
    (void)new1;
    ck(pager_pick(&P, 0, 0, &disc, &bytes) == pa, "the one untouched longest goes first");
    ck(pager_out(&P, pa) == 9000, "out");
    ck(pager_pick(&P, 0, 0, &disc, &bytes) == old1, "then the next oldest");
    ok_heap(&H, "end");

    printf("pager_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
