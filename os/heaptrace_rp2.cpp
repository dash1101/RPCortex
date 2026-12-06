// The heap trace on a board (cmake -DRPC_HEAPTRACE=ON; see core/heaptrace.h).
//
// Every way into the allocator is newlib's reentrant layer: malloc, calloc,
// realloc and free (the SDK's pico_malloc wraps those four with its mutex) end
// in _malloc_r, _calloc_r, _realloc_r and _free_r, and newlib's own code
// (stdio's FILE table, strdup) calls the _r functions directly, past the mutex.
// So the trace wraps the _r layer (-Wl,--wrap) and sees all of it. One of these
// calls can make another (realloc mallocs and frees; calloc mallocs): only the
// outermost on each core is recorded, so a realloc is one event, not three.
//
// Who asked: the return address, then the stack scanned upward for words that
// are return addresses (odd, in code, just after a BL or BLX). Those that land
// in the allocator's own front doors (the SDK's wrappers, newlib's malloc,
// strdup, operator new) are skipped, so the two kept are the caller and its
// caller. A scan can find a stale return address; the computer that reads the
// trace resolves both and takes the first that makes sense.
//
// The ring is drained by the usb task through the USB network port, which in a
// tracing build carries the trace instead of the bridge (shell/netport.cpp).
// tools/heaptrace.py capture reads it.
#include "heaptrace.h"
#include "kernel.h"

#include <stddef.h>
#include <stdint.h>
#include <reent.h>

#include "pico/stdlib.h"
#include "hardware/sync.h"
#include "tusb.h"

#if PICO_RP2040
#define HT_SLOTS   512            // 8 KB: the Pico W's heap is under 100 KB
#define RAM_END    0x20042000u
#else
#define HT_SLOTS   4096           // 64 KB: a boot or a TLS handshake is thousands of events
#define RAM_END    0x20082000u
#endif

static HtEvent  g_ev[HT_SLOTS];
static HtRing   g_ring;           // zeroed: ring storage attached on first use
static volatile uint8_t g_depth[2];

extern "C" char __StackLimit, end;

static spin_lock_t *ring_lock(void) { return spin_lock_instance(PICO_SPINLOCK_ID_OS1); }

static uint32_t now_ms(void) { return (uint32_t)(time_us_64() / 1000u); }

static void put(uint32_t op, uint32_t size, uint32_t w1, uint32_t w2, uint32_t w3) {
    uint32_t irq = spin_lock_blocking(ring_lock());
    if (!g_ring.ev) ht_init(&g_ring, g_ev, HT_SLOTS);
    ht_put(&g_ring, now_ms(), op, size, w1, w2, w3);
    spin_unlock(ring_lock(), irq);
}

// --- who asked -------------------------------------------------------------------

extern "C" {
void *__wrap_malloc(size_t); void *__wrap_calloc(size_t, size_t);
void *__wrap_realloc(void *, size_t);
void *malloc(size_t); void *calloc(size_t, size_t); void *realloc(void *, size_t);
// Under the SDK's --wrap=malloc, &malloc in this file IS __wrap_malloc; newlib's
// own malloc, which calls _malloc_r, is reached as __real_malloc.
void *__real_malloc(size_t); void *__real_calloc(size_t, size_t); void *__real_realloc(void *, size_t);
char *strdup(const char *); char *_strdup_r(struct _reent *, const char *);
char *strndup(const char *, size_t); char *_strndup_r(struct _reent *, const char *, size_t);
}
void *operator new(size_t);
void *operator new[](size_t);
extern "C" {
void *__wrap__malloc_r(struct _reent *, size_t);
void *__wrap__calloc_r(struct _reent *, size_t, size_t);
void *__wrap__realloc_r(struct _reent *, void *, size_t);
void  __wrap__free_r(struct _reent *, void *);
}

// The allocator's front doors. Each is short and calls the next layer near its
// start; a return address inside the first FRONT_WINDOW bytes of one is that
// layer, not a caller. (tools/heaptrace.py checks the window against the real
// function sizes in the .elf.)
#define FRONT_WINDOW 160
static uintptr_t g_front[20];

static void front_init(void) {
    void *(*nw)(size_t) = &operator new;
    void *(*nwa)(size_t) = &operator new[];
    const uintptr_t f[] = {
        (uintptr_t)&__wrap_malloc, (uintptr_t)&__wrap_calloc, (uintptr_t)&__wrap_realloc,
        (uintptr_t)&__real_malloc, (uintptr_t)&__real_calloc, (uintptr_t)&__real_realloc,
        (uintptr_t)&malloc, (uintptr_t)&calloc, (uintptr_t)&realloc,
        (uintptr_t)&strdup, (uintptr_t)&_strdup_r, (uintptr_t)&strndup, (uintptr_t)&_strndup_r,
        (uintptr_t)nw, (uintptr_t)nwa,
        // and this file's own, whose frames the scan walks through first
        (uintptr_t)&__wrap__malloc_r, (uintptr_t)&__wrap__calloc_r,
        (uintptr_t)&__wrap__realloc_r, (uintptr_t)&__wrap__free_r, 0,
    };
    for (unsigned i = 0; i < sizeof(f) / sizeof(f[0]); i++) g_front[i] = f[i] & ~(uintptr_t)1;
}

static bool is_front(uint32_t ra) {
    if (!g_front[0]) front_init();
    uint32_t a = ra & ~1u;
    for (unsigned i = 0; i < sizeof(g_front) / sizeof(g_front[0]); i++)
        if (g_front[i] && a >= g_front[i] && a < g_front[i] + FRONT_WINDOW) return true;
    return false;
}

// Code is in the flash the board has, or in RAM. NOT the whole 16 MB XIP
// window: a stack word that only looked like an address past the end of a 4 MB
// flash was read as an instruction and the read was a bus fault, which took a
// Pico 2 W down half an hour into a soak.
static bool in_code(uint32_t a) {
    return (a >= 0x10000000u && a < 0x10000000u + PICO_FLASH_SIZE_BYTES)
        || (a >= 0x20000000u && a < RAM_END);
}

// A return address: odd, in code, and the instruction before it is a BL / BLX
// (immediate, 32-bit) or a BLX register (16-bit).
static bool is_ret(uint32_t w) {
    if (!(w & 1u)) return false;
    uint32_t a = w & ~1u;
    if (!in_code(a - 4)) return false;
    const uint16_t *h = (const uint16_t *)(uintptr_t)a;
    uint16_t lo = h[-1], hi = h[-2];
    if ((hi & 0xF800u) == 0xF000u && (lo & 0xC000u) == 0xC000u) return true;   // BL / BLX imm
    if ((lo & 0xFF87u) == 0x4780u) return true;                               // BLX Rm
    return false;
}

static void who(uint32_t lr, uint32_t *c1, uint32_t *c2) {
    uint32_t got[2] = {0, 0};
    int n = 0;
    if (is_ret(lr) && !is_front(lr)) got[n++] = lr;
    const uint32_t *sp;
    __asm volatile("mov %0, sp" : "=r"(sp));
    for (int i = 0; i < 64 && n < 2; i++) {
        if ((uint32_t)(uintptr_t)(sp + i) >= RAM_END) break;
        uint32_t w = sp[i];
        if (is_ret(w) && !is_front(w) && (n == 0 || w != got[0])) got[n++] = w;
    }
    *c1 = got[0]; *c2 = got[1];
}

// --- the wrappers --------------------------------------------------------------

extern "C" {
void *__real__malloc_r(struct _reent *, size_t);
void  __real__free_r(struct _reent *, void *);
void *__real__realloc_r(struct _reent *, void *, size_t);
void *__real__calloc_r(struct _reent *, size_t, size_t);

#define ENTER() unsigned core_ = get_core_num() & 1u; bool outer_ = g_depth[core_]++ == 0
#define LEAVE() g_depth[core_]--

void *__wrap__malloc_r(struct _reent *r, size_t n) {
    uint32_t lr = (uint32_t)(uintptr_t)__builtin_return_address(0);
    ENTER();
    void *p = __real__malloc_r(r, n);
    if (outer_) { uint32_t a, b; who(lr, &a, &b); put(HT_ALLOC, (uint32_t)n, (uint32_t)(uintptr_t)p, a, b); }
    LEAVE();
    return p;
}

void *__wrap__calloc_r(struct _reent *r, size_t c, size_t n) {
    uint32_t lr = (uint32_t)(uintptr_t)__builtin_return_address(0);
    ENTER();
    void *p = __real__calloc_r(r, c, n);
    if (outer_) { uint32_t a, b; who(lr, &a, &b); put(HT_CALLOC, (uint32_t)(c * n), (uint32_t)(uintptr_t)p, a, b); }
    LEAVE();
    return p;
}

void *__wrap__realloc_r(struct _reent *r, void *old, size_t n) {
    uint32_t lr = (uint32_t)(uintptr_t)__builtin_return_address(0);
    ENTER();
    void *p = __real__realloc_r(r, old, n);
    if (outer_) { uint32_t a, b; who(lr, &a, &b); put(HT_REALLOC, (uint32_t)n, (uint32_t)(uintptr_t)p, (uint32_t)(uintptr_t)old, a); }
    LEAVE();
    return p;
}

// newlib's allocator takes its arena from sbrk, and a free that leaves a large
// block at the top gives it back. Where the break is matters: newlib asks sbrk
// for a whole request again rather than for what the top block lacks, so free
// space on either side of the break cannot be had as one block.
void *__real__sbrk(ptrdiff_t);
void *__wrap__sbrk(ptrdiff_t incr) {
    void *old = __real__sbrk(incr);
    if (old != (void *)-1) put(HT_SBRK, 0, (uint32_t)(uintptr_t)old, (uint32_t)incr, 0);
    return old;
}

void __wrap__free_r(struct _reent *r, void *p) {
    uint32_t lr = (uint32_t)(uintptr_t)__builtin_return_address(0);
    ENTER();
    __real__free_r(r, p);
    if (outer_ && p) { uint32_t a, b; who(lr, &a, &b); put(HT_FREE, 0, (uint32_t)(uintptr_t)p, a, 0); }
    LEAVE();
}
}  // extern "C"

// --- marks and the drain -------------------------------------------------------

void heap_trace_mark(uint32_t free_b, uint32_t largest, uint32_t blocks) {
    static uint32_t n;            // a label only; a race costs a duplicate number
    put(HT_MARK, ++n, free_b, largest, blocks);
}

#define NET_ITF 1

// Called by the usb task in place of the bridge (shell/netport.cpp).
void heap_trace_pump(void) {
    static bool open;
    if (!tud_ready() || !tud_cdc_n_connected(NET_ITF)) { open = false; return; }
    // Whatever the computer sends is ignored; read it so the FIFO never fills.
    uint8_t junk[64];
    while (tud_cdc_n_available(NET_ITF)) if (!tud_cdc_n_read(NET_ITF, junk, sizeof(junk))) break;
    if (!open) {
        // The size field says whose blocks these are: their headers differ, and
        // the reader works out each block's extent from its pointer.
#ifdef RPC_HEAP_NEWLIB
        const uint32_t whose = 0;         // newlib: 8 bytes before the pointer
#else
        const uint32_t whose = 1;         // core/rheap: 4 bytes before it
#endif
        HtEvent h = {HT_HELLO | (whose << 8), (uint32_t)(uintptr_t)&end, (uint32_t)(uintptr_t)&__StackLimit, g_ring.dropped};
        if (tud_cdc_n_write_available(NET_ITF) < sizeof(h)) return;
        tud_cdc_n_write(NET_ITF, &h, sizeof(h));
        open = true;
    }
    HtEvent buf[32];
    bool wrote = false;
    for (;;) {
        uint32_t space = tud_cdc_n_write_available(NET_ITF) / sizeof(HtEvent);
        if (!space) break;
        if (space > 32) space = 32;
        uint32_t n = ht_peek(&g_ring, buf, space);
        if (!n) {
            // Nothing waiting in the ring: let the staged events go too, so a
            // quiet board's last allocations are not held back.
            uint32_t irq = spin_lock_blocking(ring_lock());
            bool any = g_ring.staged != 0;
            ht_flush(&g_ring);
            spin_unlock(ring_lock(), irq);
            if (!any) break;
            continue;
        }
        tud_cdc_n_write(NET_ITF, buf, n * sizeof(HtEvent));
        // Consumed under the same lock the producer holds, so head and tail are
        // never half-updated against each other across the two cores.
        uint32_t irq = spin_lock_blocking(ring_lock());
        ht_consume(&g_ring, n);
        spin_unlock(ring_lock(), irq);
        wrote = true;
    }
    if (wrote) tud_cdc_n_write_flush(NET_ITF);
}
