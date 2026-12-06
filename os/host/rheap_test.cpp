// The heap (core/rheap): what it promises, checked against every invariant
// after every operation.
//
// The promises that matter: a block is never handed out twice or overlapping
// another; what a caller writes into a block is still there when it frees it;
// small blocks come from the bottom and large ones from the top, so the free
// middle stays in one piece; a freed block next to the middle joins it; and a
// movable block moves with its contents intact while every user reaches it
// through its handle.
#include "../core/rheap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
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

static uint32_t rnd_state = 12345;
static uint32_t rnd(void) { rnd_state = rnd_state * 1103515245u + 12345u; return rnd_state >> 8; }

struct Live { uint8_t *p; uint32_t n; uint8_t tag; };

static void fill(Live &l) { memset(l.p, l.tag, l.n); }
static bool intact(const Live &l) {
    for (uint32_t i = 0; i < l.n; i++) if (l.p[i] != l.tag) return false;
    return true;
}

alignas(8) static uint8_t mem[256 * 1024 + 13];

int main(void) {
    printf("rheap_test - the heap: invariants, placement, movable blocks\n");
    RHeap h;

    // --- a fresh heap is one free block ------------------------------------------
    ck(rheap_init(&h, mem + 3, 64 * 1024, 2048), "a heap starts on an unaligned buffer");
    ok_heap(&h, "fresh");
    RheapStats st;
    rheap_stats(&h, &st);
    ck(st.free == st.total && st.wilderness == st.total, "all of it free, all of it the wilderness");
    ck(rheap_largest(&h) == st.total - 4, "the largest request is all of it but a header");
    ck(!rheap_init(&h, mem, 40, 2048), "a buffer too small to be a heap is refused");

    // --- placement: small low, large high --------------------------------------------
    rheap_init(&h, mem, 64 * 1024, 2048);
    uint8_t *s1 = (uint8_t *)rheap_alloc(&h, 40);
    uint8_t *L1 = (uint8_t *)rheap_alloc(&h, 8000);
    uint8_t *s2 = (uint8_t *)rheap_alloc(&h, 100);
    uint8_t *L2 = (uint8_t *)rheap_alloc(&h, 3000);
    ck(s1 && L1 && s2 && L2, "four blocks");
    ck(((uintptr_t)s1 & 7u) == 0 && ((uintptr_t)L1 & 7u) == 0, "eight-byte aligned");
    ck(s1 < s2 && s2 < L2 && L2 < L1, "small ones climb from the bottom, large ones descend from the top");
    ck(s1 < mem + 64 && L1 + 8000 > mem + 64 * 1024 - 64, "at the very ends");
    ok_heap(&h, "after four");
    rheap_stats(&h, &st);
    ck(st.largest + 4 == st.wilderness && st.low_holes == 0 && st.high_holes == 0,
       "the free space is one piece between them");
    // Freeing an inner large block leaves a hole on the high side; the next
    // large block of a size that fits goes into it, not into the middle.
    rheap_free(&h, L1);
    ok_heap(&h, "after freeing the top block");
    rheap_stats(&h, &st);
    ck(st.high_holes > 0, "the topmost large block's space is a hole above the second");
    uint8_t *L3 = (uint8_t *)rheap_alloc(&h, 6000);
    ck(L3 > L2, "the next large block fills the hole above, not the middle");
    rheap_free(&h, L2);
    ok_heap(&h, "after freeing the inner large block");
    rheap_stats(&h, &st);
    ck(st.high_holes == 0, "a block freed next to the middle joins it");
    rheap_free(&h, L3); rheap_free(&h, s1); rheap_free(&h, s2);
    rheap_stats(&h, &st);
    ck(st.free == st.total && st.wilderness == st.total, "everything freed is one block again");
    ok_heap(&h, "empty again");

    // A small block freed among others leaves a low hole that the next small
    // request of a size that fits takes, before the middle.
    std::vector<uint8_t *> sm;
    for (int i = 0; i < 10; i++) sm.push_back((uint8_t *)rheap_alloc(&h, 64));
    rheap_free(&h, sm[4]);
    uint8_t *again = (uint8_t *)rheap_alloc(&h, 60);
    ck(again == sm[4], "a hole is reused before the wilderness is touched");
    for (int i = 0; i < 10; i++) rheap_free(&h, i == 4 ? again : sm[i]);
    ok_heap(&h, "after the small ones");

    // --- running out -------------------------------------------------------------------
    rheap_init(&h, mem, 16 * 1024, 2048);
    std::vector<void *> all;
    for (;;) { void *p = rheap_alloc(&h, 500); if (!p) break; all.push_back(p); }
    ck(all.size() >= 30, "fills");
    ck(rheap_alloc(&h, 500) == nullptr, "a full heap says no");
    ck(rheap_alloc(&h, 0x7FFFFFFFu) == nullptr && rheap_alloc(&h, 0xFFFFFFFFu) == nullptr,
       "an absurd request says no rather than wrapping");
    // A large request falls back to the low side's holes when the high side has none.
    rheap_free(&h, all[3]); rheap_free(&h, all[4]); rheap_free(&h, all[5]);
    void *big = rheap_alloc(&h, 1400);
    ck(big != nullptr, "a request fits a low hole when nothing else does");
    ok_heap(&h, "after the fallback");
    rheap_free(&h, big);
    for (size_t i = 0; i < all.size(); i++) if (i < 3 || i > 5) rheap_free(&h, all[i]);
    rheap_stats(&h, &st);
    ck(st.free == st.total, "and all of it comes back");

    // --- a heap that was once full gets its middle back --------------------------
    // Large blocks until nothing is left: the wilderness is used up. Free all but
    // one. The biggest free block must be the middle again, and a
    // small block must go to the bottom, not into the top side's space.
    rheap_init(&h, mem, 64 * 1024, 2048);
    std::vector<void *> bigs;
    for (;;) { void *p = rheap_alloc(&h, 3000); if (!p) break; bigs.push_back(p); }
    rheap_stats(&h, &st);
    ck(bigs.size() > 10 && st.wilderness < 3008, "large blocks can use the whole heap, middle and all");
    // The one kept is the last, next to what is left of the middle, so nothing
    // freed above it can reach the middle by merging.
    size_t keep = bigs.size() - 1;
    for (size_t i = 0; i < bigs.size(); i++) if (i != keep) rheap_free(&h, bigs[i]);
    ok_heap(&h, "after freeing all but one");
    rheap_stats(&h, &st);
    ck(st.wilderness >= st.largest + 4, "the largest free block is the middle again");
    ck(st.low_holes + st.high_holes + st.wilderness == st.free, "and the rest is on one side or the other");
    uint8_t *tiny = (uint8_t *)rheap_alloc(&h, 64);
    ck(tiny && tiny < (uint8_t *)bigs[keep], "a small block goes to the bottom, below what is left");
    rheap_free(&h, tiny);
    rheap_free(&h, bigs[keep]);
    rheap_stats(&h, &st);
    ck(st.free == st.total && st.wilderness == st.total, "and everything comes back as one");
    ok_heap(&h, "after the full heap");

    // --- resize in place -----------------------------------------------------------------
    rheap_init(&h, mem, 32 * 1024, 2048);
    uint8_t *a = (uint8_t *)rheap_alloc(&h, 1000);
    uint8_t *pin = (uint8_t *)rheap_alloc(&h, 16);
    memset(a, 7, 1000);
    ck(rheap_resize(&h, a, 32), "shrinking never moves (memfrag relies on it)");
    ck(a[0] == 7 && a[31] == 7, "and keeps what was there");
    ok_heap(&h, "after a shrink");
    ck(rheap_resize(&h, a, 900), "growing back into its own freed tail works in place");
    ck(!rheap_resize(&h, a, 2000), "growing past the next used block cannot happen in place");
    ok_heap(&h, "after the refused grow");
    rheap_free(&h, pin);
    ck(rheap_resize(&h, a, 2000), "it can once the block after it is free");
    ck(rheap_usable(&h, a) >= 2000, "and the block is that big");
    ok_heap(&h, "after a grow into the wilderness");
    rheap_free(&h, a);
    rheap_stats(&h, &st);
    ck(st.free == st.total, "everything back after resizing");

    // --- random: every invariant, every step, every byte ------------------------------
    for (int round = 0; round < 3; round++) {
        uint32_t size = round == 2 ? 96 * 1024 : 256 * 1024;
        rheap_init(&h, mem + round, size, round == 1 ? 4096 : 2048);
        std::vector<Live> live;
        bool bad_data = false, overlap = false;
        int ops = 0, refused = 0;
        for (int i = 0; i < 40000; i++) {
            uint32_t r = rnd() % 100;
            if (r < 52 || live.empty()) {
                uint32_t n = (rnd() % 10 < 8) ? 1 + rnd() % 300 : 1 + rnd() % 20000;
                uint8_t *p = (uint8_t *)rheap_alloc(&h, n);
                if (!p) { refused++; continue; }
                if (((uintptr_t)p & 7u) || p < mem || p + n > mem + sizeof(mem)) overlap = true;
                Live l{p, n, (uint8_t)(1 + rnd() % 250)};
                fill(l);
                live.push_back(l);
            } else if (r < 90) {
                uint32_t k = rnd() % live.size();
                if (!intact(live[k])) bad_data = true;
                rheap_free(&h, live[k].p);
                live[k] = live.back(); live.pop_back();
            } else {
                uint32_t k = rnd() % live.size();
                uint32_t n = 1 + rnd() % 3000;
                if (rheap_resize(&h, live[k].p, n)) {
                    uint32_t keep = n < live[k].n ? n : live[k].n;
                    for (uint32_t j = 0; j < keep; j++) if (live[k].p[j] != live[k].tag) { bad_data = true; break; }
                    live[k].n = n;
                    fill(live[k]);
                }
            }
            ops++;
            if ((i & 63) == 0) {
                const char *e = rheap_check(&h);
                if (e) { printf("  FAIL: round %d op %d: %s\n", round, i, e); fails++; break; }
            }
        }
        checks++;
        ok_heap(&h, "after the random run");
        ck(!overlap, "every block is aligned and inside the heap");
        ck(!bad_data, "every block kept what was written into it");
        // Blocks must not overlap: sort and compare.
        std::vector<std::pair<uint8_t *, uint32_t>> v;
        for (auto &l : live) v.push_back({l.p, l.n});
        std::sort(v.begin(), v.end());
        bool ov = false;
        for (size_t i = 1; i < v.size(); i++) if (v[i - 1].first + v[i - 1].second > v[i].first) ov = true;
        ck(!ov, "no two live blocks overlap");
        for (auto &l : live) rheap_free(&h, l.p);
        rheap_stats(&h, &st);
        ck(st.free == st.total && st.wilderness == st.total, "a random run ends with one free block");
        printf("  round %d: %d operations, %d refused for space\n", round, ops, refused);
    }

    // --- movable blocks -----------------------------------------------------------------
    rheap_init(&h, mem, 64 * 1024, 2048);
    // Three large blocks from the top: an ordinary one, a movable one under it,
    // an ordinary one under that. Free the top one: there is now a hole above
    // the movable block, and the compactor should move it up into the hole so
    // its old space joins the middle... except the block under it is in the way;
    // free that too and the old space joins the wilderness.
    uint8_t *top = (uint8_t *)rheap_alloc(&h, 9000);
    int m = rheap_mh_alloc(&h, 8000);
    uint8_t *under = (uint8_t *)rheap_alloc(&h, 3000);
    ck(top && m > 0 && under, "a movable block between two ordinary ones");
    uint8_t *mp = (uint8_t *)rheap_mh_lock(&h, m);
    ck(mp && mp < top && mp > under, "placed as a large block is, between them");
    for (int i = 0; i < 8000; i++) mp[i] = (uint8_t)(i * 7);
    rheap_mh_unlock(&h, m);
    ok_heap(&h, "with a movable block");
    ck(rheap_compact_step(&h) == 0, "nothing to move when there is no hole further out");
    rheap_free(&h, top);
    rheap_free(&h, under);
    rheap_stats(&h, &st);
    uint32_t before_largest = st.largest;
    ck(st.high_holes > 0, "freeing the top block left a hole above the movable one");
    rheap_mh_lock(&h, m);
    ck(rheap_compact_step(&h) == 0, "a locked block never moves");
    rheap_mh_unlock(&h, m);
    ck(rheap_compact_step(&h) > 0, "unlocked, it moves into the hole");
    ok_heap(&h, "after the move");
    uint8_t *mp2 = (uint8_t *)rheap_mh_lock(&h, m);
    ck(mp2 > mp, "further from the middle than it was");
    bool same = true;
    for (int i = 0; i < 8000; i++) if (mp2[i] != (uint8_t)(i * 7)) { same = false; break; }
    ck(same, "with every byte it held");
    rheap_mh_unlock(&h, m);
    rheap_stats(&h, &st);
    ck(st.largest > before_largest && st.high_holes == 0, "and its old space joined the middle");
    ck(rheap_compact_step(&h) == 0, "after which there is nothing more to do");
    ck(rheap_mh_size(&h, m) == 8000, "its size is exactly what was asked for, wherever the contents are");
    rheap_mh_free(&h, m);
    ck(rheap_mh_lock(&h, m) == nullptr, "a freed handle gives nothing");
    rheap_stats(&h, &st);
    ck(st.free == st.total, "all back after the movable block is freed");
    ok_heap(&h, "after freeing it");

    // Many movable blocks interleaved with pinned ones, at random, compacted to
    // a standstill: every handle still reaches its own bytes, and nothing moves
    // for ever (a pinned block between two holes cannot be helped).
    rheap_init(&h, mem, 200 * 1024, 2048);
    std::vector<void *> pinned;
    int ids[RHEAP_NHANDLE] = {0};
    uint8_t tags[RHEAP_NHANDLE] = {0};
    for (int i = 0; i < RHEAP_NHANDLE; i++) {
        ids[i] = rheap_mh_alloc(&h, 2500 + rnd() % 3000);
        tags[i] = (uint8_t)(i + 1);
        uint8_t *p = (uint8_t *)rheap_mh_lock(&h, ids[i]);
        memset(p, tags[i], rheap_mh_size(&h, ids[i]));
        rheap_mh_unlock(&h, ids[i]);
        pinned.push_back(rheap_alloc(&h, 2100 + rnd() % 2000));
    }
    ck(rheap_mh_alloc(&h, 3000) == 0, "the handle table has a limit and says so");
    for (size_t i = 0; i < pinned.size(); i += 2) { rheap_free(&h, pinned[i]); pinned[i] = nullptr; }
    for (int i = 0; i < RHEAP_NHANDLE; i += 3) { rheap_mh_free(&h, ids[i]); ids[i] = 0; }
    int moves = 0;
    while (rheap_compact_step(&h) && moves < 1000) { moves++; ok_heap(&h, "during compaction"); }
    ck(moves < 1000, "compaction comes to a stop");
    bool all_same = true;
    for (int i = 0; i < RHEAP_NHANDLE; i++) {
        if (!ids[i]) continue;
        uint8_t *p = (uint8_t *)rheap_mh_lock(&h, ids[i]);
        uint32_t n = rheap_mh_size(&h, ids[i]);
        for (uint32_t j = 0; j < n; j++) if (p[j] != tags[i]) { all_same = false; break; }
        rheap_mh_unlock(&h, ids[i]);
    }
    ck(all_same, "every handle reaches its own bytes after the moves");
    for (int i = 0; i < RHEAP_NHANDLE; i++) if (ids[i]) rheap_mh_free(&h, ids[i]);
    for (void *p : pinned) rheap_free(&h, p);
    rheap_stats(&h, &st);
    ck(st.free == st.total, "and everything comes back");

    // Where nothing pinned is in the way, compaction gathers every hole into the
    // middle. From the top: a pinned block, then movable blocks with transient
    // ones between them; the transient ones go, leaving holes between the
    // movable ones.
    rheap_init(&h, mem, 200 * 1024, 2048);
    void *P = rheap_alloc(&h, 5000);
    int mv[6]; void *tmp[6];
    for (int i = 0; i < 6; i++) {
        tmp[i] = rheap_alloc(&h, 3000 + 700 * i);
        mv[i] = rheap_mh_alloc(&h, 2600 + 300 * i);
        uint8_t *p = (uint8_t *)rheap_mh_lock(&h, mv[i]);
        memset(p, 0x40 + i, rheap_mh_size(&h, mv[i]));
        rheap_mh_unlock(&h, mv[i]);
    }
    void *low = rheap_alloc(&h, 100);      // and something on the low side
    for (int i = 0; i < 6; i++) rheap_free(&h, tmp[i]);
    rheap_stats(&h, &st);
    uint32_t pieces_before = st.free_blocks, largest_before = st.largest;
    moves = 0;
    while (rheap_compact_step(&h) && moves < 1000) { moves++; ok_heap(&h, "while gathering"); }
    rheap_stats(&h, &st);
    ck(moves > 0 && moves < 1000, "the movable blocks move, and then stop");
    ck(st.high_holes == 0 && st.free_blocks == 1, "every hole on the high side joined the middle");
    ck(st.largest > largest_before + 20000, "so the largest block grew by all of them");
    all_same = true;
    for (int i = 0; i < 6; i++) {
        uint8_t *p = (uint8_t *)rheap_mh_lock(&h, mv[i]);
        uint32_t n = rheap_mh_size(&h, mv[i]);
        for (uint32_t j = 0; j < n; j++) if (p[j] != 0x40 + i) { all_same = false; break; }
        rheap_mh_unlock(&h, mv[i]);
    }
    ck(all_same, "each movable block reached through its handle holds its own bytes");
    printf("  gathering: %d moves, free pieces %u -> %u, largest %u -> %u B\n", moves,
           pieces_before, st.free_blocks, largest_before, st.largest);
    for (int i = 0; i < 6; i++) rheap_mh_free(&h, mv[i]);
    rheap_free(&h, P); rheap_free(&h, low);
    ok_heap(&h, "at the end");

    printf("rheap_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
