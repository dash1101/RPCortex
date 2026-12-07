// Swap.Auto: when the OS may write memory to the page files by itself, and how
// much flash it may spend doing so. Pure: the caller measures, this decides.
// core/pager.h says what is paged and how; shell/swap.cpp asks these
// questions before every page-out.
//
// THE RULES (the order they are checked in):
//
//   1. Swap.Auto is on ("true", the default; `sudo swap auto off` stops it).
//      Paging is never started for its own sake: only the make-room ladder
//      asks (shell/apps.cpp apps_make_room_step, the sandbox's ladder), which
//      happens when a command, a package's call or a package's sandbox could
//      not get memory, after everything that costs no flash has given way.
//   2. The task asking holds no lock (task_crit_active) and has AS_STACK_NEED
//      of stack left. A page-out takes the filesystem lock and runs littlefs's
//      write path; a task holding another lock could be waited on by a task
//      holding the filesystem's (a `ls` prints from inside a directory walk),
//      and a package's 3 KB stack is not enough for a littlefs commit.
//   3. Nothing is filling the storage: no storage sink is open (a download, a
//      `put`, a `>` redirect, an update being written). A page file then
//      competes with the download for the same blocks, and the download is
//      what the person asked for.
//   4. There is room: after the page file, the free space stays at or above
//      as_floor (and the filesystem's own 98% guard refuses it anyway).
//   5. The wear budget has the bytes (AsBudget below).
//
// A discardable block (a cache: tuiterm's last frame) is thrown away rather
// than written, so only rule 2's lock half applies to it, and not Swap.Auto:
// discarding costs no flash and loses nothing a repaint does not rebuild.
#ifndef RPC_AUTOSWAP_H
#define RPC_AUTOSWAP_H

#include <stdint.h>

#define AS_MIN_IDLE_MS   5000u     // a block untouched this long may go
#define AS_STACK_NEED    3072u     // stack a page-out needs below the caller

enum AsWhy {
    AS_OK = 0,
    AS_OFF,         // Swap.Auto is off
    AS_LOCKED,      // the caller holds a lock
    AS_STACK,       // not enough stack for littlefs's write path
    AS_FILLING,     // something is writing a file (a download)
    AS_NO_ROOM,     // the page file would take the storage below its floor
    AS_WEAR,        // the wear budget is spent for now
};

struct AsGate {
    bool     enabled;      // Swap.Auto
    bool     locks_held;   // task_crit_active()
    uint32_t stack_left;   // below the caller's frame
    uint32_t sinks_open;   // storage sinks open (storage_sinks_open)
    uint32_t fs_total;     // the filesystem, bytes
    uint32_t fs_free;      // free now, bytes
    uint32_t bytes;        // the page file about to be written
};

// May a page file of g->bytes be written now? (The budget is asked last and
// separately: as_budget_take spends it.)
AsWhy as_may_page_out(const AsGate *g);
// The lock and stack half alone: may this caller discard a cache block?
AsWhy as_may_discard(const AsGate *g);
const char *as_why_str(AsWhy w);

// Free storage that paging never takes: max(32 KB, 1/32 of the filesystem).
uint32_t as_floor(uint32_t fs_total);
// Below this much free storage, with memory paged out, a download is told
// that the page files are running out of room: twice the floor.
uint32_t as_warn_level(uint32_t fs_total);

// --- wear -------------------------------------------------------------------------
//
// A page-out writes the block's bytes as a new littlefs file and a page-in
// deletes it. littlefs is copy-on-write and spreads writes over the free
// blocks (dynamic wear levelling), so what wears is the FREE part of the
// filesystem. The flash on all four boards is a Winbond W25Q-series part
// rated for 100,000 erase cycles per 4 KB sector.
//
// The budget is set so that paging flat out, at the budget's rate, for ten
// years would erase each free block AS_ENDURANCE times:
//
//   rate (bytes/hour) = free_blocks * AS_ENDURANCE * 4096
//                       / (AS_LIFE_HOURS * AS_ERASES_PER_BLOCK)
//
// AS_ERASES_PER_BLOCK is how many sectors are erased per 4 KB of page file,
// metadata commits and the page-in's delete included: 1.0 to 1.3 measured on a
// Pico 2 W (core/pager.h), budgeted at 2. The bucket holds an hour's rate, at
// least AS_BURST_MIN, so the first shortage after a quiet spell is served at
// once.
//
// AS_STACK_NEED: littlefs's commit path adds up to about 1.3 KB in the
// -fstack-usage figures (lfs_dir_traverse 208, orphaningcommit 152,
// relocatingcommit and compact 128 each, the file and block-device layers,
// flash_safe_execute), plus the pager's own frames and an exception frame.
// 3 KB is that with room to spare.
#define AS_ENDURANCE         100000u
#define AS_LIFE_HOURS        87600u    // ten years
#define AS_ERASES_PER_BLOCK  2u
#define AS_BURST_MIN         (64u * 1024u)

struct AsBudget {
    uint32_t tokens;        // bytes that may be written now
    uint32_t cap;           // the most it holds
    uint32_t rate;          // bytes added per hour
    uint32_t last_ms;       // when it was last topped up
    uint32_t spent_total_kb;
    bool     ready;
};

// The rate for a filesystem with this many free 4 KB blocks.
uint32_t as_rate_per_hour(uint32_t free_blocks);
// Set (or reset) the budget for the free space there is now; full.
void as_budget_init(AsBudget *b, uint32_t free_blocks, uint32_t now_ms);
// Top it up for the time that has passed.
void as_budget_refill(AsBudget *b, uint32_t now_ms);
// Spend `bytes` if it has them.
bool as_budget_take(AsBudget *b, uint32_t bytes, uint32_t now_ms);

#endif  // RPC_AUTOSWAP_H
