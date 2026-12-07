// Getting a package its sandbox when memory is short: what is tried, in what
// order, and what happens when none of it works.
//
// A sandboxed package runs on a stack and a heap of its own (shell/apps.cpp), so
// running one needs two blocks of about twelve kilobytes each. On a fragmented
// heap they may not be there. Until this existed the package then ran anyway,
// with the OS's full privileges and a warning: `bench` did, seven times in a row,
// on a Pico 2 W that had been busy for an hour. A shortage of memory must never
// be a way out of the sandbox.
//
// The order:
//   1. the allocation itself;
//   2. give back the stacks and heaps kept for packages between their runs, and
//      try again;
//   3. unload idle packages one at a time, least recently used first, trying
//      again after each;
//   4. page idle memory out (Swap.Auto, shell/swap.cpp), a step at a time,
//      trying again after each: it costs flash wear, so after the packages,
//      which cost nothing to load again;
//   5. still nothing: where a person is at a terminal, tell them what the sandbox
//      is for and ask, defaulting to No; anywhere else (link's EXEC, a script, a
//      service, a startup line, a background job, a package's own worker)
//      refuse, because nobody would see a warning.
//
// Pure: every step is a function pointer, so the host test can make each one
// fail or succeed and watch the order.
#ifndef RPC_SBXLADDER_H
#define RPC_SBXLADDER_H

#include <stdint.h>

enum SbxOutcome {
    SBX_BOXED,          // it has its sandbox
    SBX_UNBOXED_ASKED,  // no sandbox; a person was told and said yes
    SBX_REFUSED,        // no sandbox and it does not run
};

// Who can be asked, as the caller found it (sudo_can_ask's answer, folded).
enum SbxAsk {
    SBX_ASK_PERSON,     // a terminal with somebody at it
    SBX_ASK_NOBODY,     // background work of any kind
};

struct SbxSteps {
    void *ctx;
    bool     (*try_alloc)(void *ctx);           // true: the sandbox is allocated
    uint32_t (*reclaim_pool)(void *ctx);        // bytes given back; 0 when none
    uint32_t (*evict_one)(void *ctx);           // bytes given back by ONE package; 0 when none may go
    SbxAsk   (*who_can_ask)(void *ctx);
    // Show the warning and read the answer. True only for an explicit yes.
    bool     (*ask)(void *ctx);
    // One step of paging out (or compacting): true when it gave something
    // back. Optional; after evict_one runs out.
    bool     (*page_out)(void *ctx);
};

// The most packages unloaded for one sandbox before giving up. A table holds 16;
// this only stops a broken evict_one that reports progress for ever.
#define SBX_MAX_EVICT 16
// The most page-out steps for one sandbox: a compaction step counts as one.
#define SBX_MAX_PAGE  32

SbxOutcome sbx_obtain(const SbxSteps *st);

// The answer typed at the question. Only y or yes (any case), with nothing else
// on the line but spaces; Enter alone, Ctrl+C, and anything else are No.
bool sbx_answer_is_yes(const char *line);

#endif
