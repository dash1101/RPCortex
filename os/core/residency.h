// When a loaded package goes back to being a file: the decisions, kept apart
// from the table in shell/apps.cpp so a host test can drive them.
//
// A package holds RAM for as long as it is loaded: its writable half always, and
// its code too when it is not running from the flash slot. Most of them do their
// work inside one command and then sit there. On a Pico 2 W after an hour of use,
// greet, bench, probe and tuidemo were all resident and idle, and the board could
// not find the memory for an HTTPS connection or a package's sandbox.
//
// So a package is loaded only while something is using it, unless it says it
// must stay (RPC_APP_F_RESIDENT). Three moments decide:
//
//   - right after its command returns (res_after_use): an RPC_APP_F_ON_DEMAND
//     package goes at once, as it always has;
//   - when the board is quiet (res_idle_due): a package that set neither flag —
//     every one built before this existed — goes after RES_IDLE_MS unused, which
//     keeps the short-term state an older package might expect between two of
//     its commands typed one after the other;
//   - when memory runs short (res_pick_victim): any of them, the least recently
//     used first, before anything that needed the memory is refused.
//
// Never while it is in use. "In use" is the part that has gone wrong before:
// a task running inside it, a task it asked for that has not had its first turn
// yet (httpd's `bg` returns before its server task starts, and unloading in that
// gap killed the server without a word), or a command that has looked the
// package up and not entered it yet. The table knows all three; this only reads
// the answer.
#ifndef RPC_RESIDENCY_H
#define RPC_RESIDENCY_H

#include <stdint.h>

// How long a package with no flag stays loaded after its last use.
#define RES_IDLE_MS 20000u

struct ResState {
    bool     resident_flag;   // RPC_APP_F_RESIDENT: never unloaded by any of this
    bool     on_demand_flag;  // RPC_APP_F_ON_DEMAND: unloaded as soon as it is unused
    bool     can_reload;      // its commands are remembered, so typing one loads it again
    bool     has_commands;    // it registered any: without, it is only here for its task
    bool     in_use;          // a task inside it, one it spawned, or a command on its way in
    uint32_t last_used_ms;    // when its last use ended (or it was loaded)
    uint32_t bytes;           // RAM it holds, for choosing and for reporting
    bool     cached;          // kept after its use as a cache (core/pkgcache.h):
                              // no timer unloads it, only a need for the memory
};

// Straight after a use ends. True: unload it now.
bool res_after_use(const ResState *s);

// From the quiet-time sweep. True: it has been unused for long enough.
bool res_idle_due(const ResState *s, uint32_t now_ms);

// Under memory pressure: may this one go at all?
bool res_evictable(const ResState *s);

// The one to evict first among n, or -1 when none may go. The least recently
// used; among equals, the larger. Wrap-safe against now_ms.
int res_pick_victim(const ResState *s, int n, uint32_t now_ms);

#endif
