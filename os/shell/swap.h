// Swap as the rest of the OS sees it (shell/swap.cpp): the totals for
// meminfo, fetch, htop and top, the make-room rung that pages memory out, and
// the call an owner of a paged block makes to bring it back.
#ifndef RPC_SWAP_H
#define RPC_SWAP_H

#include <stdint.h>

struct SwapTotals {
    // The whole picture in two numbers: what is in swap now, and what it can hold.
    uint32_t used_bytes, size_bytes;
    // The swap file packages use (fw_vm_*): on, how big, how full, its cache.
    bool     file_on;
    bool     file_auto;           // started by Swap.Auto for a package, not by `swap on`
    uint32_t file_bytes, file_used;
    uint32_t hits, misses, writebacks;
    // Swap.Auto: the OS's own memory in page files (core/pager.h).
    bool     auto_on;
    uint32_t paged_bytes, paged_blocks;
    uint32_t page_outs, page_ins, discards;     // since boot
    uint32_t discard_kb;
    uint32_t page_room;           // what the page files may still take now
};

// The totals. Cheap: no filesystem walk (the free space is the cached figure).
void swap_totals(SwapTotals *out);

// Swap.Auto, "true" unless set otherwise.
bool swap_auto_on(void);

// One rung of apps_make_room_step: throw away one idle cache block, or write
// one idle pageable block to a page file, under Swap.Auto's rules
// (core/autoswap.h). True when memory was given back.
bool swap_make_room_step(void);

// Bring a movable block back into RAM (a page-in). From task level only,
// holding no lock. 1: it is in RAM; 0: no memory for it now (it stays paged;
// room is made first, so this means none could be); -1: its contents are lost
// (its owner frees the handle and starts afresh).
int  swap_page_in(int id);

// --- between swap.cpp and swappage.cpp (or swappage_off.cpp) ----------------------

#define SWAP_AUTO_PATH "/os/vmswap"   // Swap.Auto's swap file for packages: this boot only
#define PAGE_DIR       "/os/page"     // Swap.Auto's page files (core/pager.h)

void swappage_boot(void);
void swappage_status(void);                 // what `swap auto` prints
void swappage_totals(SwapTotals *out);      // the paging half of swap_totals
// No swap and a package asked for `bytes` of it: start one if the rules allow
// (swap_start_auto_locked). With swap.cpp's lock held.
void swappage_vm_start(uint32_t bytes);
bool swap_start_auto_locked(uint32_t kb);

// Quiet-time work: delete page files nobody wants any more.
void swap_housekeep(void);

// A task with stack to spare and no lock held that will do page-outs for
// callers too deep to do one themselves (swappage.cpp): `tabs`' multiplexer
// says it is there (swap_helper) and serves requests from its loop.
void swap_helper(bool on);
void swap_helper_tick(void);

#endif  // RPC_SWAP_H
