// When a package is unloaded (core/residency.cpp) and how a sandbox is found
// when memory is short (core/sbxladder.cpp).
//
// The two mistakes that matter: unloading a package somebody is using (its code
// freed under a running task), and a package running without its sandbox because
// the heap was fragmented and nobody was asked.

#include "residency.h"
#include "sbxladder.h"
#include "pkgcache.h"
#include <stdio.h>
#include <string.h>

static int checks = 0, fails = 0;
static void ck(bool c, const char *m) {
    checks++; if (!c) { fails++; printf("  FAIL: %s\n", m); }
}

static ResState base(void) {
    ResState s;
    memset(&s, 0, sizeof(s));
    s.can_reload = true;
    s.has_commands = true;
    s.last_used_ms = 1000;
    s.bytes = 4096;
    return s;
}

// --- a fake board for the ladder ----------------------------------------------
struct Fake {
    int  free_kb;          // what the heap has in one piece
    int  need_kb;          // what the sandbox needs
    int  pool_kb;          // held by the pool
    int  idle_pkgs[4];     // sizes of idle packages, 0 = none
    int  pageable[4];      // idle memory Swap.Auto could page out, 0 = none
    bool person;
    bool says_yes;
    int  asked, allocs, reclaims, evicts;
    char order[32];
    int  on;
};
static void note(Fake *f, char c) { if (f->on < 31) { f->order[f->on++] = c; f->order[f->on] = 0; } }
static bool f_alloc(void *c) { Fake *f = (Fake *)c; f->allocs++; note(f, 'a'); return f->free_kb >= f->need_kb; }
static uint32_t f_reclaim(void *c) {
    Fake *f = (Fake *)c; f->reclaims++; note(f, 'p');
    uint32_t g = (uint32_t)f->pool_kb; f->free_kb += f->pool_kb; f->pool_kb = 0; return g * 1024;
}
static uint32_t f_evict(void *c) {
    Fake *f = (Fake *)c; f->evicts++; note(f, 'e');
    for (int i = 0; i < 4; i++)
        if (f->idle_pkgs[i]) { int g = f->idle_pkgs[i]; f->idle_pkgs[i] = 0; f->free_kb += g; return (uint32_t)g * 1024; }
    return 0;
}
static bool f_page(void *c) {
    Fake *f = (Fake *)c; note(f, 'o');
    for (int i = 0; i < 4; i++)
        if (f->pageable[i]) { f->free_kb += f->pageable[i]; f->pageable[i] = 0; return true; }
    return false;
}
static SbxAsk f_who(void *c) { return ((Fake *)c)->person ? SBX_ASK_PERSON : SBX_ASK_NOBODY; }
static bool f_ask(void *c) { Fake *f = (Fake *)c; f->asked++; note(f, '?'); return f->says_yes; }
static SbxOutcome run(Fake *f) {
    SbxSteps st{f, f_alloc, f_reclaim, f_evict, f_who, f_ask, f_page};
    return sbx_obtain(&st);
}
static Fake fake(int free_kb) { Fake f; memset(&f, 0, sizeof(f)); f.free_kb = free_kb; f.need_kb = 24; return f; }

int main(void) {
    // --- the package cache's budget (core/pkgcache.h) -------------------------
    {
        CacheMem m{400000, 300000, 250000, 0, 0};          // a quiet Pico 2
        ck(cache_may_keep(&m, 10000), "cache: a small package is kept while memory is plentiful");
        ck(!cache_may_keep(&m, 400000 / 8 + 1), "cache: never more than an eighth of the heap");
        ck(cache_could_keep(400000, 400000 / 8) && !cache_could_keep(400000, 400000 / 8 + 1),
           "cache: a package over an eighth of the heap is never kept, so needs no fresh-start copy");
        m.cached_bytes = 45000;
        ck(!cache_may_keep(&m, 6000), "cache: the share counts what is already cached");
        m.cached_bytes = 0; m.cached_count = CACHE_MAX_PKGS;
        ck(!cache_may_keep(&m, 100), "cache: at most CACHE_MAX_PKGS packages");
        m.cached_count = 0; m.heap_free = 400000 / 3 - 1;
        ck(!cache_may_keep(&m, 100), "cache: not kept when free memory is under a third");
        m.heap_free = 300000; m.heap_largest = 400000 / 4 - 1;
        ck(!cache_may_keep(&m, 100), "cache: not kept when the largest block is under a quarter");
        m.heap_total = 0;
        ck(!cache_may_keep(&m, 100), "cache: nothing kept on a heap it cannot measure");

        CacheMem t{400000, 300000, 250000, 10000, 1};
        ck(!cache_must_trim(&t), "trim: not while memory is fine");
        t.heap_free = 400000 / 4 - 1;
        ck(cache_must_trim(&t), "trim: once free memory is under a quarter");
        t.heap_free = 120000;                              // between trim and keep
        ck(!cache_must_trim(&t), "trim: not between the two limits (no flapping)");
        CacheMem k{400000, 120000, 250000, 0, 0};
        ck(!cache_may_keep(&k, 100), "...where nothing new is kept either");
        t.heap_largest = 400000 / 6 - 1;
        ck(cache_must_trim(&t), "trim: once the largest block is under a sixth");
        t.heap_largest = 250000; t.cached_bytes = 400000 / 8 + 1;
        ck(cache_must_trim(&t), "trim: when the cache is over its share");
        t.cached_bytes = 10000; t.cached_count = 0;
        ck(!cache_must_trim(&t), "trim: nothing to trim in an empty cache");

        uint8_t d[16] = {1, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        ck(cache_snapshot_len(d, 16) == 3, "snapshot: the zero tail is left off");
        uint8_t z[8] = {0};
        ck(cache_snapshot_len(z, 8) == 0, "snapshot: an all-zero half needs nothing");
        d[15] = 1;
        ck(cache_snapshot_len(d, 16) == 16, "snapshot: a non-zero last byte keeps it all");
    }

    // --- after a use -------------------------------------------------------------
    {
        ResState s = base();
        s.on_demand_flag = true;
        ck(res_after_use(&s), "an on-demand package goes as soon as its command returns");
        s.in_use = true;
        ck(!res_after_use(&s), "not while something is using it (a task, a spawn not yet started)");
        s.in_use = false; s.resident_flag = true;
        ck(!res_after_use(&s), "never one that asked to stay resident");
        s.resident_flag = false; s.can_reload = false;
        ck(!res_after_use(&s), "never one whose commands could not be remembered");
        s.has_commands = false;
        ck(res_after_use(&s), "one with no commands at all (it only had a task) goes when unused");
        ResState plain = base();
        ck(!res_after_use(&plain), "a package with no flag is not unloaded the moment its command returns");
    }

    // --- quiet time --------------------------------------------------------------
    {
        ResState s = base();
        ck(!res_idle_due(&s, 1000 + RES_IDLE_MS - 1), "no flag: kept until the idle time has passed");
        ck(res_idle_due(&s, 1000 + RES_IDLE_MS), "no flag: unloaded once it has");
        s.in_use = true;
        ck(!res_idle_due(&s, 1000 + 10 * RES_IDLE_MS), "an idle-looking package with a task in it stays");
        s.in_use = false; s.resident_flag = true;
        ck(!res_idle_due(&s, 1000 + 10 * RES_IDLE_MS), "RPC_APP_F_RESIDENT stays for ever");
        ResState d = base();
        d.on_demand_flag = true;
        ck(res_idle_due(&d, 1000), "an on-demand package whose release was refused goes at the next sweep");
        ResState w = base();
        w.last_used_ms = 0xFFFFFFFFu - 100u;
        ck(!res_idle_due(&w, 50u), "the idle time is wrap-safe (151 ms across the wrap is not 20 s)");
        ck(res_idle_due(&w, RES_IDLE_MS), "and expires across the wrap too");
        ResState t = base();
        t.has_commands = false; t.can_reload = false; t.in_use = true;
        ck(!res_idle_due(&t, 1000), "a package kept only for its task stays while the task runs");
        t.in_use = false;
        ck(res_idle_due(&t, 1000), "and goes at the next sweep once the task has ended");
    }

    // --- choosing a victim -------------------------------------------------------
    {
        ResState t[4] = {base(), base(), base(), base()};
        t[0].last_used_ms = 5000;
        t[1].last_used_ms = 2000;  t[1].in_use = true;       // oldest, but busy
        t[2].last_used_ms = 3000;
        t[3].last_used_ms = 3000;  t[3].bytes = 9000;         // same age, larger
        ck(res_pick_victim(t, 4, 6000) == 3, "least recently used first, larger first among equals, never a busy one");
        t[3].resident_flag = true;
        ck(res_pick_victim(t, 4, 6000) == 2, "a resident package is never picked");
        t[0].in_use = t[2].in_use = true;
        ck(res_pick_victim(t, 4, 6000) == -1, "nothing evictable: -1");
        ck(res_pick_victim(t, 0, 6000) == -1, "an empty table: -1");
    }

    // --- the sandbox ladder ------------------------------------------------------
    {
        Fake f = fake(30);
        ck(run(&f) == SBX_BOXED && !strcmp(f.order, "a"), "room already: allocated, nothing else touched");

        f = fake(10); f.pool_kb = 20;
        ck(run(&f) == SBX_BOXED && !strcmp(f.order, "apa"), "the pool is given back first, then it fits");

        f = fake(10); f.idle_pkgs[0] = 6; f.idle_pkgs[1] = 9;
        ck(run(&f) == SBX_BOXED && !strcmp(f.order, "apeaea"),
           "idle packages are unloaded one at a time, trying after each");
        ck(f.asked == 0, "and nobody is asked when making room worked");

        f = fake(10); f.person = true; f.says_yes = false;
        ck(run(&f) == SBX_REFUSED && f.asked == 1, "no room, a person says no (or just Enter): refused");

        f = fake(10); f.person = true; f.says_yes = true;
        ck(run(&f) == SBX_UNBOXED_ASKED && !strcmp(f.order, "apeo?"),
           "no room, a person says yes: runs without, and only after everything else was tried");

        // Swap.Auto's rung: after the idle packages (which cost no flash to bring
        // back), before anyone is asked; a step at a time, trying after each.
        f = fake(10); f.idle_pkgs[0] = 4; f.pageable[0] = 6; f.pageable[1] = 5; f.person = true;
        ck(run(&f) == SBX_BOXED && !strcmp(f.order, "apeaeoaoa"),
           "idle memory is paged out after the packages, a block at a time, and it fits");
        ck(f.asked == 0, "so nobody is asked to run it without its sandbox");
        f = fake(10); f.pageable[0] = 40;
        ck(run(&f) == SBX_BOXED && f.order[3] == 'o', "with no idle package, paging is the next thing tried");

        f = fake(10); f.person = false; f.says_yes = true;
        ck(run(&f) == SBX_REFUSED && f.asked == 0,
           "nobody to ask (link EXEC, a script, a service, a job): refused, never run without");

        SbxSteps bare{nullptr, f_alloc, nullptr, nullptr, nullptr, nullptr};
        Fake g = fake(10);
        bare.ctx = &g;
        ck(sbx_obtain(&bare) == SBX_REFUSED, "with no way to ask at all: refused");

        // An evict that claims progress for ever is bounded.
        struct Liar { static uint32_t ev(void *) { return 1; } static bool no(void *) { return false; } };
        SbxSteps lie{nullptr, Liar::no, nullptr, Liar::ev, nullptr, nullptr};
        ck(sbx_obtain(&lie) == SBX_REFUSED, "an evict step that never runs out still ends");
        struct PLiar { static bool pg(void *) { return true; } };
        SbxSteps plie{nullptr, Liar::no, nullptr, nullptr, nullptr, nullptr, PLiar::pg};
        ck(sbx_obtain(&plie) == SBX_REFUSED, "a page-out step that never runs out still ends");
    }

    // --- the answer --------------------------------------------------------------
    ck(sbx_answer_is_yes("y") && sbx_answer_is_yes("Y") && sbx_answer_is_yes("yes") &&
       sbx_answer_is_yes("YES") && sbx_answer_is_yes(" yes "), "y and yes, any case, spaces around");
    ck(!sbx_answer_is_yes("") && !sbx_answer_is_yes(nullptr), "Enter alone is No");
    ck(!sbx_answer_is_yes("n") && !sbx_answer_is_yes("no") && !sbx_answer_is_yes("yess") &&
       !sbx_answer_is_yes("ye") && !sbx_answer_is_yes("y y") && !sbx_answer_is_yes("yes please"),
       "anything else is No");
    ck(!sbx_answer_is_yes("\x03"), "Ctrl+C is No");

    printf("  residency: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
