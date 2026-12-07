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
// Movable blocks at once. Their owners: a full-screen app's frame (tuiterm, at
// most six) and two per tab of `tabs`, which the RP2040 images leave out; each
// slot is 32 bytes of static RAM, which a Pico W counts.
#if defined(PICO_RP2040) && PICO_RP2040
#define RHEAP_NHANDLE  12
#else
#define RHEAP_NHANDLE  24
#endif

enum RheapSide { RHEAP_LOW = 0, RHEAP_HIGH = 1, RHEAP_AUTO = 2 };

// Where a movable block's contents are (rheap_mh_state).
enum RheapMhState {
    RHEAP_MH_RESIDENT = 0,  // in a block of this heap
    RHEAP_MH_OUT,           // in a block, and being copied to a page file
    RHEAP_MH_PAGED,         // only in its page file: no block
    RHEAP_MH_IN,            // in a block again, being read back; not usable yet
    RHEAP_MH_GONE,          // nowhere: discarded, or its page file could not be read
};

// What may be done with a movable block while nobody has it locked
// (rheap_mh_alloc_flags, rheap_mh_set_flags). Neither: it only moves.
#define RHEAP_MH_PAGEABLE     1u   // its contents may go to a page file and come back
#define RHEAP_MH_DISCARDABLE  2u   // its contents may be thrown away (a cache)

struct RheapHandle {
    uint32_t blk;       // the block's header offset; 0 while it has no block
    uint32_t bytes;     // what was asked for: the contents' size wherever they are
    uint16_t locks;     // nonzero: it does not move, and is not paged out
    uint16_t gen;       // bumped on free, so a stale handle is refused
    uint8_t  used;      // the slot is taken (blk alone cannot say: a paged block has none)
    uint8_t  state;     // RheapMhState
    uint8_t  flags;     // RHEAP_MH_PAGEABLE, RHEAP_MH_DISCARDABLE
    uint8_t  freeing;   // freed while being read back: given up when the read ends
    uint16_t touches;   // locks ever taken (mod 2^16): a page-out compares it
    uint16_t spare;
    uint32_t stamp;     // RHeap.clock when it was last locked or unlocked
    uint32_t key;       // its page file, while one is wanted (OUT, PAGED)
    uint32_t sum;       // its contents' checksum (PAGED), checked when read back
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
    uint32_t  clock;                // milliseconds, kept by the caller: handles' stamps
    uint32_t  orphans;              // paged handles freed: page files nobody wants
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
// PAGING. Because nothing may hold an unlocked block's address, its contents
// need not be in RAM at all: an unlocked handle can be written to a page file
// and its block freed (core/pager.h does that, and says when and why). The
// copy runs outside the heap's lock, which is held with interrupts off, so it
// is OPTIMISTIC rather than locked:
//
//   rheap_mh_out_begin    the handle is OUT: still in its block, still usable,
//                         and the compactor leaves it where it is;
//   (the caller copies it to a file)
//   rheap_mh_out_commit   only if nobody locked it, freed it or made it
//                         unpageable meanwhile (its touch count and generation
//                         say so) is the block freed and the handle PAGED;
//                         otherwise it is RESIDENT again and the copy is
//                         thrown away.
//
// So a lock never waits for a page-out. That matters: tabs takes its screen's
// lock inside the output layer, which spins and must never yield, and a wait
// there for a flash write on the same core would never end.
//
// mh_lock on a PAGED handle returns null and does NO I/O. Bringing one back is
// an explicit call its owner makes from task level (rheap_mh_in_begin, a read,
// rheap_mh_in_commit; pager_in does all three), and an owner must survive
// mh_lock returning null in any case. A handle freed while it is PAGED leaves
// a page file nobody wants: `orphans` counts them, for the pager to sweep.
int   rheap_mh_alloc(RHeap *h, uint32_t n);
// The same, with what may be done to it while unlocked (RHEAP_MH_*).
int   rheap_mh_alloc_flags(RHeap *h, uint32_t n, uint8_t flags);
void  rheap_mh_set_flags(RHeap *h, int id, uint8_t flags);
// RheapMhState, or -1 for no such handle.
int   rheap_mh_state(const RHeap *h, int id);

// The best block to page out or discard now: unlocked, RESIDENT, pageable or
// discardable, untouched for at least min_idle_ms of `clock`, at most
// max_bytes (0: any size). A discardable one first (it costs no write), then
// the least recently used. 0 when there is none.
int   rheap_mh_pick(const RHeap *h, uint32_t min_idle_ms, uint32_t max_bytes);

struct RheapOut { uint16_t gen, touches; uint32_t bytes; };
// Start a page-out into page file `key`. The contents' address while the copy
// runs, or null when this handle cannot be paged out now.
void *rheap_mh_out_begin(RHeap *h, int id, uint32_t key, RheapOut *o);
// The copy is in its file (with checksum `sum`). True: the block is freed and
// the handle PAGED. False: the handle was used meanwhile and stays; delete
// the file.
bool  rheap_mh_out_commit(RHeap *h, int id, const RheapOut *o, uint32_t sum);
// Throw a discardable block's contents away: the handle is GONE (its owner
// allocates afresh when it next wants it). False when it cannot be now.
bool  rheap_mh_discard(RHeap *h, int id);
// The same for the first discardable block untouched for min_idle_ms: its
// bytes, 0 when there is none. All an image that writes no page files needs.
uint32_t rheap_mh_discard_idle(RHeap *h, uint32_t min_idle_ms);
// Start bringing a PAGED handle back: a block for it, or null (no memory, or
// not PAGED). The handle is IN until rheap_mh_in_commit.
void *rheap_mh_in_begin(RHeap *h, int id, uint32_t *bytes, uint32_t *key, uint32_t *sum);
// The read is done: `ok` true makes it RESIDENT; false frees the block and the
// handle is GONE. Returns whether it is RESIDENT (false too when its owner
// freed it meanwhile; it is then freed now).
bool  rheap_mh_in_commit(RHeap *h, int id, bool ok);
// Is page file `key` still wanted (a handle OUT or PAGED with that key)?
bool  rheap_mh_key_live(const RHeap *h, uint32_t key);
// The orphan count since the last call, and zero it.
uint32_t rheap_mh_take_orphans(RHeap *h);

void *rheap_mh_lock(RHeap *h, int id);
void  rheap_mh_unlock(RHeap *h, int id);
void  rheap_mh_free(RHeap *h, int id);
uint32_t rheap_mh_size(const RHeap *h, int id);

// Moves at most one unlocked RESIDENT movable block, and only where that helps: into a
// hole on its own side further from the wilderness (the space it leaves then
// joins the hole or the wilderness next to it). Returns the bytes moved, 0 when
// there is nothing worth moving. Cheap when there is nothing: no block is
// touched when no movable block is unlocked.
uint32_t rheap_compact_step(RHeap *h);

#endif  // RPC_RHEAP_H
