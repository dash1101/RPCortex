// Kernel services: boot sequence, logging, heap accounting.
//
// The C++ analogue of v1's post.py + the RPCortex.py output/log helpers. Small
// on purpose — the kernel's job is to bring the machine up, mount storage, and
// hand control to the shell. Everything with a personality lives above it.
#ifndef RPC_KERNEL_H
#define RPC_KERNEL_H

#include <stdint.h>
#include <stddef.h>

// Single source of truth for version + codename, as v1 kept them in
// RPCortex.py. The banner and `ver` both read these.
//
// THE SCHEME: vMAJOR.MINOR.BUILD, with a label when it is not final.
//
//     v2.0.640-beta     a beta of v2.0, built at commit 640
//     v2.0.702-rc       a release candidate
//     v2.0.731          no label: final
//     v2.1.800          the next minor: a step in what the generation runs on or can do
//
// BUILD is the commit count, set by CMake, so it rises on its own, nobody types
// it, and it cannot disagree with the image. Every published release therefore
// has a number no other release has, and a later one is always newer. MINOR moves
// for a step in what the generation runs on or can do (a new architecture, a new
// subsystem), not for each release. MAJOR is a generation, the only thing with a
// codename, and changes with the platform: a new kernel, a new package ABI. A
// release never breaks packages; a change that would is a new MAJOR.
//
// The label (RPC_OS_SUFFIX) says how finished it is: "-beta", "-rc", "-rc2", or
// none. tools/release.py moves MINOR, MAJOR and the label; nothing else is
// hand-edited.
//
// Releases v2.01-beta to v2.05-beta used vMAJOR.ITER (an iteration count). They
// keep their tags; a device running one compares "2.05.635" against "2.0.640"
// and sees the new form as older, so it moves across once with
// `update online --force` (the v2.0 release notes say so).
#define RPC_OS_MAJOR    "2"
#define RPC_OS_MINOR    "0"
#define RPC_OS_SUFFIX   "-rc2.1"                // "-beta", "-rc", "-rc2", "-rc2.1" (a patch on rc2), ... or "" when final
#define RPC_OS_CODENAME "Vela II"                // the generation's name

// The build number, set by CMake from the commit count. "0" keeps a host build
// compiling; those do not run CMake's git step.
#ifndef RPC_OS_BUILD
#define RPC_OS_BUILD "0"
#endif

#define RPC_OS_VERNUM   RPC_OS_MAJOR "." RPC_OS_MINOR       // no 'v', no build: "2.0"
// What people read: "v2.0.640-beta". The build is in it, so it is never shown twice.
#define RPC_OS_VERSION  "v" RPC_OS_VERNUM "." RPC_OS_BUILD RPC_OS_SUFFIX
#define RPC_OS_LONG     RPC_OS_VERSION

// What the updater compares: "2.0.640". repo_version_cmp compares number by
// number, so a later build beats an earlier one and "2.1.x" beats every "2.0.x".
// The label is not in it, and neither is the git sha (a dirty tree adds a '+',
// which is not a number).
#define RPC_OS_BUILDVER RPC_OS_VERNUM "." RPC_OS_BUILD

enum LogLevel { LOG_INFO = 0, LOG_WARN = 1, LOG_ERROR = 2 };

// Logging goes to the serial console now and to a flash ring later. Kept behind
// one call so that second half is a change in one place, not a sweep — the
// mistake v1 made by printing directly all over the tree and then having to
// retrofit a capture buffer.
void klog(LogLevel level, const char *fmt, ...);

// Power-on sequence: clocks, storage mount, subsystem init. Returns false only
// on a failure that makes a usable shell impossible; the caller then drops to a
// recovery prompt rather than looping.
bool kboot(void);
bool kboot_rom_restarted(void);     // a flash or BOOTSEL restarted the chip; call first in main

// Save the current wall-clock time so a cold boot restores near it. Call after
// the clock is set or synced, and before a clean reboot.
void clock_persist(void);

// Mark this boot as having reached a usable shell. Until it is called a boot
// counts as failed — three in a row and kboot rebuilds the filesystem rather
// than leaving a device that needs another machine to recover.
void kboot_succeeded(void);

// Give the next boot a clean slate, without claiming this one worked.
void kboot_clear_strikes(void);

// Pretend n boots have already failed, so the recovery ladder can be tested.
void kboot_force_strikes(uint32_t n);

// Whether the recovery ladder decided this boot should load nothing. Read once,
// by the shell task, and combined with a safeboot the person asked for.
bool kboot_maintenance(void);

// Say that the restart about to happen was asked for, so the next boot does not
// announce it as a watchdog reset. Every deliberate restart on this part goes
// through the watchdog, so without this they are indistinguishable from a hang.
void kboot_expect_reboot(void);

// Free heap right now. The single number that mattered most in v1 — here it is
// honest (no GC to lie about fragmentation) and cheap.
uint32_t heap_free(void);

// Total heap arena, for reporting a used/total figure.
uint32_t heap_total(void);

// The largest single allocation that would succeed right now. Free bytes do not
// predict whether the next allocation works; this does. Exact on the RP2 heap
// (heap_rp2.cpp); found by probing where the platform's allocator cannot say.
uint32_t heap_largest(void);

// A block from the BOTTOM of the heap whatever its size, for something large
// that lives only for one operation and must not be left as a hole above what
// that operation allocates for keeps (the package loader's workspace; loader.h
// says why). Falls back to an ordinary allocation; give it back with free().
// Where the platform's allocator has no sides, it is malloc.
void *heap_alloc_low(size_t n);
// And from the TOP whatever its size: what a package load keeps (its code, data
// and veneers), so a small piece of it does not land above the workspace and
// turn the workspace into a hole when it goes. Same fallback.
void *heap_alloc_high(size_t n);

// The heap's own account of itself (heap_rp2.cpp; core/rheap.h). False where the
// platform's allocator is not that one.
struct HeapInfo {
    uint32_t total, free, largest;
    uint32_t middle;                    // the free middle (the wilderness)
    uint32_t low_holes, high_holes;     // free bytes in holes below / above it
    uint32_t used_blocks, free_blocks;
    uint32_t movable, movable_locked;
    uint32_t moved_blocks, moved_bytes; // by compaction, since boot
    uint32_t compact_worst_us;          // the longest one move held the heap's lock
    uint32_t compact_total_us;          // all moves together
    uint32_t compact_idle_steps;        // steps that found nothing to move
    uint32_t compact_idle_worst_us;     // and the longest of those
    uint32_t large_min;                 // from this size up, blocks come from the top
    uint32_t overhead;                  // the allocator's own bytes: its state and headers
};
bool heap_info(HeapInfo *out);
// Null when every invariant of the heap holds, else what failed.
const char *heap_check(void);

// Movable blocks: for a large buffer the OS owns and can find again through a
// handle. Lock it to use it; the pointer is good until the unlock and no longer,
// because an unlocked block may be moved to join free space together. 0 is no
// handle. Where the heap cannot move blocks these are plain allocations.
int   heap_mh_alloc(uint32_t n);
void *heap_mh_lock(int id);
void  heap_mh_unlock(int id);
void  heap_mh_free(int id);

// What may happen to a movable block while it is unlocked (core/rheap.h,
// core/pager.h): PAGEABLE, its contents may go to a page file on the flash and
// come back (heap_mh_lock then returns null until its owner brings it back
// with swap_page_in, shell/swap.h); DISCARDABLE, they may be thrown away (a
// cache: heap_mh_lock returns null and heap_mh_state says GONE). Neither: it
// only moves. Where the heap cannot page, these are plain flags nobody reads.
#define HEAP_MH_PAGEABLE     1u
#define HEAP_MH_DISCARDABLE  2u
enum { HEAP_MH_RESIDENT = 0, HEAP_MH_OUT, HEAP_MH_PAGED, HEAP_MH_IN, HEAP_MH_GONE };
int   heap_mh_alloc_flags(uint32_t n, uint8_t flags);
void  heap_mh_set_flags(int id, uint8_t flags);
// HEAP_MH_*, or -1 for no such handle.
int   heap_mh_state(int id);
// Throw away one DISCARDABLE block unused for min_idle_ms: its bytes, or 0.
uint32_t heap_mh_discard_idle(uint32_t min_idle_ms);
// The pager over this heap (core/pager.h), or null where the heap is not rheap.
struct Pager;
Pager *heap_pager(void);
// One step of compaction (at most one block moved); the bytes moved, 0 when
// there is nothing worth moving.
uint32_t heap_compact_step(void);

#ifdef RPC_HEAPTRACE
// A labelled point in the heap trace (core/heaptrace.h): what meminfo saw, so
// the computer replaying the trace can check its picture of the heap against it.
void heap_trace_mark(uint32_t free_bytes, uint32_t largest, uint32_t blocks);
#endif

#endif  // RPC_KERNEL_H
