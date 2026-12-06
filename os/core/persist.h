// Persistence for the registry and the accounts table.
//
// The registry and users cores are pure (text in, text out). This is the thin
// device layer that reads their files off littlefs at boot and writes them back
// when they change. Kept apart so the cores host-test with no filesystem.
#ifndef RPC_PERSIST_H
#define RPC_PERSIST_H

#include <stdint.h>

// What the last load had to repair, if anything.
//
// Read after persist_load_all so the boot can SAY that a shadow copy was used.
// A device that healed itself silently has taught nobody that its flash is
// going, and the second time it happens there may be no shadow left.
struct PersistRepair {
    bool registry_restored;   // the primary was unreadable; the backup was good
    bool registry_lost;       // both were unreadable
    bool users_restored;
    bool users_lost;
};
const PersistRepair *persist_repair_report(void);

void persist_load_all(void);     // registry + users, at boot
void persist_save_registry(void);
void persist_save_users(void);
void persist_save_dirty(void);   // save whichever changed, now

// --- write-behind ---------------------------------------------------------------
//
// Saving the registry is two littlefs file writes, the file and its shadow, and
// on a Pico 2 W that measured 144 ms: most of the 172 ms `calc 1+1` took, because
// calc keeps its last answer in the registry. The shell used to save after every
// command that changed anything, on the task that ran it, so the prompt came back
// late after any such command and a package's exit waited for the flash.
//
// So the routine saves are written behind: a command that changed a setting asks
// for a save soon (persist_save_soon), and the save runs from the prompt's idle
// wait (persist_flush_due, from apps_housekeep) once PERSIST_DELAY_MS has passed
// since the first unsaved change. A board where no prompt ever idles still saves:
// a request PERSIST_MAX_MS old is written at once by the next persist_save_soon.
// A deliberate restart writes what is pending first (persist_flush).
//
// What is NOT written behind: the saves that guard access to the device (an
// account, a password, autonomy, Wi-Fi, SSH keys). Those call persist_save_*
// directly and stay immediate. The cost of the delay is that pulling the power
// within about a second of changing a setting can lose that change.
#define PERSIST_DELAY_MS 1000u
#define PERSIST_MAX_MS   10000u

// The clock the delay is measured on. Without one (the host suites that do not
// set it), persist_save_soon saves at once, as before.
void persist_set_clock(uint32_t (*now_ms)(void));

// A change was made that should reach the flash soon.
void persist_save_soon(void);

// From idle time: write what has waited PERSIST_DELAY_MS. True when it saved.
bool persist_flush_due(void);

// Write anything unsaved now, before a restart or anything that takes the flash.
void persist_flush(void);

// Something is changed in memory and not yet on the flash.
bool persist_pending(void);

// --- the signed-in user's own settings ----------------------------------------
//
// The "User." half of the registry lives in that person's home directory and is
// swapped in at login. See the note in registry.h for which keys those are and
// why it is not simply everything an app owns.

// Load <user>'s settings and make them the active scope. Called once a login
// has succeeded, and safe on a user who has never had any.
void persist_scope_enter(const char *user);

// Write them back if they changed, then forget them. Called at logout, and
// before a login replaces the scope with somebody else's.
void persist_scope_leave(void);

// Write them out now, without leaving the scope. persist_save_dirty calls this.
void persist_save_scope(void);

#endif  // RPC_PERSIST_H
