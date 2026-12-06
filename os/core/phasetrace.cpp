#include "phasetrace.h"

#include <stdlib.h>
#include <string.h>

static PtHooks g_hooks;

// The owner is written last when a trace starts and first when it stops, and
// every reader checks it before touching anything else: a note from another
// core either sees no owner, or sees a complete table.
static volatile int g_owner = -1;
static PtEntry     *g_e;
static uint32_t     g_n, g_dropped, g_t0;

void pt_set_hooks(const PtHooks *h) { if (h) g_hooks = *h; }

bool pt_start(void) {
    if (!g_hooks.now_us || !g_hooks.self) return false;
    if (g_owner != -1 || g_e) return false;
    PtEntry *e = (PtEntry *)malloc(sizeof(PtEntry) * PT_MAX_ENTRIES);
    if (!e) return false;
    g_e = e;
    g_n = 0;
    g_dropped = 0;
    g_t0 = g_hooks.now_us();
    __atomic_thread_fence(__ATOMIC_RELEASE);
    g_owner = g_hooks.self();
    return true;
}

static bool same(const char *a, const char *b) {
    for (unsigned i = 0; i + 1 < PT_WHAT_MAX; i++) {
        if (a[i] != b[i]) return false;
        if (!a[i]) return true;
    }
    return true;
}

void pt_note(const char *what) {
    if (g_owner == -1 || !what) return;
    if (!g_hooks.self || g_hooks.self() != g_owner) return;
    uint32_t t = g_hooks.now_us() - g_t0;
    if (g_n && same(g_e[g_n - 1].what, what)) {
        g_e[g_n - 1].repeats++;
        g_e[g_n - 1].last_us = t;
        return;
    }
    if (g_n >= PT_MAX_ENTRIES) { g_dropped++; return; }
    PtEntry *e = &g_e[g_n];
    unsigned k = 0;
    while (k + 1 < PT_WHAT_MAX && what[k]) { e->what[k] = what[k]; k++; }
    e->what[k] = 0;
    e->t_us = t;
    e->last_us = t;
    e->repeats = 1;
    g_n++;
}

void pt_stop(void) {
    if (!g_hooks.self || g_owner != g_hooks.self()) return;
    g_owner = -1;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

uint32_t pt_count(void) { return g_e ? g_n : 0; }
const PtEntry *pt_at(uint32_t i) { return (g_e && i < g_n) ? &g_e[i] : nullptr; }
uint32_t pt_dropped(void) { return g_dropped; }

void pt_free(void) {
    if (g_owner != -1) return;          // stop first
    free(g_e);
    g_e = nullptr;
    g_n = 0;
}
