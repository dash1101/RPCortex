// The bookkeeping behind pausing a driver for a download (shell/drvpause.h): which
// task holds the scope, how deep it is, and which drivers it stopped. Pure, and
// host-tested (os/host/drvpstate_test.cpp); shell/driver.cpp does the stopping and
// starting.
#ifndef RPC_DRVPSTATE_H
#define RPC_DRVPSTATE_H

#include <stddef.h>

#define DPS_MAX 4              // drivers one scope may stop (one per class is plenty)
#define DPS_ENTRY 128          // "<name> <opts>", as Driver.<Class> holds it

struct DrvPauseState {
    int  owner;                // the task whose scope is open; -1 when none is
    int  depth;
    int  n;
    char entry[DPS_MAX][DPS_ENTRY];
};

void dps_init(DrvPauseState *s);
// Opens the scope for `self`, or nests one it already holds. A second task's begin
// is ignored: it gets no scope, and its end does nothing.
void dps_begin(DrvPauseState *s, int self);
// True when `self` holds the scope and there is room to stop one more.
bool dps_may_pause(const DrvPauseState *s, int self);
// Has a driver of this name been stopped in this scope? The name, not a prefix:
// "oled" is not "oled2".
bool dps_has(const DrvPauseState *s, const char *name);
// Notes a stopped driver. False when there is no room or the entry does not fit.
bool dps_add(DrvPauseState *s, const char *entry);
// Closes one level for `self`. True when the outermost one closed, and the entries
// are then the drivers to start again (dps_clear after).
bool dps_end(DrvPauseState *s, int self);
void dps_clear(DrvPauseState *s);

#endif  // RPC_DRVPSTATE_H
