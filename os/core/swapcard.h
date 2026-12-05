// swapcard: a swap file on a microSD card that survives the card being pulled out.
//
// The swap on a card is a file made on a computer, written in place through its raw
// sectors (shell/swap.cpp). A card can leave at any moment, so every read and write
// here can fail, and what happens next decides whether the swap is any use:
//
//   - The card goes. Reads and writes fail (the swap cache keeps every changed page
//     in RAM: vmem only drops a page once it has been written). The swap is GONE.
//   - The same card comes back. Its file is found again where it was, and its first
//     sector still carries the id written when this swap started, so it is this
//     swap's file and nothing else wrote to it. The swap carries on: the pages that
//     were waiting in RAM are written, and nothing was lost.
//   - Another card, or the file was changed or copied on a computer. The id or the
//     place differs. What was on the old card is gone for good, so the swap is LOST:
//     every read and write fails, and shell/swap.cpp starts afresh once the blocks
//     have been given up.
//
// The first sector of the file is that header; data starts at SWAPCARD_DATA. The id
// is new at every start, so a card that was in another board, or in this one before
// a restart, is never mistaken for the swap in use.
//
// Not thread-safe; shell/swap.cpp holds its lock around every call.
#ifndef RPC_SWAPCARD_H
#define RPC_SWAPCARD_H
#include <stdint.h>
#include <stdbool.h>
#include "fatro.h"

#define SWAPCARD_MAX_EXTENTS 32u
#define SWAPCARD_DATA        1024u     // the header's page; the swap starts after it
#define SWAPCARD_RETRY_MS    1000u     // how often a missing card is looked for

struct SwapCardOps {
    // The file's sectors, its size and the card's mount generation (sdcard.h).
    uint32_t (*extents)(const char *path, FatRoExtent *out, uint32_t max, uint32_t *size, uint32_t *gen);
    bool     (*read)(uint32_t gen, uint32_t lba, void *buf512);
    bool     (*write)(uint32_t gen, uint32_t lba, const void *buf512);
    void     (*poll)(void);             // notice a removal or an insertion now
    uint32_t (*now_ms)(void);
};

enum SwapCardState { SWAPCARD_OK = 0, SWAPCARD_GONE, SWAPCARD_LOST };

// What changed in the last call, for the log (taken with swapcard_event).
enum SwapCardEvent { SWAPCARD_EV_NONE = 0, SWAPCARD_EV_GONE, SWAPCARD_EV_BACK, SWAPCARD_EV_LOST };

struct SwapCard {
    SwapCardOps   ops;
    char          path[64];
    FatRoExtent   ext[SWAPCARD_MAX_EXTENTS];
    uint32_t      next, size, gen;
    uint8_t       id[8];
    SwapCardState state;
    SwapCardEvent event;
    uint32_t      last_try, gone_at;
    uint32_t      gone_count, back_count;
    uint8_t       sec[512];
};

// Start on `path`: find its sectors, write a header with `id` (8 random bytes).
// The usable size (after the header) in *usable. False with *why set: no such file,
// too many pieces, too small, or the card refused the header.
bool swapcard_open(SwapCard *c, const SwapCardOps *ops, const char *path, const uint8_t id[8],
                   uint32_t *usable, const char **why);

// Read or write n bytes at `off` of the swap (after the header). On a failure the
// card is looked for again (at most once per SWAPCARD_RETRY_MS while it is gone) and
// the operation retried once if it is back.
bool swapcard_read(SwapCard *c, uint32_t off, void *buf, uint32_t n);
bool swapcard_write(SwapCard *c, uint32_t off, const void *buf, uint32_t n);

// Look for a missing card now (also rate limited); true when the swap is usable.
bool swapcard_check(SwapCard *c);

SwapCardEvent swapcard_event(SwapCard *c);      // the last event, then NONE
#endif  // RPC_SWAPCARD_H
