// The longest times a core was held, and the longest times a task waited for one:
// `ps -s`.
//
// "It hangs every now and then" has two halves. Something held a core without
// yielding (a flash write, a long computation in a package, a lock held across
// work), and something else, often the shell or an SSH session, was ready to run
// and could not. The scheduler sees both at the moment it switches: how long the
// outgoing task ran since it got the core (its slice), and how long the incoming
// one had been runnable (its wait). This keeps the worst few of each, with the
// task's name, the core, the black box's last checkpoint at the time (what the
// device said it was doing), and for a wait, which task held the core just
// before.
//
// A flash write stops BOTH cores (the other one is locked out while the flash is
// unreadable), so one write can appear as two long slices, the writer's and an
// innocent task's on the other core. The checkpoint names the write; both are
// kept rather than guessing which is the victim.
//
// Called from inside the scheduler with interrupts masked, so it is cheap: the
// caller filters to events at or above LAT_MIN_US first, and this copies a few
// bytes. Pure, for the host test.
#ifndef RPC_LATENCY_H
#define RPC_LATENCY_H

#include <stdint.h>

#define LAT_KEEP     6          // per list
#define LAT_MIN_US   5000u      // shorter than this is not worth a slot
#define LAT_NAME_MAX 16
#define LAT_WHAT_MAX 32

enum LatKind { LAT_SLICE = 0, LAT_WAIT = 1 };

struct LatEvent {
    uint32_t us;                 // 0: an empty slot
    uint32_t at_ms;              // uptime when it ended
    uint8_t  core;
    char     who[LAT_NAME_MAX];  // the task that ran (slice) or waited (wait)
    char     other[LAT_NAME_MAX];// wait: the task that held the core before it
    char     what[LAT_WHAT_MAX]; // the black box's checkpoint at the time
};

// Record one. Keeps the LAT_KEEP longest of each kind, at most one per task
// name (the longest), so one busy task cannot hide every other.
void lat_note(LatKind kind, uint8_t core, const char *who, const char *other,
              const char *what, uint32_t us, uint32_t at_ms);

// The i-th longest of a kind (0 = longest), or null.
const LatEvent *lat_at(LatKind kind, unsigned i);

void lat_reset(void);

#endif
