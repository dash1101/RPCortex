// Packages kept loaded after use, as a cache: how much, and when it gives way.
//
// Loading a package only while it is used (core/residency.h) gave back a lot of
// memory, and made every start of an on-demand package a full load: open the
// file, read it, relocate it, run its app_main. On a Pico 2 W that is 25 to 30
// ms for calc or htop, every time. Most of that memory is free anyway most of
// the time, so a package whose use has just ended stays loaded as long as
// nothing else wants the room, the way an operating system keeps recently read
// files in memory that would otherwise sit empty. Starting it again is then a
// table lookup.
//
// The cache is the first thing to go. A package in it is idle by definition, so
// the make-room ladder (apps_make_room_step) unloads it like any other idle
// package, least recently used first; and the quiet-time sweep trims it as soon
// as free memory runs low, so allocations that never ask for room (a new SSH
// session's stack, a full-screen app's screen) still find the memory there.
//
// The limits are shares of the heap rather than fixed sizes, so one rule fits a
// Pico W with 98 KB of heap and a Pico 2 with 420 KB:
//
//   - at most CACHE_MAX_PKGS packages, together at most 1/CACHE_SHARE_DIV of the
//     heap;
//   - a package is kept only while at least 1/CACHE_KEEP_FREE_DIV of the heap is
//     free and the largest free block is at least 1/CACHE_KEEP_LARGEST_DIV of it;
//   - it is trimmed once free memory falls below 1/CACHE_TRIM_FREE_DIV, or the
//     largest block below 1/CACHE_TRIM_LARGEST_DIV (lower than the keep limits,
//     so a package is not kept and trimmed over and over at the boundary).
//
// Pure: the caller measures the heap and the cache, and this decides.
#ifndef RPC_PKGCACHE_H
#define RPC_PKGCACHE_H

#include <stdint.h>

#define CACHE_MAX_PKGS          4
#define CACHE_SHARE_DIV         8     // the cache holds at most 1/8 of the heap
#define CACHE_KEEP_FREE_DIV     3     // keep only while 1/3 of the heap is free
#define CACHE_KEEP_LARGEST_DIV  4     // ...and a 1/4-of-the-heap block is free
#define CACHE_TRIM_FREE_DIV     4     // trim below 1/4 free
#define CACHE_TRIM_LARGEST_DIV  6     // ...or a largest block under 1/6

struct CacheMem {
    uint32_t heap_total;
    uint32_t heap_free;      // now, with every cached package still loaded
    uint32_t heap_largest;
    uint32_t cached_bytes;   // what the cache holds now, not counting the candidate
    uint32_t cached_count;
};

// A package whose use has ended and that would otherwise be unloaded: may it
// stay, holding `bytes`?
bool cache_may_keep(const CacheMem *m, uint32_t bytes);
// Could a package of `bytes` (its image and its fresh-start copy) EVER be kept,
// on a heap of this size? When not, taking the copy is memory spent for nothing:
// the tailnet package's 54 KB copy sat beside it for as long as its node ran.
bool cache_could_keep(uint32_t heap_total, uint32_t bytes);

// Is the cache holding memory that is now needed? True: unload the least
// recently used cached package and ask again.
bool cache_must_trim(const CacheMem *m);

// The writable half of a package, kept as it was right after app_main so a
// cached package starts every use the way a fresh load would. Only the bytes up
// to the last non-zero one are stored; the rest (usually all of .bss) is zero.
// The length to store for `n` bytes at `p`.
uint32_t cache_snapshot_len(const uint8_t *p, uint32_t n);

#endif
