// The heap on the RP2040 and RP2350: core/rheap in place of newlib's allocator.
//
// Every allocation in the image reaches newlib's reentrant layer: malloc,
// calloc, realloc and free (which the SDK's pico_malloc wraps with its mutex)
// call _malloc_r, _calloc_r, _realloc_r and _free_r, and newlib's own code
// (stdio's FILE table, strdup) calls those directly. Defining the four here
// replaces newlib's allocator outright: its mallocr.o is never linked, so there
// is no second heap on sbrk. If something ever pulls newlib's allocator back in
// (memalign, mallinfo, malloc_stats), the link fails on the duplicate _malloc_r,
// which is the right way for that to show up.
//
// The arena is everything between the end of the static data and the main
// stack's limit, the same span sbrk handed out, taken whole at the first
// allocation.
//
// LOCKING. A hardware spinlock with interrupts masked, held only inside rheap's
// calls (a few list operations; a compaction move copies one block). It covers
// both cores, interrupts, and newlib's direct calls, which never went through
// pico_malloc's mutex. It is the SDK's PICO_SPINLOCK_ID_OS1: set aside for an
// OS, so nothing claims it at run time, and it needs no initialisation before
// the first allocation, which happens before main. Nothing inside it allocates,
// logs or takes another lock.
//
// The ESP32-S3 keeps ESP-IDF's heap (kernel.cpp): its RAM is several regions
// and the PSRAM, which this allocator does not model.
#include "rheap.h"
#include "pager.h"
#include "kernel.h"

#include <errno.h>
#include <reent.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#include "pico/stdlib.h"
#include "hardware/sync.h"

// Allocations this size and over are placed from the top of the heap. From the
// board traces (tools/heaptrace.py report): see RHEAP_LARGE_MIN_DEFAULT's note
// in rheap.h for what lands on each side.
#ifndef RPC_HEAP_LARGE_MIN
#define RPC_HEAP_LARGE_MIN RHEAP_LARGE_MIN_DEFAULT
#endif

extern "C" char __StackLimit, end;

static RHeap g_heap;
static bool  g_ready;
// What compaction costs: the time each step held the lock (with interrupts
// masked), the worst and the total, and how many steps found nothing to do.
static uint32_t g_cmp_worst_us, g_cmp_total_us, g_cmp_moves, g_cmp_idle, g_cmp_idle_worst_us;

static spin_lock_t *heap_lock(void) { return spin_lock_instance(PICO_SPINLOCK_ID_OS1); }

#if defined(PICO_RP2040) && PICO_RP2040
#define HEAP_HELD_INLINE
#else
#define HEAP_HELD_INLINE __attribute__((always_inline))
#endif

struct HeapHeld {
    uint32_t irq;
    // Inline on every path of an -O3 image (RP2350), as it was before the cold
    // paging calls below made the compiler outline it and every malloc pay for
    // the call. The RP2040 images are -Os and always had it outlined.
    HEAP_HELD_INLINE HeapHeld()  : irq(spin_lock_blocking(heap_lock())) {
        if (!g_ready) {
            rheap_init(&g_heap, &end, (uint32_t)(&__StackLimit - &end), RPC_HEAP_LARGE_MIN);
            g_ready = true;
        }
    }
    ~HeapHeld() { spin_unlock(heap_lock(), irq); }
};

// One step, timed. Called with the lock held.
//
// DEVICE-UNCONFIRMED: a block actually moving. rheap_test proves the moves
// (contents intact, handles updated, only unlocked blocks, only when free space
// joins up); on the boards only the cost of looking was seen (10 to 32 us a
// tick, no move on the traced workload or the memfrag-and-htop setup).
static uint32_t step_locked(void) {
    uint32_t t0 = time_us_32();
    uint32_t moved = rheap_compact_step(&g_heap);
    uint32_t dt = time_us_32() - t0;
    if (moved) {
        g_cmp_moves++;
        g_cmp_total_us += dt;
        if (dt > g_cmp_worst_us) g_cmp_worst_us = dt;
    } else {
        g_cmp_idle++;
        if (dt > g_cmp_idle_worst_us) g_cmp_idle_worst_us = dt;
    }
    return moved;
}

// An allocation about to fail: move what can be moved and try again, a block at
// a time so the lock is never held for more than one copy.
static void *retry_after_compacting(size_t n) {
    for (int i = 0; i < 16; i++) {
        HeapHeld held;
        if (!step_locked()) return nullptr;
        if (void *p = rheap_alloc(&g_heap, (uint32_t)n)) return p;
    }
    return nullptr;
}

extern "C" {

void *_malloc_r(struct _reent *r, size_t n) {
    void *p;
    {
        HeapHeld held;
        p = rheap_alloc(&g_heap, (uint32_t)n);
    }
    if (!p && n) p = retry_after_compacting(n);
    if (!p && r) r->_errno = ENOMEM;
    return p;
}

void _free_r(struct _reent *r, void *p) {
    (void)r;
    if (!p) return;
    HeapHeld held;
    rheap_free(&g_heap, p);
}

void *_calloc_r(struct _reent *r, size_t count, size_t size) {
    size_t n;
    if (__builtin_mul_overflow(count, size, &n)) { if (r) r->_errno = ENOMEM; return nullptr; }
    void *p = _malloc_r(r, n);
    if (p) memset(p, 0, n);
    return p;
}

void *_realloc_r(struct _reent *r, void *old, size_t n) {
    if (!old) return _malloc_r(r, n);
    if (n == 0) { _free_r(r, old); return nullptr; }
    uint32_t had;
    {
        HeapHeld held;
        if (rheap_resize(&g_heap, old, (uint32_t)n)) return old;
        had = rheap_usable(&g_heap, old);
    }
    void *p = _malloc_r(r, n);
    if (!p) return nullptr;              // the old block is untouched, as realloc promises
    memcpy(p, old, had < n ? had : n);
    _free_r(r, old);
    return p;
}

}  // extern "C"

// --- what the rest of the OS asks ----------------------------------------------------

// These two bypass _malloc_r, so an RPC_HEAPTRACE build's trace sees their
// blocks only when they are freed.
void *heap_alloc_low(size_t n) {
    void *p;
    {
        HeapHeld held;
        p = rheap_alloc_side(&g_heap, (uint32_t)n, RHEAP_LOW);
    }
    return p ? p : malloc(n);
}

void *heap_alloc_high(size_t n) {
    void *p;
    {
        HeapHeld held;
        p = rheap_alloc_side(&g_heap, (uint32_t)n, RHEAP_HIGH);
    }
    return p ? p : malloc(n);
}

uint32_t heap_total(void) {
    HeapHeld held;
    return g_heap.end - 4;
}

uint32_t heap_free(void) {
    HeapHeld held;
    return g_heap.free_bytes;
}

uint32_t heap_largest(void) {
    uint32_t big, free_b;
    {
        HeapHeld held;
        big = rheap_largest(&g_heap);
        free_b = g_heap.free_bytes;
    }
#ifdef RPC_HEAPTRACE
    heap_trace_mark(free_b, big, 0);      // every question about it is a point to check
#endif
    (void)free_b;
    return big;
}

bool heap_info(HeapInfo *out) {
    RheapStats st;
    {
        HeapHeld held;
        rheap_stats(&g_heap, &st);
        out->moved_blocks = g_heap.moved_blocks;
        out->moved_bytes  = g_heap.moved_bytes;
        out->compact_worst_us = g_cmp_worst_us;
        out->compact_total_us = g_cmp_total_us;
        out->compact_idle_steps = g_cmp_idle;
        out->compact_idle_worst_us = g_cmp_idle_worst_us;
        out->large_min    = g_heap.large_min;
    }
    out->total = st.total;
    out->free = st.free;
    out->largest = st.largest;
    out->middle = st.wilderness;
    out->low_holes = st.low_holes;
    out->high_holes = st.high_holes;
    out->used_blocks = st.used_blocks;
    out->free_blocks = st.free_blocks;
    out->movable = st.movable;
    out->movable_locked = st.movable_locked;
    out->overhead = (uint32_t)sizeof(g_heap) + 4u * st.used_blocks;
    return true;
}

const char *heap_check(void) {
    HeapHeld held;
    return rheap_check(&g_heap);
}

// --- movable blocks --------------------------------------------------------------

static_assert(HEAP_MH_PAGEABLE == RHEAP_MH_PAGEABLE && HEAP_MH_DISCARDABLE == RHEAP_MH_DISCARDABLE &&
              HEAP_MH_PAGED == RHEAP_MH_PAGED && HEAP_MH_GONE == RHEAP_MH_GONE,
              "kernel.h's names for the handle flags and states are rheap's");

// The handles' clock: when each was last used, for the pager's "untouched for
// a while". About a millisecond (1024 us) and a shift, not a division: it is
// read on every lock of a movable block, and a tab's screen is locked for every
// write to it. Wraps after 50 days, harmlessly (only differences are used).
static inline void tick(void) { g_heap.clock = (uint32_t)(time_us_64() >> 10); }

__attribute__((cold, noinline)) int heap_mh_alloc_flags(uint32_t n, uint8_t flags) {
    int id;
    {
        HeapHeld held;
        tick();
        id = rheap_mh_alloc_flags(&g_heap, n, flags);
    }
    for (int i = 0; !id && i < 16; i++) {
        HeapHeld held;
        if (!step_locked()) break;
        id = rheap_mh_alloc_flags(&g_heap, n, flags);
    }
    return id;
}
int heap_mh_alloc(uint32_t n) { return heap_mh_alloc_flags(n, 0); }

void *heap_mh_lock(int id)   { HeapHeld held; tick(); return rheap_mh_lock(&g_heap, id); }
void  heap_mh_unlock(int id) { HeapHeld held; tick(); rheap_mh_unlock(&g_heap, id); }
void  heap_mh_free(int id)   { HeapHeld held; rheap_mh_free(&g_heap, id); }
__attribute__((noinline)) void heap_mh_set_flags(int id, uint8_t flags) { HeapHeld held; tick(); rheap_mh_set_flags(&g_heap, id, flags); }
int   heap_mh_state(int id)  { HeapHeld held; return rheap_mh_state(&g_heap, id); }
uint32_t heap_mh_discard_idle(uint32_t min_idle_ms) {
    HeapHeld held;
    tick();
    return rheap_mh_discard_idle(&g_heap, min_idle_ms);
}

// --- the pager's view of this heap (core/pager.h; shell/swap.cpp sets its store) --
__attribute__((cold, noinline)) static uint32_t pager_hold(void) {
    uint32_t irq = spin_lock_blocking(heap_lock());
    tick();
    return irq;
}
static void pager_unhold(uint32_t irq) { spin_unlock(heap_lock(), irq); }
static Pager g_pager;

__attribute__((cold, noinline)) Pager *heap_pager(void) {
    if (!g_pager.heap) {
        { HeapHeld held; }                 // the heap exists from here
        g_pager.hold = pager_hold;
        g_pager.unhold = pager_unhold;
        g_pager.heap = &g_heap;
    }
    return &g_pager;
}

uint32_t heap_compact_step(void) {
    HeapHeld held;
    return step_locked();
}
