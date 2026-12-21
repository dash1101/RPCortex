#include "apps.h"
#include "command.h"
#include "out.h"
#include "storage.h"
#include "kernel.h"
#include "blackbox.h"
#include "mpu.h"
#include "arena.h"
#include "sandbox.h"
#include "lock.h"
#include "logring.h"
#include "detach.h"
#include "rpc_app.h"
#include "residency.h"
#include "sbxladder.h"
#include "pkgcache.h"
#include "task.h"
#include "fatapp.h"
#include "sha256.h"
#include "pkgrepo.h"      // MY_ARCH

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

// Set around app_main so a registered command is tagged with its app (api.cpp)
// and a fault names the culprit (fault.cpp).
extern "C" void api_set_current_app(void *owner);

// A fault inside a package prints nothing from the handler — see the note in
// fault.cpp — and this reads the report out afterwards, from task context.
extern "C" int fault_report_contained(void);

// Fixed table, no allocation for the bookkeeping itself. A device that somehow
// loads 16 resident packages has a bigger problem than a full table.
#define APPS_MAX 16

static LoadedApp g_apps[APPS_MAX];
static bool      g_used[APPS_MAX];

// Who is using each resident package, and when it was last used, for deciding
// when it can go back to being a file (core/residency.h). `uses` counts commands
// between looking the package up and returning from it: a task inside the
// package is visible to task_app_mem_holder, but one that has resolved the
// command and not entered it yet is not, and unloading in that gap is "'x' was
// unloaded before it could run".
struct AppUse {
    uint32_t last_ms;
    uint16_t uses;
    // The package cache (core/pkgcache.h). `snap` is its writable half as it was
    // right after app_main, trailing zeros left off; `snap_ok` says one was taken,
    // which is what makes it safe to keep the package after its use. `cached`:
    // its use has ended and it stayed loaded only as a cache.
    bool     snap_ok;
    bool     cached;
    uint8_t *snap;
    uint32_t snap_len;
};
static AppUse    g_use[APPS_MAX];
static uint32_t  g_cache_hits, g_cache_kept;    // for apps -v

// See LoaderGuard in apps.h.
static RpcLock   g_loader_lock;

// The resident table's own lock, for the two things that change it: storing a
// package (look the name up, claim a slot) and unloading one (look it up, check
// nobody is inside, free it). Without it two tasks loading the same package at
// once could both find the name free and register it twice, and an unload could
// free a slot a store was filling (PAR-73). Lookups stay lock-free, because one
// happens on every call a package makes; a slot is published only once it is
// complete (see apps_store).
static RpcLock   g_table_lock;
struct TableGuard {
    TableGuard()  { lock_acquire(&g_table_lock); }
    ~TableGuard() { lock_release(&g_table_lock); }
};
LoaderGuard::LoaderGuard()  { lock_acquire(&g_loader_lock); }
LoaderGuard::~LoaderGuard() { lock_release(&g_loader_lock); }

static LoadedApp *find(const char *name) {
    for (int i = 0; i < APPS_MAX; i++)
        if (g_used[i] && strcmp(g_apps[i].header.name, name) == 0) return &g_apps[i];
    return nullptr;
}

// Free a package's image, and first drop everything still holding its address.
//
// THE IMAGE POINTER IS AN IDENTITY, not just a block of memory. A registered
// command carries it as its owner and so does a detached shell run, and the heap
// will hand that same address out again — so a package loaded at the same base
// afterwards inherits the previous one's claims, and a poll against it would
// pass every check by matching the wrong package exactly.
//
// Every path that frees an image goes through here for that reason. Three of
// them are inside launch_loaded, where app_main has already run and could
// already have started a detached run: a package that registered nothing, one
// whose registration was refused, and one the resident table had no room for.
// None of them is an obvious place to remember this, which is precisely why it
// is not left to the caller.
//
// (Commands are removed by whoever already knows whether the package became
// resident; this is only the part every caller shares.)
// swap.cpp's; this default is for builds without it (the host suites).
__attribute__((weak)) void swap_free_owner(int) {}

// The image of the package whose command this task is running (task_current_app
// names it), or of the one registering its commands. Null outside a package.
const void *apps_running_image(void) {
    if (task_shell()->app_owner) return task_shell()->app_owner;
    const char *name = task_current_app();
    if (!name || !name[0]) return nullptr;
    for (int i = 0; i < APPS_MAX; i++)
        if (g_used[i] && !strcmp(g_apps[i].header.name, name)) return g_apps[i].image;
    return nullptr;
}

// The name of the loaded package whose image this is, or null.
const char *apps_name_of(const void *image) {
    if (!image) return nullptr;
    for (int i = 0; i < APPS_MAX; i++)
        if (g_used[i] && g_apps[i].image == image) return g_apps[i].header.name;
    return nullptr;
}

// The ABI minor a loaded package was built against, from its image; 0 when unknown.
int apps_api_minor_of(const void *image) {
    if (!image) return 0;
    for (int i = 0; i < APPS_MAX; i++)
        if (g_used[i] && g_apps[i].image == image) return g_apps[i].header.api_minor;
    return 0;
}

// The owner id a package's swap blocks are held under (api.cpp hands out the same).
int apps_swap_owner(const void *image) { return (int)((uintptr_t)image & 0x7FFFFFFF); }

// api.cpp's, under the same lock fw_bus_* takes, so a package's subscriptions go while
// nobody is mid-call; this default is for builds without it (the host suites).
__attribute__((weak)) void api_bus_drop_owner(const void *) {}

static void unload_image(LoadedApp *a) {
    api_bus_drop_owner(a->image);
    detach_forget_owner(a->image);
    swap_free_owner(apps_swap_owner(a->image));
    app_unload(a);
}

// Enter PRIVILEGED package code with r9 = the package's GOT origin.
//
// The boxed path sets r9 at the enter gate (sandbox_switch.S); this is its
// counterpart for a package running unsandboxed — ARMv6-M, where there is no
// sandbox, and the RP2350 fallback when one could not be allocated. A PIC package
// must have r9 pointing at its GOT before its first instruction, which a plain C
// call cannot promise, so the PIC case comes through here. r9 is callee-saved, so
// it is kept for this function's own caller and restored before returning; in
// between it belongs to the package. One trampoline serves app_main (int(int))
// and a registered command (int(int,char**)): both pass arguments in r0/r1.
#if defined(__arm__)
// The attribute follows `extern "C"`, not the other way round: placed before it,
// GCC drops it with -Wattributes and the function silently gets a compiler
// prologue that fights the one below. naked means the asm is the whole function.
extern "C" __attribute__((naked))
int app_call_direct(void * /*fn*/, int /*a0*/, void * /*a1*/, uint32_t /*pic_base*/) {
    __asm volatile(
        "push {r4, lr}\n"
        "mov  r4, r9\n"          // save the caller's r9 (callee-saved)
        "mov  r9, r3\n"          // r9 = pic_base: the package's GOT origin
        "mov  r12, r0\n"         // fn, before r0 becomes an argument
        "mov  r0, r1\n"          // arg0
        "mov  r1, r2\n"          // arg1
        "blx  r12\n"             // fn(arg0[, arg1]) -> result in r0
        "mov  r9, r4\n"          // restore the caller's r9
        "pop  {r4, pc}\n");
}
#else
// The host cannot run the trampoline and never needs to: a fixture app is not PIC
// (app_pic_base is 0), so app_run takes the ordinary call and this is linked but
// not entered. Defined so apps_test links, and correct if it ever is reached.
extern "C" int app_call_direct(void *fn, int a0, void *a1, uint32_t) {
    return ((int (*)(int, void *))fn)(a0, a1);
}
#endif

// The package ABI's (api.cpp): ends this task's full-screen app if it has one.
// A no-op for the host suites, which have no terminal.
extern "C" __attribute__((weak)) void fw_tui_end(void) {}

// --- entering package code --------------------------------------------------

static void describe(const LoadedApp *a, TaskAppMem *m) {
    // ZEROED FIRST, and it is not defensiveness.
    //
    // This fills text, data and veneer. The stack and arena are filled later by
    // sandbox_acquire — and only if that succeeds. Every caller declares its
    // TaskAppMem as a bare local, so when the sandbox could NOT be acquired the
    // two were left holding whatever was on the stack at the time, and
    // task_app_mem_set programmed the protection unit with it.
    //
    // Random bases, random sizes, overlapping whatever they landed on. ARMv8-M
    // calls overlapping regions UNPREDICTABLE, which is exactly what it
    // behaved like: a fault at an address inside a region that permitted it,
    // on a stack with kilobytes free, at intervals that moved with whatever
    // the heap and the stack happened to contain.
    memset(m, 0, sizeof(*m));
    m->text        = a->image;
    m->text_size   = a->text_size;
    m->data        = a->data;
    m->data_size   = a->data_size;
    m->veneer      = a->veneers;
    // Only the part actually written, rounded up to a whole block.
    //
    // The pool is sized for the worst case — one veneer per relocation — and a
    // typical package uses a third of it, so covering the whole allocation
    // would put a read-only region over bytes that are still ordinary free
    // heap. But a veneer is SIXTEEN bytes and a region is described in
    // thirty-twos, so the used length is a multiple of 32 only half the time,
    // and the other half the hardware would refuse the region outright — which
    // reads as "the veneers are simply not protected" and says nothing at all.
    // Rounding up stays inside the pool, because the allocation itself was
    // padded to a whole number of blocks.
    m->veneer_size = mpu_align_up(a->veneers_used, MPU_V8_GRAIN);
    if (m->veneer_size > a->veneer_size) m->veneer_size = a->veneer_size;
}

// --- the sandbox ------------------------------------------------------------
//
// A sandboxed package needs two things the OS has been lending it: a stack of
// its own, and a heap of its own. Both are allocated for the duration of a call
// into package code and given back after, rather than held for the lifetime of
// a resident package — a package spends nearly all of its time not running, and
// twelve kilobytes each is not worth holding for that.
//
// The stack has to be a real one. Firmware called through the ABI runs on it:
// the supervisor call raises privilege and returns to the firmware function on
// whatever stack the package was using, so fw_printf's 1128-byte frame lands
// here. That is why it is sized like any other task's stack and not like a
// scratch buffer.
#define PKG_STACK_BYTES  TASK_STACK_DEF

// What the FIRMWARE needs on top of whatever the package asked for.
//
// An ABI call does not switch stacks: sandbox_svc raises privilege and the
// firmware function runs on the package's own stack. So `fw_file_write` runs
// littlefs there, `fw_printf` runs vsnprintf there — and vsnprintf alone wants
// over a kilobyte. None of that is the package's to predict, and asking authors
// to budget for the internals of calls they make is asking them to guess.
//
// This was invisible until the sandbox gave the stack an MPU region. Before
// that a package overflowing its stack wrote quietly into whatever the heap had
// put below it and nothing complained; now the region ends and the hardware
// says so — which is the protection working, not a new fault. The crash it
// surfaced (MSTKERR: an interrupt arriving with no room to stack its frame) had
// been a silent heap corruption in every build before this one.
//
// Two kilobytes was not enough, which is why this is now measured rather than
// estimated again. See apps_stack_peak(): the sandbox stack is painted and the
// high-water mark reported by `mpu`, so the right number is an observation
// instead of a third guess.
//
// Four kilobytes covered vsnprintf (over one), littlefs's write path, the
// storage frames under it, and an exception frame arriving at the deepest
// point — which on a part with an FPU is 104 bytes, not 32.
//
// It did not cover TLS, and that list is why: it was written before any package
// could reach one. `websearch` is the first to call fw_http_get with an https
// URL, which runs the whole handshake HERE — certificate parsing, chain
// verification, the bignum and elliptic-curve work under the signature check,
// and the hash functions under that. Adding up the largest frames along that
// path in the shipped image gives well over three kilobytes before any of the
// lwIP or fetch frames beneath it, against a reserve of four that also has to
// hold everything else.
//
// Eight, then. The cost is real — the pool holds four of these — and it is
// still the right trade: the alternative is that any package touching HTTPS
// faults somewhere inside mbedtls, which tells its author nothing.
//
// DEVICE-UNCONFIRMED as a number. The stack is painted and `mpu` prints the
// high-water mark, so running the deepest thing a package can do and reading it
// back is what turns this into a measurement. That is the check to make before
// trusting it, not a rebuild with a bigger guess.
#define FW_CALL_RESERVE  8192

// What an untouched byte of sandbox stack looks like.
#define STACK_PAINT      0xA5
// Sized from what a package actually asks for, not from what felt tidy.
//
// 2 KB was a guess and `stress` broke it immediately: it allocates 24 blocks of
// 256 bytes to check that the allocator never hands the same block to two
// callers, which is 6 KB, and it got seven of them. A package that cannot
// allocate is a package that does not work, and the sandbox is not a reason for
// it to have less memory than it had before.
//
// Held for the duration of one call into package code and given back after —
// see the note in UNPRIV-DESIGN.md about whether that churn should become a
// per-task allocation instead.
// Bigger than the largest single request a package is expected to make, not
// equal to it: every block carries a header, so an arena of exactly N bytes
// cannot serve a request for N. `bench` asks for 8192 and was refused by an
// 8192-byte arena.
#define PKG_ARENA_BYTES  12288

// What a default-sized sandbox stack actually costs, reserve included.
//
// Named once because three places need the same answer and one of them had a
// different one: apps_pool_bytes planned from PKG_STACK_BYTES alone, so
// `meminfo` reported the pool as 60 KB when it was holding 76. A figure that
// exists to say where the memory went is worth more than the four thousand
// bytes it was quietly leaving out.
#define PKG_STACK_TOTAL  (PKG_STACK_BYTES + FW_CALL_RESERVE)

struct SandboxAlloc {
    void    *stack_raw;
    void    *stack;
    uint32_t stack_bytes;
    void  *arena_raw;
    void  *arena_mem;
    Arena  arena;
};

// A package's stack and heap, held for as long as the task that uses them.
//
// They used to be allocated and freed around every call: three kilobytes and
// twelve, taken and given back for a command that might run for a millisecond.
// On a device where fragmentation has been a hard stop that is the wrong shape
// — not because the allocator is slow, but because a repeating fifteen-kilobyte
// cycle is exactly what leaves a heap with plenty free and nowhere to put
// anything.
//
// So they are kept against the task instead. A shell running `calc` twenty
// times allocates once. A package task spawned with fw_task_spawn keeps its
// pair for its lifetime. The blocks come back when the task ends, which is what
// task_slot_recycled is for.
//
// The ARENA is still reset between calls even though the memory is not
// released. A pointer from one call was never valid in the next — the whole
// allocation used to be freed — and keeping the contents would quietly change
// that into something packages could come to rely on.
#define SANDBOX_POOL 4

// Keyed by TASK SLOT, not by pid.
//
// task_slot_recycled — the hook that says an owner has gone — is given the slot
// index, and by the time it runs the task is already dismantled, so there is no
// pid left to translate. Keying on the same thing the hook reports is the only
// version where the two cannot disagree.
//
// `used` rather than a zero-means-free slot number, because slot 0 is a real
// slot and this table is zero-initialised.
struct SandboxSlot {
    bool         used;
    int          slot;
    bool         lent;       // currently inside a call
    uint32_t     idle_since; // when it was last given back, for apps_pool_release_idle
    SandboxAlloc sa;
};
static SandboxSlot g_pool[SANDBOX_POOL];

// EVERY read-then-write of the table above is atomic across cores.
//
// `stress` runs three filesystem workers with AFFINITY_ANY, so two cores are
// genuinely inside these functions at the same instant — and "is this entry
// free?" followed by "then it is mine" is the classic pair that has to be one
// step. Split, two cores both saw a free entry and both claimed it: the first
// to finish cleared `lent` on a block the second was still running on, and
// apps_pool_reclaim was then free to hand that stack and arena back to the
// heap while a package was standing on them.
//
// lock_hw_enter is the right lock here and the only one that is: it is brief,
// it does not yield, and it excludes the other core rather than only other
// tasks. It is NOT recursive and it masks interrupts, so nothing below holds it
// across malloc, free or a heap query — the blocks are collected under the
// lock and released after it.
#define POOL_LOCK   lock_hw_enter()
#define POOL_UNLOCK lock_hw_exit()

static bool sandbox_alloc(SandboxAlloc *sa, TaskAppMem *m, uint32_t stack_bytes,
                          uint32_t arena_bytes = PKG_ARENA_BYTES) {
    memset(sa, 0, sizeof(*sa));
    MpuBlockPlan sp, ap;
    if (stack_bytes < PKG_STACK_BYTES) stack_bytes = PKG_STACK_BYTES;
    // The reserve is added HERE rather than at each caller, so there is one
    // place that knows the firmware shares this stack.
    stack_bytes += FW_CALL_RESERVE;
    if (!mpu_v8_plan_block(stack_bytes, &sp)) return false;
    if (!mpu_v8_plan_block(arena_bytes, &ap)) return false;

    sa->stack_raw = malloc(sp.alloc_bytes);
    sa->arena_raw = malloc(ap.alloc_bytes);
    if (!sa->stack_raw || !sa->arena_raw) {
        free(sa->stack_raw); free(sa->arena_raw);
        memset(sa, 0, sizeof(*sa));
        return false;
    }
    sa->stack = (void *)(uintptr_t)mpu_align_up((uint32_t)(uintptr_t)sa->stack_raw, sp.align);
    // Painted so the deepest the stack ever got can be read back afterwards.
    // Guessing at this size twice was enough.
    memset(sa->stack, STACK_PAINT, sp.region_bytes);
    sa->stack_bytes = sp.region_bytes;
    sa->arena_mem = (void *)(uintptr_t)mpu_align_up((uint32_t)(uintptr_t)sa->arena_raw, ap.align);
    arena_init(&sa->arena, sa->arena_mem, ap.region_bytes);

    m->stack      = sa->stack;
    m->stack_size = sp.region_bytes;
    m->arena      = sa->arena_mem;
    m->arena_size = ap.region_bytes;
    return true;
}

static void sandbox_free(SandboxAlloc *sa) {
    free(sa->stack_raw);
    free(sa->arena_raw);
    memset(sa, 0, sizeof(*sa));
}

// Fill `m` from a slot that is already allocated.
static void sandbox_describe_from(const SandboxAlloc *sa, TaskAppMem *m) {
    MpuBlockPlan sp, ap;
    // Must match what sandbox_alloc planned for a pooled block, reserve and all
    // — a region shorter than the allocation would put the end of the stack
    // outside it, which is the fault this reserve exists to prevent.
    mpu_v8_plan_block(PKG_STACK_TOTAL, &sp);
    mpu_v8_plan_block(PKG_ARENA_BYTES, &ap);
    m->stack      = sa->stack;
    m->stack_size = sp.region_bytes;
    m->arena      = sa->arena_mem;
    m->arena_size = ap.region_bytes;
}

// Borrow this task's stack and heap, allocating them the first time.
//
// `pooled` says whether the caller should give them back or free them: a task
// that arrives when every slot is taken still gets a sandbox, just a transient
// one. Refusing to sandbox because a table is full would be the wrong trade —
// the protection matters more than the churn it was costing.
uint32_t apps_pool_reclaim(void);

// `stack_bytes` is what the caller needs, which is NOT always the default.
//
// A package that spawns a task asks for a stack size, and it asks for a reason:
// stress gives its filesystem workers four kilobytes because littlefs needs
// them. Handing that task the pooled three-kilobyte stack instead overflowed it
// — the task had asked for what it needed and been given less, which is a
// stack overflow with a completely innocent-looking cause.
//
// So a request for anything other than the default is served with its own
// allocation and never pooled. Pooling exists to stop a shell running the same
// command repeatedly from cycling fifteen kilobytes; a task is created once, so
// there is nothing there to save.
static bool sandbox_acquire(SandboxAlloc *sa, TaskAppMem *m, bool *pooled,
                            uint32_t stack_bytes) {
    int slot = task_slot_index();
    *pooled = false;

    // Anything but the default size bypasses the pool entirely.
    if (stack_bytes > PKG_STACK_BYTES) return sandbox_alloc(sa, m, stack_bytes);

    // No slot means no owner to hold anything against — boot, or a context the
    // scheduler does not know. Transient, as it always was.
    if (slot < 0) return sandbox_alloc(sa, m, PKG_STACK_BYTES);

    // This task's own entry, if it has one. The test and the claim are one
    // step: two cores reaching the same entry together must not both take it.
    bool mine = false;
    POOL_LOCK;
    for (int i = 0; i < SANDBOX_POOL; i++) {
        if (!g_pool[i].used || g_pool[i].slot != slot || g_pool[i].lent) continue;
        g_pool[i].lent = true;
        *sa = g_pool[i].sa;
        mine = true;
        break;
    }
    POOL_UNLOCK;
    if (mine) {
        sandbox_describe_from(sa, m);
        // Fresh arena, same memory. See the note above. Only the caller's copy
        // needs it: the pool holds the BLOCKS, and the next acquire initialises
        // the arena again from them, so there is nothing to write back.
        arena_init(&sa->arena, sa->arena_mem, m->arena_size);
        *pooled = true;
        return true;
    }

    if (!sandbox_alloc(sa, m, PKG_STACK_BYTES)) {
        // Out of memory with idle slots still held is the one case the pool
        // must never cause. Give them all back and try once more before
        // reporting failure, since failing here means running a package
        // unprotected.
        if (!apps_pool_reclaim()) return false;
        if (!sandbox_alloc(sa, m, PKG_STACK_BYTES)) return false;
    }

    POOL_LOCK;
    for (int i = 0; i < SANDBOX_POOL; i++) {
        if (g_pool[i].used) continue;
        g_pool[i].used = true;
        g_pool[i].slot = slot;
        g_pool[i].lent = true;
        g_pool[i].sa = *sa;
        *pooled = true;
        break;
    }
    POOL_UNLOCK;
    // No free entry: the sandbox is real, just transient. `pooled` stays false
    // so the caller frees it rather than looking for a slot that never existed.
    return true;
}

// Below this share of the heap, the pool stops being worth having.
//
// Keeping a package's stack and heap between calls is a LUXURY: it saves a
// fifteen-kilobyte allocation cycle, which is worth having when there is room
// and worth nothing at all when there is not. So it evaporates under pressure
// rather than needing anyone to ask — a cache that has to be managed by hand is
// a cache that is still full when it matters.
//
// A share rather than a fixed number, because the part this has to survive on
// next has half the memory and a fixed threshold tuned here would be either
// meaningless or fatal there.
#define POOL_KEEP_ABOVE_FRACTION 4      // keep only while a quarter of the heap is free

static bool memory_is_tight(void) {
    uint32_t total = heap_total();
    return total && heap_free() < total / POOL_KEEP_ABOVE_FRACTION;
}

// Give back every slot nobody is inside. Returns the bytes released.
uint32_t apps_pool_reclaim(void) {
    uint32_t before = heap_free();
    // One at a time: the entry is taken out of the table under the lock and
    // freed outside it, so the allocator is never called with interrupts masked
    // and the other core can never find a half-released entry.
    for (;;) {
        SandboxAlloc dead{};
        bool got = false;
        POOL_LOCK;
        for (int i = 0; i < SANDBOX_POOL; i++) {
            if (!g_pool[i].used || g_pool[i].lent) continue;
            dead = g_pool[i].sa;
            memset(&g_pool[i], 0, sizeof(g_pool[i]));
            got = true;
            break;
        }
        POOL_UNLOCK;
        if (!got) break;
        sandbox_free(&dead);
    }
    uint32_t after = heap_free();
    return after > before ? after - before : 0;
}

// Give back the entries nobody has run a package on for POOL_IDLE_MS.
//
// The pool keeps a task's stack and heap between runs, which is worth having
// while somebody is running one command after another and worth nothing after.
// It used to be held until the task ENDED, and a shell never ends: two SSH
// sessions and the console that had each run one package held 70 KB between
// them for as long as they were logged in, in three blocks in the middle of
// the heap.
#define POOL_IDLE_MS 10000u
void apps_pool_release_idle(uint32_t now_ms) {
    for (;;) {
        SandboxAlloc dead{};
        bool got = false;
        POOL_LOCK;
        for (int i = 0; i < SANDBOX_POOL; i++) {
            if (!g_pool[i].used || g_pool[i].lent) continue;
            if ((uint32_t)(now_ms - g_pool[i].idle_since) < POOL_IDLE_MS) continue;
            dead = g_pool[i].sa;
            memset(&g_pool[i], 0, sizeof(g_pool[i]));
            got = true;
            break;
        }
        POOL_UNLOCK;
        if (!got) break;
        sandbox_free(&dead);
    }
}

// The deepest any package stack has been, across every one seen so far.
//
// Read by scanning up from the base for the first byte the paint no longer
// covers. It is the number that says whether FW_CALL_RESERVE is right, and it
// is why that constant is no longer a guess.
static uint32_t g_stack_peak;
static uint32_t g_stack_size;

static void note_stack_peak(const SandboxAlloc *sa) {
    if (!sa->stack || !sa->stack_bytes) return;
    const uint8_t *p = (const uint8_t *)sa->stack;
    uint32_t untouched = 0;
    while (untouched < sa->stack_bytes && p[untouched] == STACK_PAINT) untouched++;
    uint32_t used = sa->stack_bytes - untouched;
    if (used > g_stack_peak) { g_stack_peak = used; g_stack_size = sa->stack_bytes; }
}

void apps_stack_peak(uint32_t *used, uint32_t *size) {
    if (used) *used = g_stack_peak;
    if (size) *size = g_stack_size;
}

// Start the measurement again.
//
// The peak is a high-water mark across every package that has run, so ONE
// package that deliberately exhausts its stack sets it for the rest of the
// uptime — and `mpu` then reports that the reserve is too small on a device
// where nothing is wrong. Being able to clear it is what makes the number a
// measurement rather than a memory of the worst thing ever attempted.
void apps_stack_peak_reset(void) {
    g_stack_peak = 0;
    g_stack_size = 0;
}

static void sandbox_return(SandboxAlloc *sa, bool pooled) {
    note_stack_peak(sa);
    if (!pooled) { sandbox_free(sa); return; }
    // Held only while there is room to spare. Under pressure the block goes
    // straight back, which costs the next call an allocation and is exactly the
    // right trade at that point. Asked before the lock, because it reads the
    // heap and the lock is for the table only.
    bool tight = memory_is_tight();

    SandboxAlloc dead{};
    bool found = false, release = false;
    POOL_LOCK;
    for (int i = 0; i < SANDBOX_POOL; i++) {
        if (!g_pool[i].lent || g_pool[i].sa.stack_raw != sa->stack_raw) continue;
        found = true;
        g_pool[i].lent = false;
        g_pool[i].idle_since = task_now_ms();
        if (tight) {
            dead = g_pool[i].sa;
            release = true;
            memset(&g_pool[i], 0, sizeof(g_pool[i]));
        }
        break;
    }
    POOL_UNLOCK;

    if (release)     sandbox_free(&dead);
    else if (!found) sandbox_free(sa);      // lent from no slot: transient after all
}

// The scheduler is reusing a task slot, so whatever it held is nobody's now.
//
// Without this the pool would hand a dead task's stack to whatever pid landed
// in the same slot next, and hold the memory for the life of the device.
static void pkg_tasks_reap_unstarted(void);
extern "C" void apps_task_ended(int slot) {
    pkg_tasks_reap_unstarted();
    for (;;) {
        SandboxAlloc dead{};
        bool got = false, release = false;
        POOL_LOCK;
        for (int i = 0; i < SANDBOX_POOL; i++) {
            if (!g_pool[i].used || g_pool[i].slot != slot) continue;
            // Still lent means the task died inside a call. The memory cannot
            // be freed from here — the call may still be unwinding on another
            // core — so the slot is disowned and the block leaks rather than
            // being handed to somebody still using it. Rare, and the safe
            // direction.
            if (!g_pool[i].lent) { dead = g_pool[i].sa; release = true; }
            memset(&g_pool[i], 0, sizeof(g_pool[i]));
            got = true;
            break;
        }
        POOL_UNLOCK;
        if (!got) break;
        if (release) sandbox_free(&dead);
    }
}

// How much the pool is holding, for meminfo to report.
uint32_t apps_pool_bytes(void) {
    MpuBlockPlan sp, ap;
    if (!mpu_v8_plan_block(PKG_STACK_TOTAL, &sp)) return 0;
    if (!mpu_v8_plan_block(PKG_ARENA_BYTES, &ap)) return 0;
    uint32_t n = 0;
    for (int i = 0; i < SANDBOX_POOL; i++) if (g_pool[i].used) n++;
    return n * (sp.alloc_bytes + ap.alloc_bytes);
}

// Copy an argument vector into the package's own memory.
//
// A registered command is called with (argc, argv), and argv points into the
// SHELL's memory — its line buffer and the pointer array beside it. A sandboxed
// package cannot read that. Not "should not": the regions describe its own five
// blocks and unprivileged code gets no default memory map, so the first look at
// argv[1] is a data access violation inside the package, at whatever line
// happens to touch it first.
//
// That is why `bench` and `stress` ran and `calc 2 ^ 3 ^ 2` did not — the two
// that were given no arguments never read the vector.
//
// So the vector is rebuilt at the top of the package's own stack: the strings
// first, growing down, then the array of pointers to them. The package's stack
// top moves below all of it, which is also what keeps it from being overwritten
// the moment the package pushes a frame.
//
// Returns the new argv, or null if the arguments do not fit — a command with
// more text than its stack can hold is refused rather than truncated, because
// a package acting on half its arguments is worse than one that did not run.
#define PKG_ARGV_MAX      32
#define PKG_ARGV_RESERVE  512      // never eat more than this of the stack

static char **marshal_argv(void *stack_base, uint32_t *stack_top_inout,
                           int argc, char **argv) {
    if (argc < 0 || argc > PKG_ARGV_MAX) return nullptr;
    uint8_t *floor = (uint8_t *)stack_base + *stack_top_inout - PKG_ARGV_RESERVE;
    uint8_t *p = (uint8_t *)stack_base + *stack_top_inout;

    char *copied[PKG_ARGV_MAX];
    for (int i = argc - 1; i >= 0; i--) {
        uint32_t n = argv[i] ? (uint32_t)strlen(argv[i]) + 1u : 1u;
        if ((uint32_t)(p - floor) < n) return nullptr;
        p -= n;
        if (argv[i]) memcpy(p, argv[i], n);
        else         p[0] = 0;
        copied[i] = (char *)p;
    }

    // The pointer array, below the strings and eight-byte aligned so the stack
    // that starts under it is aligned too.
    p = (uint8_t *)((uintptr_t)p & ~(uintptr_t)7);
    uint32_t need = (uint32_t)(argc + 1) * sizeof(char *);
    if ((uint32_t)(p - floor) < need) return nullptr;
    p -= need;
    p = (uint8_t *)((uintptr_t)p & ~(uintptr_t)7);
    char **out = (char **)p;
    for (int i = 0; i < argc; i++) out[i] = copied[i];
    out[argc] = nullptr;

    *stack_top_inout = (uint32_t)(p - (uint8_t *)stack_base);
    return out;
}

// Reachable from the host test, which is the only place the boundary arithmetic
// above can be exercised — on a board it either works or produces a fault
// somewhere inside a package.
char **marshal_argv_for_test(void *base, uint32_t *top, int argc, char **argv) {
    return marshal_argv(base, top, argc, argv);
}

void app_enter(const LoadedApp *app, TaskAppMem *saved, bool *had_saved) {
    *had_saved = task_app_mem_get(saved);
    if (!app) return;
    TaskAppMem m;
    describe(app, &m);
    task_app_mem_set(&m);
}

void app_leave(const TaskAppMem *saved, bool had_saved) {
    if (had_saved) task_app_mem_set(saved);
    else           task_app_mem_clear();
}

// Run package code, sandboxed if this board can and privileged if it cannot.
//
// The fallback is deliberate and is not silent: `apps` and `mpu` both say which
// a package got. An RP2040 cannot afford the regions, and refusing to run
// packages there would be a worse answer than running them the way they have
// always run.
// `require_sandbox` is true for a task a PACKAGE spawned.
//
// The foreground command keeps its fallback: somebody typed it, the warning is
// on their screen, and refusing to run a package on a device that is merely
// short of memory would be the worse trade.
//
// A spawned task is different. It exists because the package asked for a second
// thread, and the whole reason apps_spawn_in_sandbox exists is that a task
// started any other way runs privileged with no regions registered — which is
// how a package used to escape its sandbox simply by asking for a thread.
// Letting it run unsandboxed when the pool is empty re-opens exactly that, and
// nobody is watching to read the warning.
// A larger heap for one call, when the package's header asks for one
// (RPC_APP_HEAP_KB) and the board has it: as much of the request as leaves
// ARENA_SPARE of the heap free AND two blocks of ARENA_KEEP_BLOCK still to be
// had, in 4 KB steps, never less than the default. The second condition is
// the one that matters on a fragmented heap: on a Pico 2 W the arena took the
// largest block, left 24 KB free in pieces, and the full-screen app the
// package then started could not find the 6 KB its grid needs. Its own
// allocation, given back when the call returns, like a non-default stack; the
// pool only ever holds default-sized blocks. False when the request cannot be
// met at all, and the caller then uses the default arena: still sandboxed,
// with less memory, which the package can see and report (the wasm package
// does).
#define ARENA_SPARE      (24u * 1024u)
#define ARENA_KEEP_BLOCK (8u * 1024u)

// The heap a package's sandbox gets when it does not ask for more: the 12 KB
// default, or a token block for a package that says it never allocates
// (RPC_APP_F_NO_HEAP). A block of some size rather than none, so the sandbox
// keeps its shape and fw_malloc answers null instead of finding no arena.
#define PKG_ARENA_TOKEN 256u
uint32_t apps_arena_default(uint32_t flags) {
    return (flags & RPC_APP_F_NO_HEAP) ? PKG_ARENA_TOKEN : PKG_ARENA_BYTES;
}

uint32_t apps_arena_request(uint32_t flags) {
    uint32_t kb = (flags >> 8) & 0xffu;
    return kb * 1024u;
}

static bool sandbox_alloc_large(SandboxAlloc *sa, TaskAppMem *m, uint32_t stack_bytes,
                                uint32_t want) {
    uint32_t free_now = heap_free();
    uint32_t cap = free_now > ARENA_SPARE ? free_now - ARENA_SPARE : 0;
    if (want > cap) want = cap & ~4095u;
    for (; want > PKG_ARENA_BYTES; want -= 4096u) {
        if (!sandbox_alloc(sa, m, stack_bytes, want)) continue;
        // Two, because a full-screen app's grid is two allocations (the frame
        // it draws and the frame last sent), each 6 KB at 80x24.
        void *probe1 = malloc(ARENA_KEEP_BLOCK);
        void *probe2 = probe1 ? malloc(ARENA_KEEP_BLOCK) : nullptr;
        free(probe2);
        free(probe1);
        if (probe2) return true;
        sandbox_free(sa);
    }
    return false;
}

// --- a sandbox, or a decision about going without one ---------------------------
//
// THE WARNING THAT USED TO BE HERE ran the package anyway. "Not enough memory to
// sandbox 'bench' — it is running with full privileges" was printed seven times
// on a Pico 2 W an hour into use, and bench ran seven times as the OS. A short
// heap is not a reason to drop the protection: it is a reason to make room. So
// the order is core/sbxladder.h's — allocate; give back the pool; unload idle
// packages one by one — and only then, where a person is at the terminal, ask,
// defaulting to No. Everywhere else it is refused, with the reason.

// Where a person can be asked, and how. session.cpp has the real ones; these are
// what the host suites (and a build without a session) get: nobody to ask.
__attribute__((weak)) bool apps_person_at_terminal(void) { return false; }
__attribute__((weak)) void apps_read_answer(const char *, char *buf, unsigned cap) {
    if (cap) buf[0] = 0;
}

uint32_t apps_evict_one(void);

// Boot's load of every installed package (pkg.cpp): nobody is asked then.
static volatile bool g_loading_at_boot;
void apps_boot_loading(bool on) { g_loading_at_boot = on; }

struct SbxCtx {
    const LoadedApp *app;
    SandboxAlloc    *sa;
    TaskAppMem      *m;
    bool            *pooled;
    uint32_t         stack_bytes;
    uint32_t         large;
    bool             require_sandbox;
    // Never from the pool: the sandbox is taken by one task for another (a
    // package's spawn), and pool entries belong to the task that takes them.
    bool             no_pool;
};

static bool sbx_try(void *c) {
    SbxCtx *x = (SbxCtx *)c;
    *x->pooled = false;
    if (x->large > PKG_ARENA_BYTES && sandbox_alloc_large(x->sa, x->m, x->stack_bytes, x->large))
        return true;
    // A package that never allocates: its own small block, never pooled (the
    // pool's blocks are the default size, and lending one would hand the 12 KB
    // straight back).
    uint32_t arena = apps_arena_default(x->app->header.flags);
    if (arena != PKG_ARENA_BYTES || x->no_pool)
        return sandbox_alloc(x->sa, x->m, x->stack_bytes, arena);
    return sandbox_acquire(x->sa, x->m, x->pooled, x->stack_bytes);
}
static uint32_t sbx_reclaim(void *) {
    bb_note_phase("apps: sandbox: giving back the pool");
    return apps_pool_reclaim();
}
static uint32_t sbx_evict(void *) {
    bb_note_phase("apps: sandbox: unloading an idle package");
    return apps_evict_one();
}
bool swap_make_room_step(void);
static bool sbx_page_out(void *) {
    bb_note_phase("apps: sandbox: paging");
    // Compaction first: the memory a page-out frees may need moving blocks to
    // join up before it is one piece.
    return heap_compact_step() || swap_make_room_step();
}
static SbxAsk sbx_who(void *c) {
    SbxCtx *x = (SbxCtx *)c;
    if (x->require_sandbox || g_loading_at_boot) return SBX_ASK_NOBODY;
    return apps_person_at_terminal() ? SBX_ASK_PERSON : SBX_ASK_NOBODY;
}
// Seen at the console of a Pico 2 (n, Enter and Ctrl+C refused, y ran it).
// DEVICE-UNCONFIRMED over SSH with a terminal, which takes the same path
// through sudo_can_ask and read_field.
static bool sbx_ask(void *c) {
    SbxCtx *x = (SbxCtx *)c;
    const char *n = x->app->header.name;
    out_warnp("apps", "No memory for the sandbox of '%s', even after unloading idle packages.", n);
    out_multi("  The sandbox keeps a package inside its own memory: it cannot read or change");
    out_multi("  the system's memory, other programs, or files it was not given. Without it,");
    out_multi("  '%s' runs with the operating system's full privileges.", n);
    char q[64], a[8];
    snprintf(q, sizeof(q), "  Run %s without its sandbox? [y/N]", n);
    apps_read_answer(q, a, sizeof(a));
    return sbx_answer_is_yes(a);
}

// 1: sandboxed (sa/m/pooled filled). 0: run without one, because this board or
// this package has none, or because a person said so. -1: refused, said why.
static int sandbox_get(const LoadedApp *app, SandboxAlloc *sa, TaskAppMem *m, bool *pooled,
                       uint32_t stack_bytes, bool require_sandbox, bool no_pool = false) {
    *pooled = false;
    if (!sandbox_supported() || !app->veneer_gates) return 0;
    SbxCtx x{app, sa, m, pooled, stack_bytes, apps_arena_request(app->header.flags),
             require_sandbox, no_pool};
    // Agreed to already for this use (its app_main a moment ago): the same
    // answer, not the same question twice. A sandbox that has become available
    // since is still taken.
    if (!require_sandbox && task_shell()->unboxed_ok == app->image)
        return sbx_try(&x) ? 1 : 0;
    SbxSteps st{&x, sbx_try, sbx_reclaim, sbx_evict, sbx_who, sbx_ask, sbx_page_out};
    bb_note_phase("apps: getting a sandbox");
    switch (sbx_obtain(&st)) {
    case SBX_BOXED:
        bb_note_phase("apps: sandboxed");
        return 1;
    case SBX_UNBOXED_ASKED:
        task_shell()->unboxed_ok = app->image;
        log_addf(LOG_K_WARN, "apps: '%s' ran without its sandbox (not enough memory; a person agreed)",
                 app->header.name);
        return 0;
    default:
        if (require_sandbox)
            // Short: an out_err line is cut at 96 characters (LOG_LINE_MAX).
            out_errp("apps", "'%s' asked for a task; no memory to sandbox it, so it "
                             "did not start.", app->header.name);
        else if (sbx_who(&x) == SBX_ASK_PERSON)
            out_errp("apps", "'%s' was not run: no memory for its sandbox.", app->header.name);
        else
            out_errp("apps", "'%s' was not run: no memory for its sandbox, and nobody to ask.",
                     app->header.name);
        if (!require_sandbox)
            out_multi("  'freeup' shows what is holding memory; 'meminfo -v' how it is split up.");
        return -1;
    }
}

// `pre`, when given, is a sandbox already obtained for this call (and `pre_m` the
// description that went with it): a spawned task's, taken before the task was
// created so that a spawn that cannot have one fails at fw_task_spawn. It is
// given back here like any other.
static int app_run_stack(const LoadedApp *app, int (*fn)(int), int arg,
                         uint32_t stack_bytes, bool require_sandbox, bool *refused = nullptr,
                         SandboxAlloc *pre = nullptr, const TaskAppMem *pre_m = nullptr) {
    TaskAppMem saved;
    bool had_saved = false;
    TaskAppMem m;
    describe(app, &m);

    SandboxAlloc sa;
    bool pooled = false;
    int got;
    if (pre) {
        sa = *pre;
        m.stack = pre_m->stack;   m.stack_size = pre_m->stack_size;
        m.arena = pre_m->arena;   m.arena_size = pre_m->arena_size;
        got = 1;
    } else {
        got = sandbox_get(app, &sa, &m, &pooled, stack_bytes, require_sandbox);
    }
    if (got < 0) {
        if (refused) *refused = true;
        return -1;
    }
    bool boxed = got > 0;

    had_saved = task_app_mem_get(&saved);
    task_app_mem_set(&m);
    if (boxed) task_arena_set(&sa.arena);

    // The GOT origin r9 must hold in package code; 0 for a non-PIC package, and
    // then both paths below are exactly what they were.
    uint32_t pic = app_pic_base(app);
    int ret;
    if (boxed) {
        ret = sandbox_enter((void *)fn, arg, nullptr,
                            (uint8_t *)sa.stack + m.stack_size,
                            app_return_gate(app), app_enter_gate(app),
                            app_exit_gate(app), m.stack_size, pic);
    } else if (pic) {
        ret = app_call_direct((void *)fn, arg, nullptr, pic);
    } else {
        ret = fn(arg);
    }

    if (boxed) { task_arena_set(nullptr); sandbox_return(&sa, pooled); }
    bb_note_phase("apps: sandbox returned");
    app_leave(&saved, had_saved);
    // The alarm cannot print — it fires inside an arbitrary instruction — so it
    // leaves a flag and this says what happened, back in task context. A fault
    // handler cannot print either, for a different reason, and leaves its
    // report the same way.
    if (sandbox_took_call_back()) {
        fault_report_contained();
        out_errp("apps", "'%s' was stopped. The shell is fine.",
                 app->header.name);
    }
    return ret;
}

int app_run(const LoadedApp *app, int (*fn)(int), int arg) {
    return app_run_stack(app, fn, arg, PKG_STACK_BYTES, /*require_sandbox*/false);
}

// app_run, saying whether it did not run because no sandbox could be had.
static int app_run_checked(const LoadedApp *app, int (*fn)(int), int arg, bool *refused) {
    *refused = false;
    return app_run_stack(app, fn, arg, PKG_STACK_BYTES, /*require_sandbox*/false, refused);
}

// --- tasks a package spawns --------------------------------------------------
//
// A package that called fw_task_spawn used to escape its own sandbox, and it
// did not have to try: task_spawn starts every task with app_mem_set false, so
// the new task ran with the OS's own privileges AND with no regions registered
// — which meant every pointer it handed the ABI passed unchecked as well,
// because the checks read the calling task's regions and there were none.
//
// So a sandboxed package got out of the sandbox by asking for a second thread.
//
// The task now starts in a shim that re-enters the package's sandbox first: its
// own stack, its own arena, the same code and data regions, unprivileged. The
// entry costs one table slot and one extra frame, and it is the difference
// between the sandbox being a property of the package and a property of
// whichever call happened to enter it.
struct PkgTask {
    bool     used;
    void    *image;        // which package it belongs to
    int    (*fn)(int);
    int      arg;
    uint32_t stack;        // what the package asked for, and must actually get
    // The sandbox, obtained at the spawn (see apps_spawn_in_sandbox).
    bool         pre;
    bool         started;  // the shim has taken it
    int          pid;
    uint32_t     gen;      // which spawn holds this entry (see apps_spawn_in_sandbox)
    SandboxAlloc sa;
    TaskAppMem   m;
};
static PkgTask g_pkg_tasks[8];

static bool pkg_tasks_pending(const void *image) {
    for (unsigned i = 0; i < sizeof(g_pkg_tasks) / sizeof(g_pkg_tasks[0]); i++)
        if (g_pkg_tasks[i].used && g_pkg_tasks[i].image == image) return true;
    return false;
}

// Run fn(arg) inside the sandbox of the package that owns `image`.
static bool run_in_image(void *image, int (*fn)(int), int arg, uint32_t stack, int *ret,
                         SandboxAlloc *pre, const TaskAppMem *pre_m) {
    for (int i = 0; i < APPS_MAX; i++) {
        if (!g_used[i] || g_apps[i].image != image) continue;
        *ret = app_run_stack(&g_apps[i], fn, arg, stack, /*require_sandbox*/true, nullptr,
                             pre, pre_m);
        return true;
    }
    return false;
}

static int pkg_task_shim(void *v) {
    PkgTask *e = (PkgTask *)v;
    lock_hw_enter();
    e->started = true;
    lock_hw_exit();
    int r = 0;
    if (!run_in_image(e->image, e->fn, e->arg, e->stack, &r,
                      e->pre ? &e->sa : nullptr, e->pre ? &e->m : nullptr)) {
        // The package was unloaded between the spawn and this task getting a
        // turn. Running its code now would be running code the heap has taken
        // back, so the task simply ends, and gives back the sandbox it was
        // never going to use.
        if (e->pre) sandbox_free(&e->sa);
        r = -1;
    }
    e->pre = false;
    e->used = false;
    return r;
}

// A spawned task that ended without its shim ever running (killed before its
// first turn) still holds the sandbox taken for it. Called when a task slot is
// recycled, which is after the task is gone.
static void pkg_tasks_reap_unstarted(void) {
    for (unsigned i = 0; i < sizeof(g_pkg_tasks) / sizeof(g_pkg_tasks[0]); i++) {
        PkgTask *e = &g_pkg_tasks[i];
        bool dead = false;
        lock_hw_enter();
        if (e->used && e->pre && !e->started && e->pid > 0) {
            const TaskInfo *ti = task_find(e->pid);
            dead = !ti || ti->state == TASK_DONE || ti->state == TASK_FREE;
            if (dead) e->started = true;    // claimed here, so the shim cannot
        }
        lock_hw_exit();
        if (!dead) continue;
        sandbox_free(&e->sa);
        e->pre = false;
        e->used = false;
    }
}

// Spawn a task that will run package code, inside that package's sandbox.
//
// Returns -1 when the caller is not inside a package, so fw_task_spawn can fall
// back to an ordinary task — the shell and the OS's own code spawn tasks too.
extern "C" int apps_spawn_in_sandbox(const char *name, int (*fn)(int), void *arg,
                                     uint32_t stack) {
    TaskAppMem m;
    if (!task_app_mem_get(&m) || !m.text) return -1;

    static uint32_t s_gen;
    for (unsigned i = 0; i < sizeof(g_pkg_tasks) / sizeof(g_pkg_tasks[0]); i++) {
        // Claimed under the lock, with a number of its own: two cores can spawn
        // at once, and the pid written below must land on THIS spawn's entry,
        // not on one the task already finished with and another spawn took.
        uint32_t mygen = 0;
        lock_hw_enter();
        if (!g_pkg_tasks[i].used) {
            g_pkg_tasks[i].used    = true;
            g_pkg_tasks[i].pre     = false;
            g_pkg_tasks[i].started = false;
            g_pkg_tasks[i].pid     = 0;
            if (++s_gen == 0) ++s_gen;      // 0 means "not claimed"
            g_pkg_tasks[i].gen     = mygen = s_gen;
        }
        lock_hw_exit();
        if (!mygen) continue;
        g_pkg_tasks[i].image = (void *)m.text;
        g_pkg_tasks[i].fn    = fn;
        g_pkg_tasks[i].arg   = (int)(uintptr_t)arg;
        // The SANDBOX stack is what the package asked for, and it asked for a
        // reason — stress gives its filesystem workers four kilobytes because
        // littlefs needs them.
        uint32_t want = stack ? stack : PKG_STACK_BYTES;
        g_pkg_tasks[i].stack = want;

        // The TASK stack depends on whether the sandbox will actually be set
        // up. When it is, the package runs on the sandbox stack and this one
        // only carries the shim — find the image, call app_run_stack — so the
        // minimum is ample. When it is not, app_run_stack calls the package
        // function directly on THIS stack, and then this stack has to hold what
        // the sandbox stack would have: what the package asked for AND the
        // firmware reserve, because every ABI call runs firmware on it.
        // fw_shell_run alone runs the whole shell line runner there.
        //
        // "Will it be boxed" is app_run_stack's own test, not just "can this
        // board sandbox": a package without veneer gates is run directly even
        // on RP2350, and used to get 2 KB for it. (A board that can box and is
        // merely short of memory refuses a spawned task instead; see there.)
        //
        // Getting that backwards is a stack overflow whose cause looks like
        // anything but a stack size, which is how the first version of this
        // went wrong, and the second.
        const LoadedApp *owner = nullptr;
        for (int k = 0; k < APPS_MAX; k++)
            if (g_used[k] && g_apps[k].image == m.text) { owner = &g_apps[k]; break; }
        bool boxed = sandbox_supported() && owner && owner->veneer_gates;
        uint32_t task_stack = boxed ? TASK_STACK_MIN : want + FW_CALL_RESERVE;
        if (task_stack < TASK_STACK_MIN) task_stack = TASK_STACK_MIN;

        // THE SANDBOX IS TAKEN HERE, before the task exists. It used to be the
        // new task's first act, so a spawn on a short heap returned a pid for a
        // task that then refused to run: the package's own "could not start"
        // path never ran, a busy flag it had set stayed set until a reboot, and
        // `novad1 start` said "Running as task 13" right under the refusal. Now
        // a spawn that cannot be sandboxed fails as a spawn. Not from the pool:
        // a pool entry belongs to the task that takes it, and this one is taken
        // by the caller for another task.
        if (boxed) {
            TaskAppMem pm;
            describe(owner, &pm);
            bool pooled = false;
            int got = sandbox_get(owner, &g_pkg_tasks[i].sa, &pm, &pooled, want,
                                  /*require_sandbox*/true, /*no_pool*/true);
            if (got < 0) { g_pkg_tasks[i].used = false; return -1; }
            if (got > 0) { g_pkg_tasks[i].m = pm; g_pkg_tasks[i].pre = true; }
        }

        int pid = task_spawn(name, "(package)", pkg_task_shim, &g_pkg_tasks[i],
                             task_stack, AFFINITY_ANY);
        if (pid < 0) {
            if (g_pkg_tasks[i].pre) sandbox_free(&g_pkg_tasks[i].sa);
            g_pkg_tasks[i].pre = false;
            g_pkg_tasks[i].used = false;
            return pid;
        }
        lock_hw_enter();
        if (g_pkg_tasks[i].gen == mygen && !g_pkg_tasks[i].started) g_pkg_tasks[i].pid = pid;
        lock_hw_exit();
        return pid;
    }
    return -1;      // no slot: the caller reports the failure rather than
                    // quietly spawning something unprotected
}

bool app_run_owner(const void *owner, int (*fn)(int, char **), int argc,
                   char **argv, int *ret) {
    if (!owner) return false;
    for (int i = 0; i < APPS_MAX; i++) {
        if (!g_used[i] || g_apps[i].image != owner) continue;

        // Said HERE rather than left to sandbox_enter, because by the time that
        // refuses, the message has to be reconstructed from a return code and
        // this is the only place that knows which command was being asked for.
        //
        // The route in is fw_shell_run: a package command can run a shell
        // command, and until this check the shell would dispatch straight back
        // into a package on the same task — overwriting the outer call's way
        // home. It killed the device on `novad1 service restart`.
        if (sandbox_in_package()) {
            out_errp("apps", "'%s' cannot run while another package command is "
                             "already running on this task.", g_apps[i].header.name);
            out_multi("  A package that needs one runs it in a task of its own.");
            *ret = 1;
            return true;
        }
        // A registered command takes two arguments where app_main takes one, so
        // the shim carries both. Reinterpreting the pointer is safe because the
        // call is made in assembly from registers rather than through this type:
        // r0 and r1 are argc and argv under AAPCS either way.
        LoadedApp *a = &g_apps[i];
        TaskAppMem saved, m;
        bool had_saved;
        describe(a, &m);
        SandboxAlloc sa;
        bool pooled = false;
        // A package command is where a larger heap is wanted (RPC_APP_HEAP_KB):
        // the default arena when the board cannot spare it (sandbox_get).
        int got = sandbox_get(a, &sa, &m, &pooled, PKG_STACK_BYTES, /*require_sandbox*/false);
        if (got < 0) { *ret = 1; return true; }
        bool boxed = got > 0;
        had_saved = task_app_mem_get(&saved);
        task_app_mem_set(&m);
        if (boxed) task_arena_set(&sa.arena);
        uint32_t pic = app_pic_base(a);
        if (boxed) {
            uint32_t top = m.stack_size;
            char **boxed_argv = marshal_argv(sa.stack, &top, argc, argv);
            if (!boxed_argv) {
                out_errp("apps", "'%s' was given more arguments than its stack "
                                 "can hold.", a->header.name);
                *ret = 1;
            } else {
                bb_note_phase("apps: entering the command");
                *ret = sandbox_enter((void *)fn, argc, boxed_argv,
                                     (uint8_t *)sa.stack + top,
                                     app_return_gate(a), app_enter_gate(a),
                                     app_exit_gate(a), top, pic);
            }
        } else if (pic) {
            *ret = app_call_direct((void *)fn, argc, argv, pic);
        } else {
            *ret = fn(argc, argv);
        }
        // CHECKPOINTS, because this is the path a package COMMAND takes and it
        // had none. `havoc fault` is a registered command, so it comes through
        // here rather than through app_run_stack — and a fault contained inside
        // it left a report that could not say whether the unwind had finished,
        // because the only marker after sandbox_enter was in the other function.
        bb_note_phase("apps: the command returned");
        if (boxed) { task_arena_set(nullptr); sandbox_return(&sa, pooled); }
        bb_note_phase("apps: sandbox released");
        app_leave(&saved, had_saved);
        bb_note_phase("apps: left the package");
        // A full-screen app's screen is the task's, not the package's: one that
        // was stopped, faulted, or simply returned without fw_tui_end left it
        // claimed, and every later full-screen app anywhere was refused ("already
        // open on another terminal"). Given back here when this task still has it.
        fw_tui_end();
        if (sandbox_took_call_back()) {
            if (task_stop_ignored_ms())
                // Taken back by sandbox_svc: asked to stop and did not.
                out_errp("apps", "'%s' did not stop when asked, so its command was ended.",
                         a->header.name);
            else {
                // The handler recorded and returned; this is where it gets read
                // out. Nothing was printed inside the fault itself, on purpose —
                // see the note on fault_report_contained.
                fault_report_contained();
                out_errp("apps", "'%s' was stopped. The shell is fine.",
                         a->header.name);
            }
        }
        return true;
    }
    return false;
}

bool app_enter_owner(const void *owner, TaskAppMem *saved, bool *had_saved) {
    *had_saved = false;
    if (!owner) return false;                  // a built-in: nothing to protect
    for (int i = 0; i < APPS_MAX; i++) {
        if (!g_used[i] || g_apps[i].image != owner) continue;
        app_enter(&g_apps[i], saved, had_saved);
        return true;
    }
    return false;
}

// Store with `uses` already counted: a load for a command that is about to run
// is in use from the moment it is visible, or the quiet-time sweep on another
// task could unload it before that command gets to it.
// The writable half as app_main left it, for the cache: a package taken from the
// cache gets this back before its command runs, so it starts the way a fresh
// load would. False when it could not be taken (no memory); the package is then
// unloaded after use as before, never kept.
static bool take_snapshot(const LoadedApp *app, AppUse *u) {
    u->snap = nullptr;
    u->snap_len = 0;
    u->snap_ok = false;
    if (!app->data || !app->data_size) { u->snap_ok = true; return true; }
    uint32_t n = cache_snapshot_len((const uint8_t *)app->data, app->data_size);
    // Too big for the cache ever to keep it: no copy, so it is unloaded after use.
    if (!cache_could_keep(heap_total(), app->bytes_allocated + n)) return false;
    if (n) {
        u->snap = (uint8_t *)malloc(n);
        if (!u->snap) return false;
        memcpy(u->snap, app->data, n);
    }
    u->snap_len = n;
    u->snap_ok = true;
    return true;
}

static void drop_snapshot(AppUse *u) {
    free(u->snap);
    u->snap = nullptr;
    u->snap_len = 0;
    u->snap_ok = false;
    u->cached = false;
}

static LoadedApp *store_in_use(const LoadedApp *app, uint16_t uses, bool snapshot = false) {
    TableGuard held;
    if (find(app->header.name)) return nullptr;      // already resident
    for (int i = 0; i < APPS_MAX; i++) {
        if (!g_used[i]) {
            g_apps[i] = *app;      // image/veneer pointers copy over and stay valid
            g_use[i].last_ms = task_now_ms();
            g_use[i].uses = uses;
            g_use[i].cached = false;
            if (!snapshot || !take_snapshot(app, &g_use[i])) {
                g_use[i].snap = nullptr;
                g_use[i].snap_len = 0;
                g_use[i].snap_ok = false;
            }
            // The entry is complete before the slot says so: a lookup on the
            // other core reads g_used first and then the entry.
            __atomic_thread_fence(__ATOMIC_RELEASE);
            g_used[i] = true;
            return &g_apps[i];
        }
    }
    return nullptr;
}

LoadedApp *apps_store(const LoadedApp *app) { return store_in_use(app, 0); }

bool apps_resident(const char *name) {
    return name && find(name) != nullptr;
}

// A task the package asked for that has not finished (pkg_tasks_pending, from
// the spawn, not from its first turn: `httpd bg` returns before its server task
// runs, and an unload in that gap ended the server before it started).

// Is anything using resident package i? Under the table lock.
static bool in_use_locked(int i) {
    const void *img = g_apps[i].image;
    return g_use[i].uses || task_app_mem_holder(img) >= 0 || pkg_tasks_pending(img);
}

// Unload resident package i. Under the table lock, and only once nothing uses it.
static void unload_locked(int i) {
    LoadedApp *a = &g_apps[i];
    // Order matters: drop the commands FIRST (while the code they point into is
    // still mapped), then free the image. The reverse would leave the registry
    // holding function pointers into freed memory for the moment between.
    cmd_remove_owner(a->image);
    unload_image(a);
    drop_snapshot(&g_use[i]);
    g_used[i] = false;
}

static int index_of(const char *name) {
    for (int i = 0; i < APPS_MAX; i++)
        if (g_used[i] && strcmp(g_apps[i].header.name, name) == 0) return i;
    return -1;
}

bool apps_unload(const char *name) {
    TableGuard held;
    int i = index_of(name);
    if (i < 0) return false;
    // Nobody may be INSIDE it, or about to be.
    //
    // A task parks on every ABI call a package makes, so the shell can sit
    // halfway through a package's command indefinitely while something else —
    // a background job running `unload`, a second session — removes it. Freeing
    // the image there leaves that task about to resume into code the heap has
    // taken back, and it will hand the same address to the next malloc.
    //
    // Refusing is the whole fix, and it is a better answer than unloading
    // carefully would be: the package's code is genuinely still executing, and
    // no amount of tidying up the protection registers makes it safe to free.
    if (in_use_locked(i)) return false;
    unload_locked(i);
    return true;
}

int apps_busy_pid(const char *name) {
    LoadedApp *a = find(name);
    return a ? task_app_mem_holder(a->image) : -1;
}

bool apps_self_is(const char *name) {
    const void *img = apps_owner_of(name);
    TaskAppMem m;
    return img && task_app_mem_get(&m) && m.text == img;
}

bool apps_in_use(const char *name) {
    TableGuard held;
    int i = index_of(name);
    return i >= 0 && in_use_locked(i);
}

const void *apps_owner_of(const char *name) {
    LoadedApp *a = find(name);
    return a ? a->image : nullptr;
}

// --- packages that load when used ----------------------------------------------
//
// A big package used now and then (browse is 78 KB loaded: its code in RAM when
// Phylax D1 has the flash slot, and a 48 KB page) would otherwise hold that memory
// from boot to power-off. Such a package is loaded once to learn what commands it
// registers, which are noted here with copies of their names and help lines (the
// originals point into the image being freed), and unloaded. Typing one of them
// loads it again, runs the command, and unloads it after (apps_demand_*, from
// shell.cpp's dispatch).
//
// EVERY package, since this pass, not only those that set RPC_APP_F_ON_DEMAND.
// A Pico 2 W an hour into use had greet, bench, probe, tuidemo, httpd and Phylax D1
// resident and idle, and could not find room for an HTTPS connection. One that
// must stay says RPC_APP_F_RESIDENT; one with neither flag (everything built
// before) stays for RES_IDLE_MS after a use and then goes; one with a task still
// running stays until the task ends. core/residency.h has the rules.

// Commands, not packages: websearch brings three, htop and browse two. At 16
// the seventeenth was dropped without a word and its package unloaded anyway,
// so `selftest` stopped existing on a board with a dozen packages installed.
// A package whose commands do not all fit stays resident instead, and says so.
//
// Each entry is one allocation sized to its three strings, made at boot while
// the heap is whole, so the table costs what the installed packages need rather
// than a fixed 2.8 KB, and the limit is the pointer array's.
#define DEMAND_MAX 96
struct DemandCmd { const char *cmd; const char *help; const char *pkg; };
static DemandCmd *g_demand[DEMAND_MAX];
static uint32_t   g_demand_n;
// Changes to the table. Lookups stay lock-free, as they were: an entry is never
// changed in place, and a package's entries are only rewritten when what it
// registers has changed (a reinstall), so the common load for a use touches
// nothing here.
static RpcLock    g_demand_lock;

// The load a command is waiting for, on this task (TaskShell::demand_load).
struct DemandLoad {
    const char *name;
    bool        took;       // launch_loaded stored it in use, for this command
    bool        refused;    // no sandbox for its app_main, and that was said
    bool        allocated;  // its app_main took memory from the system heap
};

// fw_malloc, from package code running without a sandbox (an RP2040), while a
// package is being loaded on this task: its app_main is keeping heap memory, and
// a pointer to it may be in its globals. Putting those globals back from a
// snapshot later would bring back a pointer the package may since have freed,
// so such a package is never kept in the cache.
void apps_note_package_alloc(void) {
    DemandLoad *dl = (DemandLoad *)task_shell()->demand_load;
    if (dl) dl->allocated = true;
}

bool pkg_load_one(const char *name);        // pkg.cpp: the slot, else the file

static bool demand_has(const char *pkg) {
    for (uint32_t i = 0; i < g_demand_n; i++)
        if (g_demand[i] && !strcmp(g_demand[i]->pkg, pkg)) return true;
    return false;
}

static void demand_drop_locked(const char *pkg) {
    uint32_t w = 0;
    for (uint32_t i = 0; i < g_demand_n; i++) {
        if (g_demand[i] && !strcmp(g_demand[i]->pkg, pkg)) { free(g_demand[i]); continue; }
        g_demand[w++] = g_demand[i];
    }
    for (uint32_t i = w; i < g_demand_n; i++) g_demand[i] = nullptr;
    g_demand_n = w;
}

static DemandCmd *demand_make(const char *cmd, const char *help, const char *pkg) {
    size_t lc = strlen(cmd) + 1, lh = strlen(help) + 1, lp = strlen(pkg) + 1;
    DemandCmd *d = (DemandCmd *)malloc(sizeof(DemandCmd) + lc + lh + lp);
    if (!d) return nullptr;
    char *p = (char *)(d + 1);
    memcpy(p, cmd, lc);  d->cmd  = p; p += lc;
    memcpy(p, help, lh); d->help = p; p += lh;
    memcpy(p, pkg, lp);  d->pkg  = p;
    return d;
}

// Remember the commands `app` registered. False when they do not all fit.
static bool demand_note(const LoadedApp &app) {
    LockGuard held(&g_demand_lock);
    const char *name = app.header.name;
    // Already noted exactly as registered: the usual case, every load for a use.
    uint32_t need = 0, same = 0;
    for (uint32_t i = 0; i < cmd_count(); i++) {
        const Command *c = cmd_at(i);
        if (!c || c->owner != app.image) continue;
        need++;
        for (uint32_t k = 0; k < g_demand_n; k++) {
            const DemandCmd *d = g_demand[k];
            if (d && !strcmp(d->pkg, name) && !strcmp(d->cmd, c->name) &&
                !strcmp(d->help, c->help ? c->help : "")) { same++; break; }
        }
    }
    uint32_t have = 0;
    for (uint32_t k = 0; k < g_demand_n; k++)
        if (g_demand[k] && !strcmp(g_demand[k]->pkg, name)) have++;
    if (need && same == need && have == need) return true;

    demand_drop_locked(name);
    if (g_demand_n + need > DEMAND_MAX) return false;
    for (uint32_t i = 0; i < cmd_count(); i++) {
        const Command *c = cmd_at(i);
        if (!c || c->owner != app.image) continue;
        DemandCmd *d = demand_make(c->name, c->help ? c->help : "", name);
        if (!d) { demand_drop_locked(name); return false; }
        g_demand[g_demand_n++] = d;
    }
    return true;
}

// For apps_test: what launch_loaded does for a load a command is waiting for
// (stored in use, with its fresh-start snapshot, its commands noted), without a
// file to load it from.
LoadedApp *apps_store_for_use_test(const LoadedApp *app) {
    LoadedApp *a = store_in_use(app, 1, true);
    if (a) demand_note(*a);
    return a;
}

// One command of an installed package that has not been loaded, noted from
// somewhere other than the package: the firmware's table of system packages
// (core/sysapps.h), at boot, instead of loading each to ask. Its first load notes
// what it really registers in place of this (demand_note). False when the table
// is full or the name is noted already.
bool apps_demand_add(const char *cmd, const char *help, const char *pkg) {
    if (!cmd || !pkg) return false;
    LockGuard held(&g_demand_lock);
    for (uint32_t i = 0; i < g_demand_n; i++)
        if (g_demand[i] && !strcmp(g_demand[i]->cmd, cmd)) return false;
    if (g_demand_n >= DEMAND_MAX) return false;
    DemandCmd *d = demand_make(cmd, help ? help : "", pkg);
    if (!d) return false;
    g_demand[g_demand_n++] = d;
    return true;
}

// The package is gone from the device (pkg remove): its commands are no longer
// something typing can bring back.
void apps_demand_forget(const char *pkg) {
    if (!pkg) return;
    LockGuard held(&g_demand_lock);
    demand_drop_locked(pkg);
}

static ResState state_of(int i) {
    ResState s;
    s.resident_flag  = (g_apps[i].header.flags & RPC_APP_F_RESIDENT) != 0;
    s.on_demand_flag = (g_apps[i].header.flags & RPC_APP_F_ON_DEMAND) != 0;
    s.can_reload     = demand_has(g_apps[i].header.name);
    s.has_commands   = s.can_reload;
    for (uint32_t k = 0; !s.has_commands && k < cmd_count(); k++) {
        const Command *c = cmd_at(k);
        if (c && c->owner == g_apps[i].image) s.has_commands = true;
    }
    s.in_use         = in_use_locked(i);
    s.last_used_ms   = g_use[i].last_ms;
    s.bytes          = g_apps[i].bytes_allocated + g_use[i].snap_len;
    s.cached         = g_use[i].cached;
    return s;
}

// A use of a package that was in the cache: its writable half goes back to how
// app_main left it, so the command sees what a fresh load would have given it.
// Under the table lock, and only while nobody uses it (a cached package is idle
// by definition, and the first use takes it out of the cache).
static void cache_restore(int i) {
    LoadedApp &a = g_apps[i];
    AppUse &u = g_use[i];
    if (a.data && a.data_size) {
        if (u.snap_len) memcpy(a.data, u.snap, u.snap_len);
        memset((uint8_t *)a.data + u.snap_len, 0, a.data_size - u.snap_len);
    }
    u.cached = false;
    g_cache_hits++;
    bb_note_phase("apps: taken from the cache");
}

static bool use_begin_index(int i) {
    if (i < 0) return false;
    if (g_use[i].cached && !g_use[i].uses) cache_restore(i);
    g_use[i].uses++;
    return true;
}

// A command of a resident package is about to run: count it in.
bool apps_use_begin(const void *owner, char *pkg, uint32_t cap) {
    if (!owner) return false;
    TableGuard held;
    for (int i = 0; i < APPS_MAX; i++) {
        if (!g_used[i] || g_apps[i].image != owner) continue;
        use_begin_index(i);
        snprintf(pkg, cap, "%s", g_apps[i].header.name);
        return true;
    }
    return false;
}

static bool use_begin_name(const char *name) {
    TableGuard held;
    return use_begin_index(index_of(name));
}

// --- the package cache (core/pkgcache.h) ----------------------------------------

static void cache_measure_locked(CacheMem *m, int except) {
    m->heap_total = heap_total();
    m->heap_free = heap_free();
    m->heap_largest = heap_largest();
    m->cached_bytes = 0;
    m->cached_count = 0;
    for (int k = 0; k < APPS_MAX; k++) {
        if (!g_used[k] || !g_use[k].cached || k == except) continue;
        m->cached_bytes += g_apps[k].bytes_allocated + g_use[k].snap_len;
        m->cached_count++;
    }
}

// Package i's use has ended and the rules say it goes. Keep it as a cache
// instead, if it can start again the way a fresh load would (a snapshot was
// taken), its commands can bring it back, and the budget allows. Under the
// table lock.
static bool cache_keep_locked(int i) {
    if (!g_use[i].snap_ok || g_use[i].uses) return false;
    if (!demand_has(g_apps[i].header.name)) return false;
    CacheMem m;
    cache_measure_locked(&m, i);
    if (!cache_may_keep(&m, g_apps[i].bytes_allocated + g_use[i].snap_len)) return false;
    g_use[i].cached = true;
    g_cache_kept++;
    return true;
}

// Unload cached packages, least recently used first, while the cache holds
// memory that is now short. From the quiet-time sweep. The bytes given back.
static uint32_t cache_trim(void) {
    uint32_t freed = 0;
    for (int guard = 0; guard < APPS_MAX; guard++) {
        TableGuard held;
        CacheMem m;
        cache_measure_locked(&m, -1);
        if (!cache_must_trim(&m)) break;
        int v = -1;
        uint32_t now = task_now_ms(), best = 0;
        for (int k = 0; k < APPS_MAX; k++) {
            if (!g_used[k] || !g_use[k].cached || in_use_locked(k)) continue;
            uint32_t age = now - g_use[k].last_ms;
            if (v < 0 || age > best) { v = k; best = age; }
        }
        if (v < 0) break;
        freed += g_apps[v].bytes_allocated + g_use[v].snap_len;
        unload_locked(v);
    }
    return freed;
}

// What the cache holds, for meminfo and free: bytes, and how many packages.
uint32_t apps_cache_bytes(uint32_t *count) {
    TableGuard held;
    CacheMem m;
    cache_measure_locked(&m, -1);
    if (count) *count = m.cached_count;
    return m.cached_bytes;
}

// The command has returned. An RPC_APP_F_ON_DEMAND package goes now; one with no
// flag waits for the quiet-time sweep.
void apps_use_end(const char *pkg) {
    if (!pkg || !pkg[0]) return;
    task_shell()->unboxed_ok = nullptr;
    bool released = false;
    {
        TableGuard held;
        int i = index_of(pkg);
        if (i < 0) return;
        if (g_use[i].uses) g_use[i].uses--;
        g_use[i].last_ms = task_now_ms();
        ResState st = state_of(i);
        if (res_after_use(&st)) {
            if (cache_keep_locked(i)) {
                bb_note_phase("apps: kept in the cache");
            } else {
                bb_note_phase("apps: unloading after use");
                unload_locked(i);
                released = true;
            }
        }
    }
    // And the sandbox stacks its run left pooled: they would otherwise sit
    // inside the hole the package leaves, which is exactly where its next load
    // wants to go.
    if (released) apps_pool_reclaim();
    bb_note_phase("apps: use ended");
}

// Unload the idle package that matters least. The bytes it held, or 0 when no
// package may go.
uint32_t apps_evict_one(void) {
    char name[24] = "";
    uint32_t bytes = 0;
    {
        TableGuard held;
        ResState st[APPS_MAX];
        int idx[APPS_MAX], n = 0;
        for (int i = 0; i < APPS_MAX; i++)
            if (g_used[i]) { st[n] = state_of(i); idx[n++] = i; }
        int v = res_pick_victim(st, n, task_now_ms());
        if (v < 0) return 0;
        snprintf(name, sizeof(name), "%s", g_apps[idx[v]].header.name);
        bytes = g_apps[idx[v]].bytes_allocated;
        unload_locked(idx[v]);
    }
    log_addf(LOG_K_INFO, "apps: unloaded idle '%s' (%u KB) to make room",
             name, (unsigned)((bytes + 1023) / 1024));
    return bytes ? bytes : 1;
}

static bool (*volatile g_room_hook)(void);

void apps_set_room_hook(bool (*fn)(void)) { g_room_hook = fn; }

// Swap.Auto's rung (shell/swap.cpp). Weak so the host suites, which link this
// file without the pager, have one that never pages.
__attribute__((weak)) bool swap_make_room_step(void) { return false; }
__attribute__((weak)) void swap_housekeep(void) {}

// One step of making room for an allocation that failed: the stacks and heaps
// kept for packages first, then one idle package. False when there was nothing
// left to give back. Callers retry their allocation after each step.
bool apps_make_room_step(void) {
    // Cheapest of all: the stacks of tasks that have finished. They are given
    // back from the prompts' idle wait (task_release_finished), and a command
    // that runs for a while never reaches one: on a Pico W, `selftest`'s two
    // finished helper tasks held 20 KB (10 KB each, unboxed: the package's 2 KB
    // and the firmware's reserve) through its HTTPS check, and the largest free
    // block was 4.7 KB. Nothing is lost by it; the slots stay for their status.
    if (task_release_finished() > 0) return true;
    // Then move a movable block so free space joins up (kernel.h).
    // Nothing is given up by it, so it comes before the pool and the packages.
    if (heap_compact_step()) return true;
    if (apps_pool_reclaim()) return true;
    if (apps_evict_one() != 0) return true;
    // Then idle memory to the page files (Swap.Auto, core/autoswap.h): it costs
    // flash wear and comes back when used, so it goes after what costs nothing
    // to bring back and before what is lost.
    if (swap_make_room_step()) return true;
    // Last, what a person would miss: a package comes back from flash unseen,
    // a tab's history does not.
    bool (*fn)(void) = g_room_hook;
    return fn && fn();
}

void apps_pool_release_idle(uint32_t now_ms);

// From the console's prompt while nobody is typing (shell.cpp), at most once a
// second: packages unused for long enough go back to being files, and the
// stacks and heaps kept for a task that has stopped running packages go back to
// the heap.
void apps_housekeep(void) {
    static uint32_t s_last;        // a rate limit only; a lost update costs a second
    uint32_t now = task_now_ms();
    if ((uint32_t)(now - s_last) < 1000u) return;
    s_last = now;
    apps_pool_release_idle(now);
    for (int guard = 0; guard < APPS_MAX; guard++) {
        char name[24] = "";
        {
            TableGuard held;
            for (int i = 0; i < APPS_MAX; i++) {
                if (!g_used[i]) continue;
                ResState st = state_of(i);
                if (!res_idle_due(&st, now)) continue;
                if (st.has_commands && cache_keep_locked(i)) continue;   // kept as a cache
                snprintf(name, sizeof(name), "%s", g_apps[i].header.name);
                unload_locked(i);
                break;
            }
        }
        if (!name[0]) break;     // not logged: it happens after every use
    }
    // And the cache gives its memory back once free memory runs low, so an
    // allocation that never asks for room (a new session's stack) finds it.
    cache_trim();
    // Page files nobody wants any more (a tab closed while its screen was out).
    swap_housekeep();
}

uint32_t apps_memory_report(void);                  // below; `freeup` prints it too

bool apps_demand_has(const char *cmd) {
    for (uint32_t i = 0; cmd && i < g_demand_n; i++) {
        const DemandCmd *d = g_demand[i];
        if (d && !strcmp(d->cmd, cmd)) return true;
    }
    return false;
}

int apps_demand_load(const char *cmd, char *pkg, uint32_t cap) {
    if (!cmd) return 0;
    char name[24] = "";
    for (uint32_t i = 0; i < g_demand_n; i++) {
        const DemandCmd *d = g_demand[i];
        if (d && !strcmp(d->cmd, cmd)) { snprintf(name, sizeof(name), "%s", d->pkg); break; }
    }
    if (!name[0]) return 0;
    snprintf(pkg, cap, "%s", name);
    if (use_begin_name(name)) {                      // loaded already: one more use
        bb_note_phase("demand: already loaded");
        return 1;
    }
    bb_note_phase("demand: loading");

    DemandLoad dl{name, false, false, false};
    void *prev = task_shell()->demand_load;
    task_shell()->demand_load = &dl;
    bool ok = pkg_load_one(name);
    // The load needs its halves (and, for the parse, the loader's 21 KB of
    // working buffers) at once. Pooled sandbox stacks left by the last run sit in
    // the middle of the hole the package itself left, so the second run of a
    // 56 KB-data package failed with 159 KB free. Give them back, then idle
    // packages one at a time, trying again after each. Not after a refusal for
    // the sandbox: making room was already part of that.
    for (int k = 0; !ok && !dl.refused && k < APPS_MAX && apps_make_room_step(); k++) {
        bb_note_phase("demand: made room, loading again");
        ok = pkg_load_one(name);
    }
    bb_note_phase("demand: loaded");
    task_shell()->demand_load = prev;
    // Another task loaded it in the same moment and stored its copy first.
    if (ok && !dl.took) ok = use_begin_name(name);
    if (!ok) {
        pkg[0] = 0;                                  // no use held: nothing to end
        if (!dl.refused) {
            // Say what is in the way. A package's data loads as one piece, so this
            // is a layout problem as often as a shortage: Phylax D1 (68 KB of data)
            // failed with 146 KB free when tailnet came up before it, in pieces of
            // 58 and 49 KB. The order a restart starts them in leaves the room.
            // Two lines: one out_err line is cut at its buffer's width.
            out_err("'%s' could not be loaded for '%s': no free piece is big enough.", name, cmd);
            out_multi("  %u KB free, the largest piece %u KB.",
                      (unsigned)(heap_free() / 1024), (unsigned)(heap_largest() / 1024));
            out_multi("  Packages in memory:");
            if (!apps_memory_report()) out_multi("  (none)");
            // tailnet is the one with a command of its own to stop it; the others
            // stop the way they were started. Named only when it is there: on a
            // breadboard Pico W with no tailnet this sent people looking for it.
            if (apps_resident("tailnet"))
                out_multi("  Stopping one that is running (tailnet: 'sudo tailnet down') and trying again "
                          "makes room; so does a restart, which starts the services first.");
            else
                out_multi("  Stopping one that is running and trying again makes room; so does a "
                          "restart, which starts the services first.");
        }
        return -1;
    }
    return 1;
}

void apps_demand_release(const char *pkg) { apps_use_end(pkg); }

bool apps_load_refused(void) {
    DemandLoad *dl = (DemandLoad *)task_shell()->demand_load;
    return dl && dl->refused;
}

bool apps_demand_at(uint32_t i, const char **cmd, const char **help, const char **pkg) {
    if (i >= g_demand_n || !g_demand[i]) return false;
    if (cmd)  *cmd  = g_demand[i]->cmd;
    if (help) *help = g_demand[i]->help;
    if (pkg)  *pkg  = g_demand[i]->pkg;
    return true;
}

// Everything after the load, which is the same whichever way the package got
// here: run app_main, keep it resident if it registered a command, and say
// something useful if it did not.
//
// SPLIT OUT because there are now two ways in. app_load copies the whole image
// into RAM; app_pic_load leaves the read-only half in a flash slot and allocates
// only what the package writes to. Past this point nothing can tell the
// difference — a LoadedApp is a LoadedApp, and `image` being flash rather than
// heap is already app_unload's business (it frees the RAW pointers, and a
// slot-loaded app has none for its image).
static int launch_loaded(LoadedApp *appp, int arg, bool quiet, uint32_t before) {
    LoadedApp &app = *appp;
#if defined(RPC_PORT_PENDING)
    // A package is ARM code. On a port that cannot run it yet (the ESP32-S3,
    // ESP32.md) it is refused here, after the loader has read it and before
    // anything jumps into it; the loader alone would only refuse one that
    // imports something.
    if (!quiet) out_errp("apps", "'%s' is an ARM package. %s", app.header.name, RPC_PORT_PENDING);
    unload_image(appp);
    (void)arg; (void)before;
    return -1;
#endif

    // A package that registers nothing usually just finished its work. One that
    // TRIED and was refused is a different thing entirely, and used to be
    // invisible: pkg reported it installed, the command did not exist, and
    // nothing anywhere connected the two. The refusal counter is what tells
    // them apart.
    uint32_t refused_before = cmd_refused();

    api_set_current_app(app.image);
    char prev_app[sizeof(task_shell()->app)];
    memcpy(prev_app, task_shell()->app, sizeof(prev_app));
    task_set_app(app.header.name);
    // The first jump into loaded code. If a crash report stops here the loader
    // produced something that does not execute, which is a very different
    // problem from a package with a bug in it.
    //
    // The protection goes on immediately before that jump and comes off
    // immediately after, and not one line wider. Outside this window the image
    // is ordinary heap that the loader wrote and app_unload is about to hand
    // back — and free() writes its own bookkeeping into a block it is
    // reclaiming, which a read-only region would fault on.
    bb_note_phase("entering app_main");
    bool refused = false;
    int ret = app_run_checked(&app, app.entry, arg, &refused);
    bb_note_phase("app_main returned");
    task_set_app(prev_app);
    api_set_current_app(nullptr);
    if (refused) {
        // No sandbox could be had and none was agreed to go without: app_main
        // never ran, so there is nothing of it to keep. The reason is on screen.
        DemandLoad *rdl = (DemandLoad *)task_shell()->demand_load;
        if (rdl && !strcmp(rdl->name, app.header.name)) rdl->refused = true;
        unload_image(appp);
        return -1;
    }

    // Resident iff it registered a command owned by its image.
    bool resident = false;
    for (uint32_t i = 0; i < cmd_count(); i++) {
        // Null when the table shrank under the loop (a package unloading on
        // another task); cmd_at checks the bound, the caller checks the answer.
        const Command *ci = cmd_at(i);
        if (ci && ci->owner == app.image) { resident = true; break; }
    }

    // Is this the load a command is waiting for (apps_demand_load, this task)?
    DemandLoad *dl = (DemandLoad *)task_shell()->demand_load;
    bool for_use = dl && !strcmp(dl->name, app.header.name);
    // A task it started in app_main is still to run, or running: its code must
    // stay, whatever else is decided here. (DEVICE-UNCONFIRMED for Phylax D1's
    // screen started by a service under this rule; `httpd bg` was seen staying
    // loaded while it served and unloading after `httpd stop`.)
    bool busy = pkg_tasks_pending(app.image) || task_app_mem_holder(app.image) >= 0;

    // Loaded only while used: note its commands and give the memory back, unless
    // this IS the load for a use, it asked to stay, or a task of its is running.
    bool noted = resident && demand_note(app);
    if (resident && !noted)
        // No room to remember its commands: keep it loaded rather than lose them.
        log_addf(LOG_K_WARN, "pkg: %s stays loaded: the table of commands that load when used is full",
                 app.header.name);
    bool demand = noted && !for_use && !busy && !(app.header.flags & RPC_APP_F_RESIDENT);
    if (demand) {
        cmd_remove_owner(app.image);
        unload_image(&app);
        if (!quiet) out_ok("Package '%s' ready; it loads while its command runs.", app.header.name);
        return ret;
    }
    if (!resident && busy) {
        // Registered nothing but left a task running in its code (a package
        // that only starts a worker). Freeing it here pulled the code out from
        // under that task. Kept until the task ends; apps_housekeep then
        // unloads it, since it has no command to bring it back by.
        if (!store_in_use(&app, 0)) {
            log_addf(LOG_K_WARN, "pkg: %s left a task running and the package table is full", app.header.name);
        }
        return ret;
    }
    if (resident) {
        // May it be kept as a cache after this use (core/pkgcache.h)? Only if a
        // snapshot can make every later use start fresh: a sandboxed app_main
        // cannot have kept anything outside its writable half (its heap was
        // the call's, and is gone), and an unsandboxed one must not have
        // allocated.
        bool boxed = sandbox_supported() && app.veneer_gates &&
                     task_shell()->unboxed_ok != app.image;
        bool snap = for_use && (boxed || !dl->allocated);
        if (store_in_use(&app, for_use ? 1 : 0, snap)) {
            if (for_use) dl->took = true;
            if (!quiet) out_ok("Package '%s' loaded.", app.header.name);
        } else {
            // Table full or already loaded: pull the commands back rather than
            // orphan them, and unload.
            cmd_remove_owner(app.image);
            unload_image(&app);
            if (!quiet) out_err("'%s' could not stay resident.", app.header.name);
        }
    } else if (cmd_refused() != refused_before) {
        // It asked for a command and did not get one. TWO different reasons,
        // and they used to share one message that guessed at the table being
        // full — which sent people looking for a limit they were nowhere near
        // when a name was simply already registered.
        bool full = cmd_full();
        unload_image(&app);
        out_errp("apps", "'%s' could not register its command%s.",
                 app.header.name,
                 cmd_refused() - refused_before > 1 ? "s" : "");
        if (full)
            out_multi("  The command table is full (%d).", CMD_MAX);
        else
            out_multi("  A name it wanted is already taken — most likely by a "
                      "copy of itself that is still loaded.");
        return -1;
    } else {
        unload_image(&app);
        if (!quiet) {
            uint32_t after = heap_free();
            if (after == before) out_ok("'%s' finished  (exit %d).", app.header.name, ret);
            else out_warn("'%s' finished (exit %d) but did not release %u bytes.",
                          app.header.name, ret, (unsigned)(before - after));
        }
    }
    return ret;
}

static int fat_slice_read(void *ctx, uint32_t off, void *dst, uint32_t len) {
    FatSliceSrc *f = (FatSliceSrc *)ctx;
    return f->whole.read(f->whole.ctx, f->base + off, dst, len);
}

__attribute__((noinline)) int apps_fat_slice(const AppSource *whole, const char *arch, FatSliceSrc *ctx, AppSource *out,
                   char *why, size_t cap) {
    if (why && cap) why[0] = 0;
    uint8_t head[FATAPP_HEAD_MAX];
    uint32_t n = whole->size < sizeof(head) ? whole->size : (uint32_t)sizeof(head);
    int got = whole->read(whole->ctx, 0, head, n);
    if (got < 4 || !fatapp_is(head, (uint32_t)got)) return 0;
    FatSlice s[FATAPP_MAX];
    int count = fatapp_parse(head, (uint32_t)got, whole->size, s, FATAPP_MAX);
    if (count <= 0) { snprintf(why, cap, "a damaged fat package"); return -1; }
    int pick = fatapp_pick(s, count, arch);
    if (pick < 0) {
        int w = snprintf(why, cap, "it has no build for this board (%s): it has", arch);
        for (int i = 0; i < count && w > 0 && (size_t)w < cap; i++)
            w += snprintf(why + w, cap - w, "%s %s", i ? "," : "", s[i].target);
        return -1;
    }
    const FatSlice &f = s[pick];
    if (!strcmp(f.target, "wasm")) {
        snprintf(why, cap, "its build for this board is WebAssembly: install it with pkg install");
        return -1;
    }
    // The slice's hash before a byte of it is loaded: the loader trusts what
    // it reads, and a fat file is checked slice by slice, not as a whole.
    uint8_t buf[256];
    Sha256Ctx c; sha256_init(&c);
    for (uint32_t at = 0; at < f.size; ) {
        uint32_t want = f.size - at < sizeof(buf) ? f.size - at : (uint32_t)sizeof(buf);
        if (whole->read(whole->ctx, f.offset + at, buf, want) != (int)want) {
            snprintf(why, cap, "could not read its %s build", f.target);
            return -1;
        }
        sha256_update(&c, buf, want);
        at += want;
    }
    uint8_t dg[SHA256_DIGEST_LEN];
    sha256_final(&c, dg);
    if (memcmp(dg, f.sha256, sizeof(dg)) != 0) {
        snprintf(why, cap, "its %s build does not match its checksum", f.target);
        return -1;
    }
    ctx->whole = *whole;
    ctx->base  = f.offset;
    out->ctx   = ctx;
    out->read  = fat_slice_read;
    out->size  = f.size;
    return 1;
}

// A package for a newer package API than this firmware's, met where nothing is
// printed (a start at boot, a command's package loaded on demand): after
// 'update rollback', for instance, or a package copied from a newer board. One
// line in the log, so 'log' explains why the command is not there.
static void note_api_mismatch(const RpcAppHeader *h) {
    log_addf(LOG_K_WARN, "package '%.*s' is for package API %u.%u; this firmware has %d.%d, so it was not loaded",
             (int)sizeof(h->name), h->name[0] ? h->name : "?", h->api_major, h->api_minor,
             RPC_API_MAJOR, RPC_API_MINOR);
}

int apps_launch(const char *file, int arg, bool quiet) {
    AppSource src;
    void *handle = nullptr;
    bb_note_phase("load: opening the file");
    if (!storage_open_source(file, &src, &handle)) {
        if (!quiet) out_err("No such app: %s", file);
        return -1;
    }
    // A fat package runs the slice for this board, read where it is.
    FatSliceSrc fat;
    AppSource slice;
    char why[96];
    int f = apps_fat_slice(&src, MY_ARCH, &fat, &slice, why, sizeof(why));
    if (f < 0) {
        storage_close_source(handle);
        if (!quiet) out_err("Cannot run %s: %s.", file, why);
        return -1;
    }
    if (f > 0) src = slice;
    uint32_t before = heap_free();
    LoadedApp app;
    LoadResult rc;
    {
        LoaderGuard parse;             // the parse only; the app runs without it
        rc = app_load(src, &app);
    }
    storage_close_source(handle);
    if (rc != LOAD_OK) {
        if (!quiet) out_err("Load failed: %s%s%s", load_result_str(rc),
                            app.detail[0] ? " - " : "", app.detail);
        else if (rc == LOAD_ERR_API_MISMATCH) note_api_mismatch(&app.header);
        return -1;
    }
    return launch_loaded(&app, arg, quiet, before);
}

int apps_launch_pic(const void *blob, const PicManifest *m, int arg, bool quiet) {
    uint32_t before = heap_free();
    LoadedApp app;
    LoadResult rc = app_pic_load(blob, m, &app);
    if (rc != LOAD_OK) {
        // Named separately from the copy path's message on purpose. The two fail
        // for different reasons and at wildly different sizes — this one asks for
        // the writable half only, so an out-of-memory HERE is a device with
        // almost nothing left rather than a package that is merely large.
        if (!quiet) out_err("Load from the flash slot failed: %s", load_result_str(rc));
        else if (rc == LOAD_ERR_API_MISMATCH && m) {
            RpcAppHeader h = m->header;
            h.api_major = m->api_major; h.api_minor = m->api_minor;
            note_api_mismatch(&h);
        }
        return -1;
    }
    return launch_loaded(&app, arg, quiet, before);
}

// Find the package a raw address belongs to. A fault report giving only an
// absolute SRAM address is nearly useless — the image lands wherever malloc put
// it, so the number differs every boot. An offset into a named package can be
// looked up directly in the .app.
extern "C" const char *apps_locate(uint32_t addr, uint32_t *offset, bool *in_veneer) {
    for (int i = 0; i < APPS_MAX; i++) {
        if (!g_used[i]) continue;
        // THE TWO HALVES ARE SEPARATE ALLOCATIONS. This tested `image` against
        // image_size, which was the whole image while it was one block and is
        // now the read-only half plus however much unrelated heap follows it —
        // so a fault in another package, or in the firmware's own heap, could
        // be reported as an offset into this one. A report that names the wrong
        // package is worse than one that names none.
        //
        // The offset reported is the ELF-layout one, where the writable half
        // continues where the read-only half stopped, because that is what
        // matches a disassembly of the .app.
        uint32_t base = (uint32_t)(uintptr_t)g_apps[i].image;
        if (addr >= base && addr < base + g_apps[i].text_size) {
            if (offset)    *offset = addr - base;
            if (in_veneer) *in_veneer = false;
            return g_apps[i].header.name;
        }
        uint32_t dbase = (uint32_t)(uintptr_t)g_apps[i].data;
        if (dbase && addr >= dbase && addr < dbase + g_apps[i].data_size) {
            if (offset)    *offset = (addr - dbase) + g_apps[i].text_size;
            if (in_veneer) *in_veneer = false;
            return g_apps[i].header.name;
        }
        uint32_t vbase = (uint32_t)(uintptr_t)g_apps[i].veneers;
        if (addr >= vbase && addr < vbase + g_apps[i].veneer_size) {
            if (offset)    *offset = addr - vbase;
            if (in_veneer) *in_veneer = true;
            return g_apps[i].header.name;
        }
    }
    return nullptr;
}

// The packages holding memory now, largest first, for `freeup` and for anything
// that could not get the memory it needed. Returns their total.
uint32_t apps_memory_report(void) {
    int order[APPS_MAX];
    int n = 0;
    for (int i = 0; i < APPS_MAX; i++) if (g_used[i]) order[n++] = i;
    for (int a = 0; a < n; a++)                       // a handful: insertion sort
        for (int b = a; b > 0 && g_apps[order[b]].bytes_allocated > g_apps[order[b - 1]].bytes_allocated; b--) {
            int t = order[b]; order[b] = order[b - 1]; order[b - 1] = t;
        }
    uint32_t total = 0;
    for (int k = 0; k < n; k++) {
        const LoadedApp &a = g_apps[order[k]];
        total += a.bytes_allocated;
        int busy = apps_busy_pid(a.header.name);
        out_multi("  %-16s %4u KB%s", a.header.name, (unsigned)((a.bytes_allocated + 1023) / 1024),
                  busy >= 0 ? "  (running now)"
                  : g_use[order[k]].cached ? "  (cached: given back when needed)" : "");
    }
    return total;
}

// The i-th loaded package, for `top`: its name, the RAM it holds, and whether a
// task is inside it now. False past the end.
bool apps_loaded_at(uint32_t i, const char **name, uint32_t *bytes, bool *in_use) {
    uint32_t seen = 0;
    for (int k = 0; k < APPS_MAX; k++) {
        if (!g_used[k]) continue;
        if (seen++ != i) continue;
        ResState st;
        {
            TableGuard held;
            st = state_of(k);
        }
        if (name) *name = g_apps[k].header.name;
        if (bytes) *bytes = (uint32_t)g_apps[k].bytes_allocated;
        if (in_use) *in_use = st.in_use;
        return true;
    }
    return false;
}

static int cmd_apps(int argc, char **argv) {
    bool verbose = argc > 1 && !strcmp(argv[1], "-v");
    int n = 0;
    uint32_t now = task_now_ms();
    for (int i = 0; i < APPS_MAX; i++) {
        if (!g_used[i]) continue;
        const LoadedApp &a = g_apps[i];
        ResState st;
        {
            TableGuard held;
            st = state_of(i);
        }
        // Why it is still here, which is the first question about a loaded package.
        char why[48];
        if (st.resident_flag)                snprintf(why, sizeof(why), "stays loaded (its choice)");
        else if (st.in_use)                  snprintf(why, sizeof(why), "in use");
        else if (st.cached)                  snprintf(why, sizeof(why), "cached: given back when needed");
        else if (!res_evictable(&st))        snprintf(why, sizeof(why), "stays loaded");
        else if (res_idle_due(&st, now))     snprintf(why, sizeof(why), "unloads now");
        else snprintf(why, sizeof(why), "unloads in %us",
                      (unsigned)((RES_IDLE_MS - (now - st.last_used_ms) + 999u) / 1000u));
        out_multi("  %s%-16s%s %6u B  %s%s%s", C_CYAN, a.header.name, C_RESET,
                  (unsigned)a.bytes_allocated, C_GRAY, why, C_RESET);
        if (verbose) {
            // The code is in RAM only when it was copied there; a package running
            // from the flash slot has no image allocation (image_raw is null).
            bool in_flash = a.image && !a.image_raw;
            out_multi("      code+rodata %6u B %s   data+bss+GOT %6u B   veneers in RAM %u of %u B",
                      (unsigned)a.text_size, in_flash ? "in flash" : "in RAM  ",
                      (unsigned)a.data_size, (unsigned)a.veneers_used, (unsigned)a.veneer_size);
            if (g_use[i].snap_ok)
                out_multi("      fresh-start copy of its data %u B (lets it be cached)",
                          (unsigned)g_use[i].snap_len);
        }
        n++;
    }
    if (!n) out_multi("  (no packages loaded)");
    if (verbose) {
        uint32_t cn = 0, cb = apps_cache_bytes(&cn);
        out_multi("  %sCache: %u package%s, %u B; kept %u times, started from it %u times%s",
                  C_GRAY, (unsigned)cn, cn == 1 ? "" : "s", (unsigned)cb,
                  (unsigned)g_cache_kept, (unsigned)g_cache_hits, C_RESET);
    }
    // Installed, and loaded only while one of their commands runs.
    for (uint32_t i = 0; i < g_demand_n; i++) {
        const DemandCmd *di = g_demand[i];
        if (!di) continue;
        bool first = true;
        for (uint32_t j = 0; j < i; j++) if (g_demand[j] && !strcmp(g_demand[j]->pkg, di->pkg)) first = false;
        if (!first || apps_resident(di->pkg)) continue;
        char cmds[80] = "";
        for (uint32_t j = i; j < g_demand_n; j++) {
            if (!g_demand[j] || strcmp(g_demand[j]->pkg, di->pkg)) continue;
            size_t l = strlen(cmds);
            snprintf(cmds + l, sizeof(cmds) - l, "%s%s", l ? ", " : "", g_demand[j]->cmd);
        }
        out_multi("  %s%-16s%s %sloads when used: %s%s", C_CYAN, di->pkg, C_RESET, C_GRAY, cmds, C_RESET);
    }
    return 0;
}

static int cmd_unload(int argc, char **argv) {
    if (argc < 2) { out_multi("Usage: unload <package>"); return 1; }
    // Two ways to fail, and they need different answers. "Not loaded" is a typo;
    // "in use" is a package another task is executing right now, and saying it
    // was not loaded would send someone looking for a name that is right there
    // in `apps`.
    int busy = apps_busy_pid(argv[1]);
    if (busy >= 0) {
        out_err("'%s' is running right now (task %d).", argv[1], busy);
        out_multi("  Let it finish, or stop it with 'kill %d'.", busy);
        return 1;
    }
    if (!apps_unload(argv[1])) {
        if (!apps_resident(argv[1])) { out_err("Not loaded: %s", argv[1]); return 1; }
        // Loaded, nobody inside it, and still refused: a task it started has not
        // ended, or a command of its is on its way in.
        out_err("'%s' is in use (a task it started is still running).", argv[1]);
        out_multi("  It unloads by itself once that ends; 'ps' shows the task.");
        return 1;
    }
    out_ok("Unloaded %s.", argv[1]);
    return 0;
}

// detach.cpp's table, changed from a package's task and from the task its line
// runs on (either core): its weak no-op lock is replaced by this one.
static RpcLock g_detach_lock;
void detach_lock(void)   { lock_acquire(&g_detach_lock); }
void detach_unlock(void) { lock_release(&g_detach_lock); }

// One package load at a time, across tasks and cores (loader.h). Recursive, so
// a load that peeks first, or an install that measures then writes, nests.
static RpcLock g_load_lock;
static void load_take(void) { lock_acquire(&g_load_lock); }
static void load_give(void) { lock_release(&g_load_lock); }

void apps_register(void) {
    loader_set_lock(load_take, load_give);
    loader_set_phase(bb_note_phase);
    // What a load keeps from the top, what it gives back from the bottom
    // (loader.h, loader_set_work_allocator): the free middle stays one block.
    loader_set_allocator(heap_alloc_high, free);
    loader_set_work_allocator(heap_alloc_low, free);
    static const Command cmds[] = {
        {"apps",   "list loaded packages (-v: what each holds)", cmd_apps, nullptr},
        {"unload", "unload a package",        cmd_unload, nullptr, LEVEL_ADMIN},
    };
    for (const auto &c : cmds) cmd_register(&c);
}

// --- what the fault handler asks --------------------------------------------
//
// A stacking fault says the exception frame would not fit and nothing else.
// WHICH stack it would not fit in is the whole question, and reasoning it out
// from an address and a fault code got it wrong twice — so this answers it from
// the same table the protection unit is programmed from.
//
// Printed at the point of the crash rather than logged, because the device
// reboots two seconds later and a log line about a stack that no longer exists
// is worth less than one naming it while it does.
extern "C" void mpu_dump_live(unsigned sp);

// Was this fault the PACKAGE's, and can it be unwound?
//
// Called from the fault handler once it has printed its report. Returning
// non-zero means the frame has been rewritten so the exception return lands in
// the shim's tail — the same unwind `svc #1` performs when a package returns
// normally — and the device carries on instead of resetting.
//
// The test is: a package is running, and the faulting stack pointer is inside
// the sandbox stack that package was given. That is precise for the case this
// is for, a package running off the end of its own stack, and it is the only
// thing available for a STACKING fault — when the frame could not be pushed
// there is no stacked PC to look at, so the usual "was the program counter in
// package code" question cannot be asked.
//
// WHAT IT DOES NOT KNOW: firmware called through the ABI also runs on that
// stack, so a fault inside an ABI call is contained as though it were the
// package's. The package asked for the call, the report names it either way,
// and a lock the firmware held at that moment is not released — so a contained
// fault can in principle leave something stuck. That is still a better outcome
// than resetting a device with a working shell on it, and the watchdog remains
// underneath for the case where it is not.
extern "C" bool sandbox_abandon_call(uint32_t *frame);

extern "C" int fault_try_contain(uint32_t *frame) {
    // DECLINING IS SAID OUT LOUD. A reset that could have been contained and
    // was not is the interesting case, and it used to be indistinguishable
    // from one that was never containable. The report is already on screen by
    // the time this runs, so one more line costs nothing.
    if (!frame) return 0;
    if (!sandbox_in_package()) {
        log_addf(LOG_K_ERR, "not contained: no package was running");
        printf("    not contained: no package was running\n");
        return 0;
    }

    TaskAppMem m;
    if (!task_app_mem_get(&m) || !m.stack || !m.stack_size) {
        log_addf(LOG_K_ERR, "not contained: the package has no sandbox stack");
        printf("    not contained: the package has no sandbox stack\n");
        return 0;
    }

    uint32_t sp   = (uint32_t)(uintptr_t)frame;
    uint32_t base = (uint32_t)(uintptr_t)m.stack;
    if (sp < base || sp >= base + m.stack_size) {
        log_addf(LOG_K_ERR, "not contained: sp %08lx outside package stack "
                            "%08lx..%08lx", (unsigned long)sp,
                 (unsigned long)base, (unsigned long)(base + m.stack_size));
        printf("    not contained: sp 0x%08lx is outside the package stack "
               "0x%08lx..0x%08lx\n", (unsigned long)sp, (unsigned long)base,
               (unsigned long)(base + m.stack_size));
        return 0;
    }

    if (!sandbox_abandon_call(frame)) {
        log_addf(LOG_K_ERR, "not contained: the package was not inside a call");
        printf("    not contained: the package was not inside a call\n");
        return 0;
    }
    // WHY THE LOG RING AND NOT JUST printf: the console is the first thing lost
    // when a fault takes the device down, and the reason a fault could not be
    // contained is precisely what is wanted afterwards. logdump survives the
    // reset; the terminal does not.
    log_addf(LOG_K_WARN, "contained a fault in a package; the shell survived");
    // apps.cpp says which package once it is back in task context; see
    // sandbox_took_call_back below.
    return 1;
}

// `quiet` is a fault that is about to be CONTAINED: the device carries on, so
// everything here runs on a stack that is still in use and printing is exactly
// what must not happen. The two numbers go to the log ring and nothing else.
extern "C" void fault_report_stacks(uint32_t sp, int quiet) {
    TaskAppMem m;

    if (quiet) {
        if (!task_app_mem_get(&m) || !m.stack || !m.stack_size) return;
        uint32_t base = (uint32_t)(uintptr_t)m.stack;
        uint32_t top  = base + m.stack_size;
        const uint8_t *p = (const uint8_t *)(uintptr_t)base;
        uint32_t untouched = 0;
        while (untouched < m.stack_size && p[untouched] == STACK_PAINT) untouched++;
        log_addf(LOG_K_ERR,
                 "stack %08lx..%08lx sp %s, %lu below, deepest %lu of %lu",
                 (unsigned long)base, (unsigned long)top,
                 (sp >= base && sp < top) ? "inside" : "OUTSIDE",
                 (unsigned long)(sp >= base && sp < top ? sp - base : 0),
                 (unsigned long)(m.stack_size - untouched),
                 (unsigned long)m.stack_size);
        return;
    }

    // The hardware first, because what the MPU HELD is the question and
    // everything below is what it was supposed to hold.
    mpu_dump_live(sp);

    if (!task_app_mem_get(&m) || !m.stack || !m.stack_size) {
        printf("    stack: not inside a package (sp=0x%08lx)\n", (unsigned long)sp);
        return;
    }

    uint32_t base = (uint32_t)(uintptr_t)m.stack;
    uint32_t top  = base + m.stack_size;
    printf("    package stack : 0x%08lx .. 0x%08lx  (%lu bytes)\n",
           (unsigned long)base, (unsigned long)top, (unsigned long)m.stack_size);

    if (sp >= base && sp < top) {
        printf("    sp is INSIDE it, %lu bytes from the bottom\n",
               (unsigned long)(sp - base));
    } else {
        // The interesting answer. If the stack pointer was not in the region
        // the protection unit was told about, the fault is a mismatch between
        // the two rather than a package using too much.
        printf("    sp is OUTSIDE it — %s by %lu bytes\n",
               sp < base ? "below" : "above",
               (unsigned long)(sp < base ? base - sp : sp - top));
    }

    // How deep it ever got, from the paint. A figure close to the size means a
    // genuine overflow; one nowhere near it means the fault was something else
    // wearing an overflow's clothes.
    const uint8_t *p = (const uint8_t *)(uintptr_t)base;
    uint32_t untouched = 0;
    while (untouched < m.stack_size && p[untouched] == STACK_PAINT) untouched++;
    printf("    deepest used  : %lu of %lu bytes\n",
           (unsigned long)(m.stack_size - untouched), (unsigned long)m.stack_size);

    // AND INTO THE LOG RING, because this half is the half that gets read.
    //
    // Nothing printed above survives a reset. logdump does, and these two
    // numbers are what decides whether the handler had room to run: how far the
    // fault was from the bottom of the package's stack, and how deep anything
    // ever went.
    log_addf(LOG_K_ERR, "stack %08lx..%08lx sp %s, %lu below, deepest %lu of %lu",
             (unsigned long)base, (unsigned long)top,
             (sp >= base && sp < top) ? "inside" : "OUTSIDE",
             (unsigned long)(sp >= base && sp < top ? sp - base : 0),
             (unsigned long)(m.stack_size - untouched),
             (unsigned long)m.stack_size);
}

// The commands package `name` gives the shell, comma-separated into `out`: the
// ones it loads for (on demand), and the ones a resident package registered.
// How many were found.
uint32_t apps_commands_of(const char *name, char *out, uint32_t cap) {
    if (!out || !cap) return 0;
    out[0] = 0;
    uint32_t n = 0;
    // A resident package's commands are also noted for demand loading, so each
    // name is added once.
    const char *seen[DEMAND_MAX + 8];
    uint32_t nseen = 0;
    auto add = [&](const char *c) {
        for (uint32_t k = 0; k < nseen; k++) if (!strcmp(seen[k], c)) return;
        if (nseen < sizeof(seen) / sizeof(seen[0])) seen[nseen++] = c;
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%s%s", l ? ", " : "", c);
        n++;
    };
    for (uint32_t i = 0; i < g_demand_n; i++)
        if (g_demand[i] && !strcmp(g_demand[i]->pkg, name)) add(g_demand[i]->cmd);
    LoadedApp *a = find(name);
    if (a) {
        for (uint32_t i = 0; i < cmd_count(); i++) {
            const Command *c = cmd_at(i);
            if (c && c->owner == a->image) add(c->name);
        }
    }
    return n;
}
