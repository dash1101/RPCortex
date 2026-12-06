// The heap: one arena, small blocks from the bottom, large ones from the top.
//
// WHY NOT newlib's allocator. It is a good general-purpose allocator for a
// machine whose address space is cheap. Here the arena is 100 to 320 KB, nothing
// can be remapped (no MMU), and what decides whether the next TLS handshake or
// package load works is the LARGEST free block, not the free total. newlib's
// allocator places a block wherever it fits best at that moment, so a 48-byte
// block that lives for an hour lands in the middle of the space a 38 KB TLS
// buffer will need ten minutes later, and from then on the largest block is half
// of what is free.
//
// WHAT THIS DOES INSTEAD. The arena's free middle is one block, the WILDERNESS.
// Ordinary allocations are taken from below it (holes first, then the
// wilderness's bottom edge), large ones (RHEAP_LARGE_MIN and over: stacks,
// package images, TLS buffers, screens) from above it (holes first, then its top
// edge). The two kinds of block therefore never interleave, and a block freed
// next to the wilderness gives its space straight back to the one piece that
// matters. Holes on each side are kept in two-level segregated lists (TLSF), so
// finding one is a few bit operations whatever the heap holds.
//
// MOVABLE BLOCKS. Some large OS buffers can live anywhere as long as their owner
// is told where (rheap_mh_*): a handle, locked while it is being used, and moved
// by rheap_compact_step while it is not, into holes away from the wilderness, so
// the space it leaves joins it. Locked blocks, and every ordinary block, never
// move.
//
// Pure: no locks, no hardware. The caller (heap_rp2.cpp on a board) holds a lock
// around every call. Every offset is 32 bits whatever the host, so a host test
// replays a board's trace with the board's exact block sizes.
#ifndef RPC_RHEAP_H
#define RPC_RHEAP_H

#include <stdint.h>
#include <stddef.h>

// Allocations this size and over come from the top. Chosen from the board
// traces (tools/heaptrace.py): see heap_rp2.cpp.
#define RHEAP_LARGE_MIN_DEFAULT 2048u

#define RHEAP_NCLASS   128
#define RHEAP_NHANDLE  24

enum RheapSide { RHEAP_LOW = 0, RHEAP_HIGH = 1, RHEAP_AUTO = 2 };

struct RheapHandle {
    uint32_t blk;       // the block's header offset, 0 when the slot is free
    uint32_t bytes;     // what was asked for: the contents' size wherever they are
    uint16_t locks;     // nonzero: it does not move
    uint16_t gen;       // bumped on free, so a stale handle is refused
};

struct RHeap {
    uint8_t  *base;                 // offsets are from here; base + 4 is the first block
    uint32_t  end;                  // offset of the end sentinel
    uint32_t  w_lo, w_hi;           // the wilderness [w_lo, w_hi); a block when not empty
    uint32_t  large_min;
    uint32_t  free_bytes;           // in free blocks, headers included
    uint32_t  used_blocks;
    uint32_t  head[2][RHEAP_NCLASS];
    uint32_t  map[2][RHEAP_NCLASS / 32];
    RheapHandle mh[RHEAP_NHANDLE];
    uint32_t  moved_blocks, moved_bytes;   // by the compactor, ever
};

struct RheapStats {
    uint32_t total;         // bytes in the arena's blocks
    uint32_t free;          // bytes in free blocks (what a free figure means)
    uint32_t largest;       // the largest request that would succeed now
    uint32_t wilderness;    // bytes in the wilderness block
    uint32_t used_blocks, free_blocks;
    uint32_t low_holes, high_holes;      // bytes in free blocks below / above it
    uint32_t movable, movable_locked;    // handle blocks
};

// `size` bytes at `mem`; false when it is too small to hold anything.
bool rheap_init(RHeap *h, void *mem, uint32_t size, uint32_t large_min);

void *rheap_alloc(RHeap *h, uint32_t n);
// Placed on a given side regardless of size (RHEAP_AUTO decides by size).
void *rheap_alloc_side(RHeap *h, uint32_t n, RheapSide side);
void  rheap_free(RHeap *h, void *p);
// Grow or shrink without moving. False when it would have to move; the block is
// then unchanged and the caller allocates, copies and frees.
bool  rheap_resize(RHeap *h, void *p, uint32_t n);
// What the caller may use of a block it holds.
uint32_t rheap_usable(const RHeap *h, const void *p);
// Whether `p` is a block this heap handed out (and still holds).
bool  rheap_owns(const RHeap *h, const void *p);

void  rheap_stats(const RHeap *h, RheapStats *st);
// The largest request that would succeed, without the full walk rheap_stats does.
uint32_t rheap_largest(const RHeap *h);

// Every block in address order: offset of the payload, size of the block,
// whether it is in use, whether it is movable. Return false to stop.
typedef bool (*RheapWalkFn)(void *ctx, const void *payload, uint32_t block_size, bool used, bool movable);
void  rheap_walk(const RHeap *h, RheapWalkFn fn, void *ctx);

// Every invariant, checked. Returns null when all hold, else what failed.
const char *rheap_check(const RHeap *h);

// --- movable blocks ------------------------------------------------------------
//
// A handle is a small positive number, 0 for none. The pointer from mh_lock is
// good until the matching mh_unlock and NO LONGER: unlocked, the block may move
// at any allocation. Locks nest. A caller must survive mh_lock returning null.
//
// PAGING (not built yet; the shape is here for it). Because nothing may hold an
// unlocked block's address, its contents need not be in RAM at all: an unlocked
// handle can be written to swap (core/vmem) and its block freed, and mh_lock then
// means "make resident": allocate a block, read the contents back, lock. Hence
// `bytes` is kept in the handle rather than read from the block, and mh_lock may
// return null (no memory to page back into). The swap I/O can wait, so it cannot
// run under the heap's lock, which is held with interrupts off: paging out is
// claim the handle (state "in transit", under the lock), copy to swap (outside
// it), then free the block and record the swap handle (under it again); paging
// in is the same three steps the other way, with mh_lock waiting while a handle
// is in transit. What is missing is that state, the swap handle in this struct,
// and the policy for when swap turns itself on (Swap.Auto).
int   rheap_mh_alloc(RHeap *h, uint32_t n);
void *rheap_mh_lock(RHeap *h, int id);
void  rheap_mh_unlock(RHeap *h, int id);
void  rheap_mh_free(RHeap *h, int id);
uint32_t rheap_mh_size(const RHeap *h, int id);

// Moves at most one unlocked movable block, and only where that helps: into a
// hole on its own side further from the wilderness (the space it leaves then
// joins the hole or the wilderness next to it). Returns the bytes moved, 0 when
// there is nothing worth moving. Cheap when there is nothing: no block is
// touched when no movable block is unlocked.
uint32_t rheap_compact_step(RHeap *h);

#endif  // RPC_RHEAP_H
