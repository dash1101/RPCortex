// The pager: memory the OS owns, written to a page file when RAM runs short
// and read back when its owner needs it. Swap.Auto turns it on (autoswap.h).
//
// WHAT CAN BE PAGED, AND WHY SO LITTLE. Neither chip has an MMU. A load from an
// address cannot be made to fetch from a file, so the only memory that can
// leave RAM is memory nothing holds a raw pointer to while it is gone. On this
// OS that is exactly the movable heap blocks (kernel.h heap_mh_*): reached
// through a handle, only between lock and unlock. Everything else was looked
// at and is out:
//
//   - Task stacks, package code and data, the sandbox a package runs in, TLS
//     and network buffers: full of absolute addresses (return addresses, saved
//     registers, pointers into themselves) and touched from interrupts, the
//     radio driver and the other core. They must come back to the same
//     address, which a heap cannot promise, so paging them would free nothing.
//   - The package cache's copies: the package's own file is already their
//     backing store. Unloading (the make-room ladder's third rung) frees the
//     same memory with no write at all.
//   - An idle package's writable data: the same absolute-address problem.
//     Unloading it (it reloads from its file) is the version of this that works.
//   - A pooled sandbox holds no contents: giving it back is free.
//
// So the pager handles movable blocks whose owner said, when it allocated
// them or later, what may happen to them while unlocked (rheap.h):
//
//   - DISCARDABLE: tuiterm's last frame, a copy of what the terminal shows.
//     Thrown away, not written: the next frame repaints everything.
//   - PAGEABLE: a `tabs` tab's screen and its history, while the tab is in the
//     background and its shell is waiting at the prompt. Its output then comes
//     only from its own task, after a key, and the tab's task brings both back
//     before it takes the key (shell/tabs.cpp).
//
// A tab's screen is the one thing it would be natural to page and is not,
// otherwise: tabs writes it from inside the output layer, a section that
// spins and must never yield, so its owner could never wait there for flash.
//
// MEASURED (why it matters, board by board; meminfo through rpc, 2026-12-07):
//
//   - Pico 2 with four 100x29 tabs that each printed 1000 lines: 171 KB used
//     against 80 KB with none; of the 91 KB, 8 movable blocks (four screens of
//     5.8 KB and four 16 KB histories, 87 KB) are pageable whenever the tabs
//     are in the background.
//   - Pico 2 W running the tailnet package: 241 KB of 320 KB used, the largest
//     free block 33 KB; tailnet alone holds 102 KB (46 KB of code it runs from
//     RAM, the flash slot being Phylax D1's). htop then needs a sandbox (two
//     blocks of about 12 KB), its own 13 KB and a 12 KB terminal frame. From the
//     console it started; inside `tabs`, with the tabs' screens and histories
//     beside it, it was refused (the log showed the histories thrown away and
//     the sandbox still refused). Paging the background tabs is what moves
//     that case.
//   - The same Pico 2 W, `tabs` at 132x40 (a 10 KB screen per tab), one tab
//     with 1000 lines of history (16 KB), `sudo tailnet up` in a second and
//     `htop` in a third. Before this: htop refused, no memory for its sandbox
//     (57 KB free, largest 34 KB). With it: three blocks (37 KB) paged out,
//     htop got its sandbox, then could not get its 12 KB frame (85 KB free in
//     pieces after it gave up): everything pageable was out, and what is left
//     is stacks and tailnet. With four such tabs, tailnet itself could not
//     start before this (its task's sandbox); with it, it starts (17 KB paged
//     out). With two tabs, or at the plain console, htop starts either way.
//     History paged out and back was intact (348 lines, scrolled back to).
//   - Pico and Pico W standard images have no `tabs`. Their only movable block
//     is the full-screen app's frame (6 KB at 80x24), so on them the pager
//     discards that frame and nothing is ever written. What actually runs out
//     there (a 45 KB TLS session, a sandbox, a demand load into a fragmented
//     heap: `memfrag 4` on a Pico left 101 KB free in 4 KB pieces and
//     selftest could not load) cannot be paged at all.
//
// THE PAGE FILES are /os/page/<key>, one per paged block: its contents,
// compressed when that saves a quarter (core/pagelz.h, in the page store of
// shell/swappage.cpp; a screen goes to a sixth or less, a history to about 40%),
// and as they were otherwise. The size and a checksum of the contents stay in
// the handle, so a file decompressed wrongly is caught like a torn one. The folder is
// read-protected like /os/ssh (a tab's history is another session's
// terminal) and emptied at every boot. One file per block, written whole and
// never in place: littlefs rewrites a file from a change to its end, and the
// first swap file showed what a write into the middle of a big file costs.
// Never on a microSD card: a card is removable and readable on any computer,
// and the card's FAT is read-only here, so a file per block cannot be made.
//
// WEAR, measured on that Pico 2 W with `iostat -t` before page files were
// compressed: 16 erases for 64 KB paged out (16 blocks), 12 for 37 KB (with one
// page-in and its delete): 1.0 to 1.3 sector erases per 4 KB of page file,
// metadata included. core/autoswap.h budgets 2, and still charges a block's
// full size against that budget and against the room on the filesystem, which
// compression only makes more conservative.
//
// SPEED: what a tab costs to write into did not measurably change (`time cat`
// of 1000 lines into a tab on the Pico 2 W: 0.324 s before, 0.331 to 0.337 s
// after; to /dev/null 0.089 and 0.095 s), and nothing here runs until an
// allocation has already failed every cheaper rung.
//
// DEEP CALLERS. A package's call that starts a task had 1.6 KB of stack left
// when memory ran short (measured), less than littlefs's write path needs, so
// such a caller asks `tabs`' multiplexer to do the page-out on its own stack
// and waits for it (shell/swappage.cpp).
//
// THE PROTOCOL (rheap.h, PAGING): pick, begin (the block stays usable),
// write, commit only if untouched. A page-in is the owner's call, from task
// level: a block, the read, the checksum, commit. Every step here runs with
// the heap's lock held only around the rheap calls, never across the I/O.
//
// Pure apart from the two seams: the heap lock (none on the host) and the
// store (littlefs on a board, memory in pager_test).
#ifndef RPC_PAGER_H
#define RPC_PAGER_H

#include <stdint.h>
#include "rheap.h"

struct PageStore {
    void *ctx;
    // Write page file `key` whole (create or replace). False: nothing usable is left.
    bool     (*write)(void *ctx, uint32_t key, const void *data, uint32_t n);
    // Read exactly n bytes of page file `key`. False on any shortfall.
    bool     (*read)(void *ctx, uint32_t key, void *buf, uint32_t n);
    void     (*remove)(void *ctx, uint32_t key);
    // Remove every page file whose key keep() refuses. Returns how many went.
    uint32_t (*sweep)(void *ctx, bool (*keep)(void *kctx, uint32_t key), void *kctx);
};

struct PagerStats {
    uint32_t outs, ins, discards;       // done
    uint32_t aborts;                    // page-outs given up: the block was used meanwhile
    uint32_t lost;                      // page files that could not be read back
    uint32_t write_fails;
    uint32_t out_kb, in_kb, discard_kb; // since boot
    uint32_t swept;                     // orphan files removed
};

struct Pager {
    RHeap     *heap;
    uint32_t (*hold)(void);             // the heap's lock (null on the host)
    void     (*unhold)(uint32_t);
    PageStore  store;
    uint32_t   next_key;
    PagerStats st;
};

// The checksum kept for a page file.
uint32_t pager_sum(const void *p, uint32_t n);

// Choose what one step would do: a handle (0 for none) and whether it would
// be discarded rather than written.
int pager_pick(Pager *pg, uint32_t min_idle_ms, uint32_t max_bytes, bool *discard, uint32_t *bytes);

// Discard handle `id` (a cache). The bytes given back, 0 if it could not.
uint32_t pager_discard(Pager *pg, int id);
// Write handle `id` to a page file and free its block. The bytes given back,
// 0 if it was used meanwhile or the write failed (it then stays as it was).
uint32_t pager_out(Pager *pg, int id);

enum { PAGER_IN_LOST = -1, PAGER_IN_NOMEM = 0, PAGER_IN_OK = 1 };
// Bring handle `id` back. OK when it is in RAM (or already was), NOMEM when
// there is no block for it now (it stays paged; try again), LOST when its
// contents are gone (its page file was unreadable, or it was discarded): its
// owner frees the handle and starts afresh.
int pager_in(Pager *pg, int id);

// Delete page files nothing wants (handles freed while paged; files left by a
// page-out that stopped halfway). Cheap when there is nothing to do.
uint32_t pager_sweep(Pager *pg, bool force);

// What is in page files now.
void pager_paged(Pager *pg, uint32_t *bytes, uint32_t *blocks);

#endif  // RPC_PAGER_H
