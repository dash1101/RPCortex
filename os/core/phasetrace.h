// Where a command's time goes: `time -v`.
//
// The firmware already names its checkpoints (bb_note_phase, the black box), for
// a different reason: after a watchdog reset, the last one says what it was doing.
// The same names, with a timestamp each, answer the question a slow command asks:
// a package that took 140 ms to start on a Pico 2 W and 15 ms on a Pico 2 was
// spending that time somewhere between "looking the command up" and "its code
// returned", and the gaps between checkpoints say where.
//
// One trace at a time, for one task: the task that typed `time -v`. Every other
// task's checkpoints pass through unrecorded (a compare and a return), so leaving
// the hook in a shipped image costs nothing measurable. The entries are a heap
// block for the length of the trace, not a static table.
//
// Repeated checkpoints fold into one entry with a count: a package drawing a
// screen calls fw_millis hundreds of times, and each call notes a phase.
//
// Pure: the clock and "which task is this" are function pointers, so the host
// test drives it.
#ifndef RPC_PHASETRACE_H
#define RPC_PHASETRACE_H

#include <stdint.h>

#define PT_WHAT_MAX 40      // matches BlackBox.phase
#define PT_MAX_ENTRIES 64

struct PtEntry {
    uint32_t t_us;          // when it was first noted, from the start of the trace
    uint32_t last_us;       // when the last of its repeats was
    uint32_t repeats;       // 1 for a single note
    char     what[PT_WHAT_MAX];
};

struct PtHooks {
    uint32_t (*now_us)(void);
    int      (*self)(void);        // an id for the calling task; never -1
};

void pt_set_hooks(const PtHooks *h);

// Start a trace for the calling task. False when one is already running (on any
// task) or there is no memory for it.
bool pt_start(void);

// The checkpoint: recorded only on the tracing task. Safe on any stack and from
// any core; it never allocates, prints or locks.
void pt_note(const char *what);

// Stop the trace started on this task. The entries stay readable until pt_free.
void pt_stop(void);

uint32_t       pt_count(void);
const PtEntry *pt_at(uint32_t i);
uint32_t       pt_dropped(void);       // notes that did not fit

// Give the entries back. Only the task that started the trace.
void pt_free(void);

#endif
