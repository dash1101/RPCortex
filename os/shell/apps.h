// The table of resident loaded apps (packages).
//
// A one-shot app is unloaded the moment app_main returns. A package — one that
// registered shell commands — must stay resident, and therefore must be tracked
// so it can later be unloaded cleanly: its commands removed (cmd_remove_owner)
// and its image freed (app_unload). This table is that record. It is the piece
// that turns "run keeps it until reboot" into a real install/remove lifecycle.
#ifndef RPC_APPS_H
#define RPC_APPS_H

#include "loader.h"
#include "task.h"

// Entering and leaving package code.
//
// Everything a package runs — app_main, and later every command it registered —
// goes through these, and they are the only reason the protection regions ever
// point at anything. Entering describes the package's two halves to the
// hardware: code read-only, data non-executable. Leaving puts back whatever was
// there before, which is usually nothing.
//
// `mem` is filled in by app_enter and handed back to app_leave. Passing it back
// rather than clearing means a package entered from inside another package
// leaves the outer one still protected. Nothing can nest today; this costs one
// stack slot and means it never has to be revisited.
void app_enter(const LoadedApp *app, TaskAppMem *saved, bool *had_saved);
void app_leave(const TaskAppMem *saved, bool had_saved);

// The same, for a command that a package registered — found by the owner token
// the command carries, which is the package's image. False if the owner is not
// a resident package, in which case it is a built-in and nothing is protected.
bool app_enter_owner(const void *owner, TaskAppMem *saved, bool *had_saved);

// Run package code the way this board can: sandboxed where the protection
// hardware allows it, privileged where it does not. The one place that decides,
// so `run`, a registered command and a boot-time load all get the same answer.
int app_run(const LoadedApp *app, int (*fn)(int), int arg);

// The same, for a command a package registered — found by the owner token the
// command carries. `fn` takes argc/argv rather than an int, so it is passed
// through as-is; false means the owner is not a resident package, and the
// caller should just call it.
bool app_run_owner(const void *owner, int (*fn)(int, char **), int argc,
                   char **argv, int *ret);

// Copy a loaded app into the resident table. Returns the stored record (whose
// image/veneer pointers are unchanged and stay valid) or nullptr if full or a
// package of that name is already resident.
LoadedApp *apps_store(const LoadedApp *app);

// Unload a resident package by name: remove its commands, free its image, free
// the slot. Returns false if no such package is loaded, and ALSO if a task is
// currently executing it — ask apps_busy_pid to tell the two apart.
bool apps_unload(const char *name);

// Packages that load only while their command runs: every package unless it set
// RPC_APP_F_RESIDENT (core/residency.h has when each goes).
// `cmd` is one of theirs, not loaded: load its package now (true when the
// command can now be resolved), writing the package's name to `pkg`.
// 1: loaded (and counted in, so apps_use_end must follow). 0: not such a
// command. -1: it is, and could not be loaded; the reason was already printed.
int apps_demand_load(const char *cmd, char *pkg, uint32_t cap);
// Whether an installed package registers this command (it need not be loaded now).
bool apps_demand_has(const char *cmd);
// The load for a command on this task was refused for want of a sandbox (and
// the person was told): pkg.cpp does not then try the file after the slot.
bool apps_load_refused(void);
// The command has returned: unload the package again (unless something is
// still inside it).
void apps_demand_release(const char *pkg);
// A command of an already loaded package is about to run (`owner` is the token
// the command carries): count it in so nothing unloads the package before the
// command enters it. False when no loaded package owns it any more. The name is
// written to `pkg` for apps_use_end, which must follow once the command returns.
bool apps_use_begin(const void *owner, char *pkg, uint32_t cap);
void apps_use_end(const char *pkg);
// A package is gone from the device: forget the commands that would load it.
void apps_demand_forget(const char *pkg);
// Is the calling task running inside this package right now (a line the package
// ran through fw_shell_run)?
bool apps_self_is(const char *name);
// Is anything using this package (a task in it, one it spawned, a command)?
bool apps_in_use(const char *name);

// Making room. One step: the stacks and heaps kept for packages between runs,
// else one idle package (least recently used). False when nothing was left to
// give back; callers retry what failed after each true.
bool apps_make_room_step(void);
uint32_t apps_evict_one(void);
// The last step, after every idle package: something that holds memory a
// person would miss but can do without (the history `tabs` keeps). One step,
// true when it gave something back. One hook; null to remove it.
void apps_set_room_hook(bool (*fn)(void));
// From the console prompt while it waits for keys: unload packages unused long
// enough and give back pooled sandboxes nobody has used for a while.
void apps_housekeep(void);
// pkg.cpp, around boot's load of every installed package: nobody is asked
// anything then (see sandbox_get in apps.cpp).
void apps_boot_loading(bool on);

// The commands known this way, for `apps`, `help` and completion: i from 0.
bool apps_demand_at(uint32_t i, const char **cmd, const char **help, const char **pkg);

// Is a package by this name already loaded? pkg_install_file loads what it
// installs, so the boot walk over the index would otherwise load it a second
// time — and the second copy cannot register the commands the first already
// owns, which reads as four packages failing when nothing is wrong with any of
// them.
bool apps_resident(const char *name);
// The commands package `name` gives the shell, comma-separated; how many.
uint32_t apps_commands_of(const char *name, char *out, uint32_t cap);

// The pid of a task sitting inside this package right now, or -1.
//
// A package's command yields on every ABI call it makes, so the shell can be
// parked in the middle of one indefinitely while something else removes the
// package. Freeing it there hands the heap back memory a task is about to
// return into.
int apps_busy_pid(const char *name);
// The name of the loaded package whose image this is, or null.
const char *apps_name_of(const void *image);

// The image a resident package was loaded at, or null if it is not loaded.
//
// This is the token a Command carries in its `owner` field, so it is what
// answers "does this command belong to that package" — which is how `pkg
// install` works out that the service keeping a package busy is one of its own,
// rather than something it has no business stopping.
const void *apps_owner_of(const char *name);

// Load an app file, run its app_main, and either keep it resident (if it
// registered commands) or unload it. The one place the load-run-resident flow
// lives, shared by `run`, `pkg install`, and boot-time package loading. Returns
// app_main's value, or -1 if the file could not be loaded. `quiet` suppresses
// the per-run chatter (used for boot loading).
int apps_launch(const char *file, int arg, bool quiet);

// A FAT PACKAGE (core/fatapp.h) read in place: if `whole` is one, `out` reads
// the build `arch` runs best, its SHA-256 checked first, through `ctx` (which
// must outlive `out`). 1 when `out` is set, 0 when `whole` is not a fat
// package (use it as it is), -1 when it is one this board cannot run, with the
// reason in `why`. apps_launch uses it, so `run x.app` takes a fat package as
// `pkg install` does, without copying the slice out first.
struct FatSliceSrc { AppSource whole; uint32_t base; };
int apps_fat_slice(const AppSource *whole, const char *arch, FatSliceSrc *ctx, AppSource *out,
                   char *why, size_t cap);

// The same, for a package whose read-only half is already in a flash slot.
//
// `blob` is where that half is mapped and `m` the manifest read out of the slot
// beside it — pkg.cpp does the opening, because it is the half that knows about
// slots and filesystems. Nothing is copied: this allocates the writable half and
// nothing else, which for a Phylax D1 is 62 KB against 184. Returns app_main's
// value, or -1.
int apps_launch_pic(const void *blob, const PicManifest *m, int arg, bool quiet);

// ONE ELF PARSE AT A TIME, across every task and both cores.
//
// app_peek, app_load, app_pic_measure and app_pic_install share their windows
// into the file — the section table, the relocation and symbol windows, the page
// buffer — as statics in loader.cpp, on the understanding that only one of them
// is ever in flight. That stopped being true by construction once a command
// could run off the shell task: `bg run x.app`, a scheduled line, or a package's
// detached shell run can load while the shell is in `pkg install`, and the two
// parses then overwrite each other's section table. Every call into those four
// holds this. It is held for the parse only, NEVER while a package runs: a
// package that started a detached `run` and waited for it would never get it.
//
// Recursive, so a caller that already holds it may call another that takes it.
struct LoaderGuard {
    LoaderGuard();
    ~LoaderGuard();
    LoaderGuard(const LoaderGuard &) = delete;
    LoaderGuard &operator=(const LoaderGuard &) = delete;
};

// Register the `apps` (list) and `unload` commands.
// The i-th loaded package (name, bytes held, in use now), for `top`; false past the end.
bool apps_loaded_at(uint32_t i, const char **name, uint32_t *bytes, bool *in_use);
// Bytes held by packages kept after use (the cache), and how many.
uint32_t apps_cache_bytes(uint32_t *count);

void apps_register(void);

#endif  // RPC_APPS_H
