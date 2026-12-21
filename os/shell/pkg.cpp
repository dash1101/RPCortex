#include "pkg.h"
#include "pkgwasm.h"
#include "apps.h"
#include "command.h"
#include "help.h"
#include "out.h"
#include "blackbox.h"
#include "kernel.h"
#include "loader.h"
#include "storage.h"
#include "pkgindex.h"
#include "pkgslot.h"
#include "task.h"
#include "joblist.h"
#include "lock.h"
#include "fatapp.h"
#include "sha256.h"
#include "pkgrepo.h"
#include "logring.h"

// Declared where it is used rather than in apps.h, matching sys.cpp: the pool is
// an implementation detail of apps.cpp and only two callers have any business
// asking for it back.
uint32_t apps_pool_reclaim(void);

// The service list (jobs.cpp). Declared here for the same reason: /etc/services.cfg
// is jobs.cpp's business and this is the only other caller.
void jobs_services_walk(JobWalkFn cb, void *ctx);
int  jobs_service_start(const char *line);

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "sysapps.h"
void sysapps_seed(const char *pkg);                       // sysapps.cpp
void sysapps_note_removed(const char *pkg, bool is_removed);

#define PKG_DIR   "/os/pkg"
#define PKG_INDEX "/os/pkg/index.cfg"
#define IDX_BUF   2048

// Path to a package's installed image: /pkg/<name>.app
static void pkg_path(const char *name, char *out, size_t cap) {
    snprintf(out, cap, "%s/%s.app", PKG_DIR, name);
}

// --- the index: name,version per line --------------------------------------
// Thin filesystem wrappers over the pure pkgindex_* operations (host-tested).

static void index_add(const char *name, const char *version) {
    char *buf = (char *)malloc(IDX_BUF);
    if (!buf) return;
    uint32_t n = storage_read_file(PKG_INDEX, (uint8_t *)buf, IDX_BUF - 1);
    buf[n] = 0;
    uint32_t nn = pkgindex_add(buf, n, IDX_BUF, name, version);
    // ALWAYS written, never "only if the length changed".
    //
    // That guard was correct while pkgindex_add refused to touch a package it
    // already knew, because then an unchanged length really did mean unchanged
    // content. Now it rewrites the version in place — and 0.95.0 to 0.98.0 is
    // the same number of characters, so the buffer changed and the length did
    // not. The device installed 0.98.0, ran 0.98.0, and went on reporting
    // 0.95.0 in `pkg list`, which is the exact bug the rewrite was for.
    //
    // An install has just written a package to flash. One more small write is
    // not worth a cleverer comparison than "did we mean to record something".
    (void)n;
    storage_write_file(PKG_INDEX, (uint8_t *)buf, nn);
    free(buf);
}

static void index_remove(const char *name) {
    char *buf = (char *)malloc(IDX_BUF);
    if (!buf) return;
    uint32_t n = storage_read_file(PKG_INDEX, (uint8_t *)buf, IDX_BUF - 1);
    buf[n] = 0;
    uint32_t nn = pkgindex_remove(buf, n, IDX_BUF, name);
    storage_write_file(PKG_INDEX, (uint8_t *)buf, nn);
    free(buf);
}

// For pkgwasm.cpp, which records WebAssembly apps in the same index.
void pkg_index_add(const char *name, const char *version) { index_add(name, version); }
void pkg_index_remove(const char *name) { index_remove(name); }

static void index_walk(PkgIndexFn cb, void *ctx) {
    char *buf = (char *)malloc(IDX_BUF);
    if (!buf) return;
    uint32_t n = storage_read_file(PKG_INDEX, (uint8_t *)buf, IDX_BUF - 1);
    buf[n] = 0;
    pkgindex_walk(buf, n, cb, ctx);
    free(buf);
}

// --- the flash slots a package can RUN from ----------------------------------
//
// Two ways a package can be installed now, and this half is the new one. A
// position-independent package built for a sandboxed board keeps its read-only
// half — .text, .rodata and its firmware veneers — in a flash slot and executes
// it in place, so only the writable half is resident: 62 KB for a Phylax D1
// instead of 184. Everything else keeps the copy-to-RAM path it always had.
//
// The decision itself is pkg_route (pkgslot.cpp), which is pure and host-tested.
// What is here is the filesystem and chip either side of it.
//
// DEVICE-UNCONFIRMED, all of it, and the list is the list because no host can
// shorten it:
//   * the erase and the program themselves (pkg_erase / pkg_program in
//     storage.cpp). A fake chip proves the ORDER, never the chip.
//   * executing from the slot at all — the CPU fetching a package's
//     instructions out of XIP flash instead of out of SRAM.
//   * unprivileged execute-from-flash. app_enter hands `image` to the memory
//     protection unit as the package's read-only executable region, and with a
//     slot that base is a flash address for the first time. mpu_v8_encode has
//     never been given one. A refusal here is a MemManage on the package's very
//     first instruction, which is why it is worth knowing to look for.
//   * the watchdog margin. A slot install is roughly forty sector erases and
//     six hundred page programs; slot_sink feeds the watchdog on every page,
//     but sixteen seconds against several is a measurement nobody has taken.

#define PKG_SLOTS_MAX 4     // more than any board carries; the table is static

// A slot, read once.
//
// pkgslot_open CRCs the whole body — 150 KB for a Phylax D1 — so asking "which
// slot holds this package" once per installed package during the boot walk would
// pay for that per package. The answer only changes when this file writes a
// slot, and it forgets it there.
struct SlotView {
    bool          probed;
    bool          warned;
    PkgSlotStatus status;
    const void   *base;      // where the slot is mapped, for pkgslot_blob
    PicManifest   m;         // borrowed: its arrays point INTO the mapping
};
static SlotView g_slots[PKG_SLOTS_MAX];

static SlotView *slot_view(uint32_t i) {
    if (i >= storage_pkg_slot_count() || i >= PKG_SLOTS_MAX) return nullptr;
    SlotView *v = &g_slots[i];
    if (v->probed) return v;
    v->probed = true;
    v->base   = storage_pkg_slot_map(i);
    v->status = v->base ? pkgslot_open(v->base, storage_pkg_slot_bytes(), &v->m)
                        : PKGSLOT_EMPTY;
    // SAID OUT LOUD, once per boot. A slot that holds something unreadable is
    // the interesting case: after a firmware update whose ABI moved, every
    // slot-resident package silently reverts to loading from the filesystem and
    // costs three times the RAM it did yesterday. Nothing else would ever
    // mention it.
    if (v->status != PKGSLOT_OK && v->status != PKGSLOT_EMPTY && !v->warned) {
        v->warned = true;
        out_warnp("pkg", "The package slot could not be used: %s.",
                  pkgslot_status_str(v->status));
        out_multi("  Whatever was in it loads from the filesystem instead, into");
        out_multi("  RAM. Installing that package again puts it back in the slot.");
    }
    return v;
}

// Forget what a slot held. Called either side of a write, because between those
// two points the cached answer describes something that is being erased.
static void slot_forget(uint32_t i) {
    if (i < PKG_SLOTS_MAX) { g_slots[i].probed = false; g_slots[i].warned = false; }
}

// Which slot holds `name` right now, or -1.
static int slot_holding(const char *name) {
    for (uint32_t i = 0; i < storage_pkg_slot_count() && i < PKG_SLOTS_MAX; i++) {
        SlotView *v = slot_view(i);
        if (v && v->status == PKGSLOT_OK && !strcmp(v->m.header.name, name))
            return (int)i;
    }
    return -1;
}

// Which slot this install may WRITE, or -1.
//
// A slot is available if it is empty, if it holds something this firmware cannot
// read anyway, or if it already holds this same package — that last one being an
// upgrade in place. A slot holding a DIFFERENT working package is not available,
// and that is deliberate: with one slot per board, taking it would silently
// evict whatever was in it and triple that package's RAM cost. The new package
// takes the copy path instead, which is what it would have done on a board with
// no slots at all.
static int slot_available(const char *name, const char **occupant) {
    if (occupant) *occupant = nullptr;
    for (uint32_t i = 0; i < storage_pkg_slot_count() && i < PKG_SLOTS_MAX; i++) {
        SlotView *v = slot_view(i);
        if (!v) continue;
        if (v->status != PKGSLOT_OK) return (int)i;              // empty or unreadable
        if (!strcmp(v->m.header.name, name)) return (int)i;      // ours already
        if (occupant) *occupant = v->m.header.name;
    }
    return -1;
}

// Erase a slot's header, so it reads as empty. The package that was running from
// it must be gone first — its code IS that flash.
static bool slot_release(uint32_t i) {
    SlotFlash fl; storage_pkg_slot_flash(&fl);
    slot_forget(i);
    bool ok = pkgslot_erase(&fl, storage_pkg_slot_offset(i));
    slot_forget(i);
    return ok;
}

// The sink app_pic_install writes through, with the two things a device needs
// that the format does not: a progress bar, and something that keeps the
// watchdog from concluding the machine has stopped.
//
// A slot install is around forty sector erases and six hundred page programs
// with nothing yielding in between — several seconds against a sixteen second
// watchdog. Staging a firmware image learned this the hard way and the note is
// still on stage_progress in update.cpp: without a hook in the loop the device
// resets in the middle of the copy. Here that would look like an install that
// silently did not take, because the boot fallback would quietly load the old
// copy from the filesystem afterwards.
struct SlotSink {
    PkgSlotWriter *w;
    uint32_t       total;
    bool           quiet;
};

static bool slot_sink(void *ctx, uint32_t off, const void *data, uint32_t len) {
    SlotSink *s = (SlotSink *)ctx;
    task_alive();
    task_watchdog_feed();     // task_alive is a no-op before the scheduler is up
    if (!s->quiet) out_progress("Installing", off, s->total);
    return pkgslot_sink(s->w, off, data, len);
}

// Write `src` into slot `i`. Returns LOAD_OK, or what went wrong.
//
// THE ERASE IS INSIDE HERE, and it is the point of no return: pkgslot_begin
// destroys the slot's magic before a byte of the new package is written, on
// purpose, so an interrupted install can never leave a half-written package that
// still looks loadable. Everything that could have refused this has already
// refused it — see pkg_install_file, which does its checking before calling.
// `*erased` says which side of that line a failure happened on, because the two
// leave the device in different states and telling somebody the wrong one is
// worse than telling them nothing.
static LoadResult slot_write(const AppSource &src, uint32_t i,
                             const PicMeasure &pm, bool quiet, bool *erased) {
    *erased = false;
    SlotFlash fl; storage_pkg_slot_flash(&fl);
    // Static, not on the stack: the writer carries a 256-byte page buffer and
    // this runs on the shell's 8 KB stack. loader.cpp makes the same choice for
    // the same reason. It also means one slot write at a time, which the
    // LoaderGuard held across the whole of this makes true rather than assumed:
    // the erase, the write and the commit, not only app_pic_install.
    LoaderGuard parse;
    static PkgSlotWriter w;
    static PicManifest   m;

    slot_forget(i);
    if (!pkgslot_begin(&w, &fl, storage_pkg_slot_offset(i), storage_pkg_slot_bytes()))
        return LOAD_ERR_READ;
    *erased = true;

    SlotSink sink{&w, pm.body_bound, quiet};
    LoadResult rc = app_pic_install(src, slot_sink, &sink, &m);
    if (rc == LOAD_OK) {
        task_alive();
        task_watchdog_feed();
        if (!pkgslot_commit(&w, &m)) rc = LOAD_ERR_READ;
    }
    app_pic_manifest_free(&m);          // the slot is the copy that matters now
    if (!quiet) out_progress_done();
    slot_forget(i);
    return rc;
}

// --- standing a service aside for an install --------------------------------
//
// `pkg install` refuses while something is executing the package, and it is
// right to: the install relocates over the code that task would return into.
// But a package whose whole job is to run — a screen, a server — is started as
// a SERVICE at boot and is therefore always running, so the everyday upgrade
// path was four commands with a stop and a start hand-written around it. Miss
// the stop and the install refuses; miss the start and the device comes back
// without the thing it exists to do.
//
// So the stop and the start move in here, for the one case where the OS can see
// that they are safe: the package is busy because a service in /etc/services.cfg
// is running it, and that service's command belongs to this package. Anything
// else busy — somebody's foreground command, a `bg` job, another package — is
// refused exactly as before. Being able to name the reason is the whole licence
// for stopping it; without a service entry there is nothing to put back and no
// evidence the person wanted it running at all.
//
// The stop is BLUNT compared with what a package would do itself: it asks the
// task to end, where `novad1 service stop` would also tell the screen to blank.
// That is the package's business and not something the OS can do for it.

#define SVC_HOLD_MAX   2       // more than one service per package is unusual
#define SVC_LINE_MAX   160     // joblist's own line length

// Static, not on the stack. Same reason slot_write's writer is: this runs on
// the shell's 8 KB stack with the loader underneath it, and 320 bytes of line
// buffers is not what that stack should be spending. It also means one install
// at a time, which was already true.
static char     g_held[SVC_HOLD_MAX][SVC_LINE_MAX];
static uint32_t g_held_n;

struct SvcMatch { const void *owner; };

// Does this service line start a command that belongs to `owner`?
//
// The first word is the command; cmd_resolve follows an alias, so `d1 gui --bg`
// finds the same package `novad1 gui --bg` does. The owner token IS the
// package's image, which is what makes the test exact rather than a guess from
// the name.
static void svc_match_cb(void *v, uint32_t, const char *line) {
    SvcMatch *m = (SvcMatch *)v;
    if (g_held_n >= SVC_HOLD_MAX) return;

    char word[32];
    if (!joblist_first_word(line, word, sizeof(word))) return;

    const Command *c = cmd_resolve(word);
    if (!c || c->owner != m->owner) return;

    snprintf(g_held[g_held_n], SVC_LINE_MAX, "%s", line);
    g_held_n++;
}

// Ask every task inside `name` to end, and wait for them to. Returns true once
// nothing is executing the package.
//
// task_kill is COOPERATIVE — a task stops at its next yield point, which is
// where it is by definition not holding a lock or half way through a flash
// write. So this has to wait, and it has to be willing to give up: a package
// that will not stop is a genuinely busy package, and going ahead anyway is
// precisely the thing the refusal exists to prevent.
//
// Six seconds because that is what the preemption alarm allows a task before it
// takes a package call back, so anything that was going to end has by then.
// task_sleep_ms yields, so the watchdog is fed throughout.
#define SVC_STOP_MS    6000
#define SVC_STOP_STEP  50

static bool stop_tasks_in(const char *name) {
    for (uint32_t waited = 0; waited <= SVC_STOP_MS; waited += SVC_STOP_STEP) {
        int pid = apps_busy_pid(name);
        if (pid < 0) return true;
        // Asked again on every pass. One kill request per task, and there may
        // be more than one task inside the package — a screen and its input
        // reader — so this walks them as they come into view.
        if (!task_kill(pid)) {
            // It may simply have finished between the two calls.
            if (apps_busy_pid(name) < 0) return true;
            // Otherwise this is a task that CANNOT be asked to stop: the shell,
            // running somebody's foreground command in the package. Waiting six
            // seconds for an answer already known would be six seconds of
            // nothing, and the install has to be refused either way.
            return false;
        }
        task_sleep_ms(SVC_STOP_STEP);
    }
    return apps_busy_pid(name) < 0;
}

// Stop the services running `name`, if that is why it is busy. False means the
// caller must refuse the install, exactly as it did before this existed.
static bool services_stand_aside(const char *name, bool quiet) {
    g_held_n = 0;
    const void *owner = apps_owner_of(name);
    if (!owner) return false;          // not resident: nothing here to explain it

    SvcMatch m{owner};
    jobs_services_walk(svc_match_cb, &m);
    if (!g_held_n) return false;       // busy, but not because of a service

    if (!quiet) {
        out_infop("pkg", "'%s' is running as a service. Stopping it for the "
                         "install.", name);
        for (uint32_t i = 0; i < g_held_n; i++)
            out_multi("  %s", g_held[i]);
    }

    if (stop_tasks_in(name)) return true;

    // Something in the package would not stop, and going ahead is exactly what
    // the refusal exists to prevent. The held list is deliberately NOT cleared:
    // whatever did stop before this gave up has to be put back, and the hold's
    // destructor is what does that. A failed stop must not cost the device the
    // service it was running.
    out_warnp("pkg", "'%s' is still running and could not be stopped.", name);
    out_multi("  Something other than its service is inside it — a command at a");
    out_multi("  prompt, most likely. The install has not touched anything.");
    return false;
}

// Put back every service this install stood aside. Called however the install
// ended, including the paths that failed.
static void services_resume(bool quiet) {
    for (uint32_t i = 0; i < g_held_n; i++) {
        // The command has to exist again. After a failed install it may not —
        // the old copy could not be reloaded either — and `bg` would report
        // "unknown command" from inside a background task, where nobody is
        // looking. Said here instead.
        char word[32];
        if (!joblist_first_word(g_held[i], word, sizeof(word)) ||
            !cmd_resolve(word)) {
            out_warnp("pkg", "The service '%s' could not be restarted — its "
                             "command is not registered any more.", g_held[i]);
            out_multi("  The install did not leave the package loaded. A reboot");
            out_multi("  starts the services again from /etc/services.cfg.");
            continue;
        }
        if (jobs_service_start(g_held[i]) != 0)
            out_warnp("pkg", "The service '%s' did not start again.", g_held[i]);
        else if (!quiet)
            out_okp("pkg", "Started '%s' again.", g_held[i]);
    }
    g_held_n = 0;
}

// Restart on the way out, whichever way that is.
//
// A destructor rather than a call at each return, because pkg_install_file has
// eight of them and they are not all obvious — the two flash-slot failures, the
// three OOM paths, the copy that could not be made. A service left stopped
// because a new early return forgot about it is a device that comes back
// without its screen, and it would be found by somebody upgrading rather than
// by anybody reading this file.
struct ServiceHold {
    bool quiet;
    ~ServiceHold() { services_resume(quiet); }
};

// --- operations ------------------------------------------------------------

// Put the package file where it belongs, record it, and load it. Shared by both
// paths: they differ in what they did before this and in where the load comes
// from, and in nothing else. `slot` >= 0 means load it out of that slot.
static bool install_finish(const char *file, const char *name, const char *version,
                           bool quiet, bool consume, int slot) {
    char dst[40]; pkg_path(name, dst, sizeof(dst));
    if (strcmp(file, dst) != 0) {
        // Rename when the caller is handing the file over. See pkg.h: a copy
        // wants the package's size free a second time, and the download that
        // produced this file reserved eight kilobytes.
        bool moved = false;
        if (consume) {
            storage_remove(dst);          // rename onto an existing name is not portable
            moved = storage_rename(file, dst);
        }
        if (!moved && !storage_copy(file, dst)) {
            out_err("Could not put the package into %s.", PKG_DIR);
            out_multi("  %lu bytes free. A package needs its own size again to be",
                      (unsigned long)storage_free_bytes());
            out_multi("  copied in; 'sudo pkg remove' something, or 'df' to see where it went.");
            if (slot >= 0) {
                // The slot already has the new package, so the device WILL run
                // it — but the file a reinstall or a boot fallback would read is
                // still the old one. Two versions, and only one of them said so.
                out_multi("  ");
                out_multi("  The flash slot already holds the new %s, so it is what", name);
                out_multi("  runs. The file on the filesystem is still the old one.");
            }
            return false;
        }
    }

    // A COPY-PATH INSTALL MUST NOT LEAVE A SLOT THAT DISAGREES WITH THE FILE.
    //
    // A package can arrive here on the copy path with a slot still holding an
    // OLDER build of itself: it grew past the slot, or a new source file brought
    // in a relocation the slot producer cannot emit, and either way the routing
    // sent it to RAM. The file and the index now say the new version. The slot
    // says the old one — and it is the slot the next boot prefers, so the device
    // would come up running the build that was just replaced, with everything
    // that reports a version insisting otherwise.
    //
    // That is the same silent-revert shape as the two bugs the comments in this
    // file already exist for. AFTER the move, not before: until the file is in
    // place the slot is still the best copy on the device, and a copy that failed
    // for want of room must not also have cost the package that was working.
    //
    // Guarded by apps_busy_pid, because the copy path DROPS apps_unload's answer.
    // Nothing should be inside the old image by now; "should" is not the standard
    // for erasing flash a task might return into.
    if (slot < 0) {
        int stale = slot_holding(name);
        if (stale >= 0) {
            if (apps_busy_pid(name) >= 0) {
                out_warnp("pkg", "'%s' is installed, but the flash slot still holds "
                                 "the old build.", name);
                out_multi("  It is running, so the slot cannot be cleared now. Until");
                out_multi("  it is, a reboot brings the OLD one back. 'sudo pkg install");
                out_multi("  %s' again once nothing is using it.", name);
            } else if (!slot_release((uint32_t)stale)) {
                out_warnp("pkg", "'%s' is installed, but the flash slot holding the "
                                 "old build could not be cleared.", name);
                out_multi("  A reboot would load the old one out of it instead.");
            }
        }
    }

    index_add(name, version);
    if (!quiet) out_okp("pkg", "Installed %s %s", name, version);
    // Load it now so its commands are available without a reboot — and NOT
    // quietly. A package whose commands could not register is the difference
    // between "installed" and "usable", and staying silent about it produced
    // exactly the report this comment exists because of: pkg said Installed,
    // the command did not exist, and nothing anywhere said why.
    int rc;
    if (slot >= 0) {
        SlotView *v = slot_view((uint32_t)slot);
        rc = (v && v->status == PKGSLOT_OK)
                 ? apps_launch_pic(pkgslot_blob(v->base), &v->m, 0, /*quiet*/false)
                 : -1;
    } else {
        rc = apps_launch(dst, 0, /*quiet*/false);
    }
    if (rc < 0) {
        out_warnp("pkg", "'%s' is installed but did not load.", name);
        out_multi("  It will be tried again at the next boot.");
    }
    // Installed by hand, a system package removed on purpose is wanted again.
    sysapps_note_removed(name, false);
    return true;
}

// ONE INSTALL AT A TIME.
//
// An install is not only a parse: it stops and restarts services through one
// held list, rewrites the index, unloads and reloads packages and writes a flash
// slot. LoaderGuard serialises the parse and the slot write; this keeps a second
// install (from `bg`, a scheduled line, or a package's detached shell run) out
// of the rest. A claim rather than a lock, because the install ends by RUNNING
// the package it installed, and a held lock would stop a stalled package from
// being forced off its core. Held against a task: an install whose task has
// gone does not count. Nested calls on the same task are let through, which is
// how the stock updater and `pkg update` install several in a row.
static volatile int g_install_pid;
static uint32_t     g_install_depth;

static bool install_owner_alive(int pid) {
    const TaskInfo *t = task_find(pid);
    return t && t->state != TASK_DONE && t->state != TASK_FREE;
}

struct InstallClaim {
    bool ok = false;
    InstallClaim() {
        int self = task_self();
        if (self <= 0) self = -2;      // before the scheduler: lock.cpp's convention
        lock_hw_enter();
        int owner = g_install_pid;
        lock_hw_exit();
        // The liveness test is outside the spinlock (it reads the task table),
        // and the claim is made again inside it, so two tasks that both saw a
        // dead owner cannot both take it.
        bool stale = owner && owner != self && !install_owner_alive(owner);
        lock_hw_enter();
        if (g_install_pid == 0 || g_install_pid == self ||
            (stale && g_install_pid == owner)) {
            if (g_install_pid != self) g_install_depth = 0;
            g_install_pid = self;
            g_install_depth++;
            ok = true;
        }
        lock_hw_exit();
    }
    ~InstallClaim() {
        if (!ok) return;
        lock_hw_enter();
        if (--g_install_depth == 0) g_install_pid = 0;
        lock_hw_exit();
    }
};

// A FAT PACKAGE (core/fatapp.h): every build of one package in one file. Only
// the slice this board runs best is kept. It is copied out beside the downloads
// (so a crash leaves it to the same sweep), checked against the hash the file
// carries for it, and installed as though it had been given on its own; the
// rest of the file is never written anywhere. Run on a Pico 2 (the armv8m
// slice); choosing armv6m on an RP2040 and the wasm slice on an ESP32-S3 are
// host-tested only (fatapp_test), DEVICE-UNCONFIRMED.
static bool install_fat(const char *file, bool quiet, bool consume) {
    bool dir = false; uint32_t size = 0;
    uint8_t head[FATAPP_HEAD_MAX];
    FatSlice s[FATAPP_MAX];
    int count = -1;
    if (storage_stat(file, &dir, &size) && !dir)
        count = fatapp_parse(head, storage_read_at(file, 0, head, sizeof(head)), size,
                             s, FATAPP_MAX);
    if (count <= 0) { out_err("Not a valid package: a damaged fat package."); return false; }
    int pick = fatapp_pick(s, count, MY_ARCH);
    if (pick < 0) {
        char have[64] = "";
        for (int i = 0; i < count; i++)
            snprintf(have + strlen(have), sizeof(have) - strlen(have), "%s%s", i ? ", " : "",
                     s[i].target);
        out_err("This package has no build for this board (%s): it has %s.", MY_ARCH, have);
        return false;
    }
    const FatSlice &f = s[pick];
    char tmp[48];
    snprintf(tmp, sizeof(tmp), "/os/pkg/.download.%d.slice", task_self());
    void *sink = storage_open_sink(tmp);
    uint8_t *buf = (uint8_t *)malloc(1024);
    bool ok = sink && buf;
    Sha256Ctx c; sha256_init(&c);
    for (uint32_t at = 0; ok && at < f.size; ) {
        uint32_t want = f.size - at < 1024 ? f.size - at : 1024;
        ok = storage_read_at(file, f.offset + at, buf, want) == want &&
             storage_sink_write(sink, buf, want);
        sha256_update(&c, buf, want);
        at += want;
    }
    free(buf);
    if (sink && !storage_close_sink(sink)) ok = false;
    uint8_t dg[SHA256_DIGEST_LEN];
    sha256_final(&c, dg);
    if (ok && memcmp(dg, f.sha256, sizeof(dg)) != 0) {
        out_err("Not a valid package: its %s build does not match its checksum.", f.target);
        ok = false;
    } else if (!ok) {
        out_err("Could not copy the %s build out of %s.", f.target, file);
    }
    if (ok) {
        if (!quiet) out_info("A package for several boards: installing its %s build.", f.target);
        ok = pkg_install_file(tmp, quiet, /*consume*/true);
    }
    storage_remove(tmp);
    if (ok && consume) storage_remove(file);
    return ok;
}

// --- installs that wait for the next start ------------------------------------------
//
// A download that is verified but cannot be loaded beside what is running (wasm 1.1
// needs 72 KB in one piece; a Pico 2 W running Phylax D1 and tailnet has 130 KB free in
// smaller pieces) is kept here and installed at the next start: after the system
// packages, before any package loads or service starts, which is the emptiest the heap
// ever is with the OS up. One file per package, "<name>@<version>".
#define AT_BOOT_DIR "/os/pkgboot"
#define AT_BOOT_MAX 8

struct AtBootScan { const char *name; uint32_t n; char got[AT_BOOT_MAX][48]; uint32_t count; };

static void at_boot_cb(void *c, const char *f, bool is_dir, uint32_t) {
    AtBootScan *a = (AtBootScan *)c;
    if (is_dir || a->count >= AT_BOOT_MAX || strlen(f) >= sizeof(a->got[0])) return;
    if (a->name && (strncmp(f, a->name, a->n) || f[a->n] != '@')) return;
    strcpy(a->got[a->count++], f);
}

static void at_boot_scan(AtBootScan *a, const char *name) {
    a->name = name; a->n = name ? (uint32_t)strlen(name) : 0; a->count = 0;
    storage_walk(AT_BOOT_DIR, at_boot_cb, a);
}

static void at_boot_path(const char *f, char *out, uint32_t cap) {
    snprintf(out, cap, AT_BOOT_DIR "/%s", f);
}

void pkg_at_boot_drop(const char *name) {
    AtBootScan a; at_boot_scan(&a, name);
    char path[64];
    for (uint32_t i = 0; i < a.count; i++) { at_boot_path(a.got[i], path, sizeof(path)); storage_remove(path); }
}

bool pkg_at_boot_queue(const char *file, const char *name, const char *ver) {
    pkg_at_boot_drop(name);                 // a newer download replaces an older wait
    storage_mkdir(AT_BOOT_DIR);
    char path[64];
    snprintf(path, sizeof(path), AT_BOOT_DIR "/%s@%s", name, ver);
    return storage_rename(file, path);
}

void pkg_at_boot_list(void) {
    AtBootScan a; at_boot_scan(&a, nullptr);
    for (uint32_t i = 0; i < a.count; i++) {
        char *at = strchr(a.got[i], '@');
        if (!at || strstr(at, ".try")) continue;
        *at = 0;
        out_multi("  %-16s %-8s at the next restart", a.got[i], at + 1);
    }
}

// main.cpp, after sysapps_boot and before pkg_load_installed (never in a maintenance
// boot). Each file is renamed to ".try" before it is installed and removed after, so
// an install that brings the board down is not tried again at every start: the
// recovery ladder's maintenance boot skips this, and the next normal one finds the
// ".try" and drops it.
void pkg_at_boot_run(void) {
    AtBootScan a; at_boot_scan(&a, nullptr);
    for (uint32_t i = 0; i < a.count; i++) {
        char path[64], tried[72];
        at_boot_path(a.got[i], path, sizeof(path));
        char *at = strchr(a.got[i], '@');
        if (!at || strstr(at, ".try")) {
            storage_remove(path);
            log_addf(LOG_K_WARN, "pkg: dropped %s, which did not finish installing at the last start", a.got[i]);
            continue;
        }
        *at = 0;
        const char *name = a.got[i], *ver = at + 1;
        char have[24];
        if (pkg_installed_version(name, have, sizeof(have)) && repo_version_cmp(have, ver) >= 0) {
            storage_remove(path);            // installed since, by hand: nothing to do
            continue;
        }
        snprintf(tried, sizeof(tried), "%s.try", path);
        if (!storage_rename(path, tried)) { storage_remove(path); continue; }
        if (pkg_install_file(tried, /*quiet*/true, /*consume*/true))
            log_addf(LOG_K_OK, "pkg: installed %s %s at start", name, ver);
        else
            log_addf(LOG_K_WARN, "pkg: %s %s would not install even at start; 'sudo pkg install %s'", name, ver, name);
        storage_remove(tried);
    }
}

static bool g_install_oom;   // the last pkg_install_file failed for memory alone
bool pkg_install_failed_for_memory(void) { return g_install_oom; }

bool pkg_install_file(const char *file, bool quiet, bool consume) {
    g_install_oom = false;
    InstallClaim claim;
    if (!claim.ok) {
        out_errp("pkg", "Another package install is running. Try again when it finishes.");
        return false;
    }

    // THE NAME COMES FROM THE HEADER, NOT FROM A FULL LOAD, and the order below
    // is the whole point of this function.
    //
    // It used to validate first by loading the image, and only then unload the
    // copy that was already running. Upgrading a package therefore needed TWO
    // copies of its image resident at the same moment. A 53 KB image on a device
    // with 96 KB free and 42 KB in its largest block cannot do that, so a device
    // could not install its own update — and the message was "out of memory"
    // from a step nobody expected to allocate.
    //
    // app_peek reads the section table and the header section and allocates a
    // few hundred bytes for section names. That is enough to know what this is
    // and whether it could ever load, which is enough to decide whether to make
    // room for it.
    // A WebAssembly app is not an ELF object and is never loaded by this
    // loader: the wasm package interprets it (pkgwasm.cpp).
    if (pkg_wasm_is(file)) return pkg_wasm_install(file, quiet, consume);
    {
        uint8_t magic[4];
        if (storage_read_at(file, 0, magic, 4) == 4 && fatapp_is(magic, 4))
            return install_fat(file, quiet, consume);
    }

    AppSource src; void *h = nullptr;
    if (!storage_open_source(file, &src, &h)) { out_err("No such file: %s", file); return false; }

    RpcAppHeader hdr;
    LoadResult rc;
    { LoaderGuard parse; rc = app_peek(src, &hdr); }
    // A few hundred bytes, and still short: give back what is idle and try
    // again, as the full load below does. Short of memory is not "not a valid
    // package", which is what it used to say (a Pico W with an SSH session open,
    // reinstalling calc, in the soak).
    for (int k = 0; rc == LOAD_ERR_OOM && k < 8 && apps_make_room_step(); k++) {
        LoaderGuard parse;
        rc = app_peek(src, &hdr);
    }
    if (rc != LOAD_OK) {
        storage_close_source(h);
        g_install_oom = rc == LOAD_ERR_OOM;
        if (rc == LOAD_ERR_OOM)
            out_err("Not enough memory to read the package (%lu KB free, %lu KB in one piece). 'freeup' shows what is holding it.",
                    (unsigned long)(heap_free() / 1024), (unsigned long)(heap_largest() / 1024));
        else if (rc == LOAD_ERR_API_MISMATCH && hdr.magic == RPC_APP_MAGIC) {
            // The header was read, so it can say by how much: the one check a
            // package copied onto the board, rather than fetched, ever gets.
            out_err("'%.*s' is built for package API %u.%u; this firmware has %d.%d.",
                    (int)sizeof(hdr.name), hdr.name, hdr.api_major, hdr.api_minor, RPC_API_MAJOR, RPC_API_MINOR);
            out_multi("  Update the firmware first ('update check' says how on this board), then install it.");
        } else
            out_err("Not a valid package: %s", load_result_str(rc));
        return false;
    }
    char name[24], version[12];
    strncpy(name, hdr.name, sizeof(name) - 1); name[sizeof(name)-1] = 0;
    strncpy(version, hdr.version, sizeof(version) - 1); version[sizeof(version)-1] = 0;

    // Nothing may be executing it. The file on flash is only half of a resident
    // package, and replacing it under a task parked inside the copy in RAM
    // leaves the two permanently disagreeing.
    //
    // A service is the one exception, and it is not a weakening of the rule: it
    // is stopped FIRST, so by the time the install runs nothing is executing the
    // package after all. See services_stand_aside for what qualifies and what
    // still gets refused. The hold puts it back on the way out, however this
    // ends — so it is declared here, before the first return that could happen
    // with a service already stopped.
    ServiceHold hold{quiet};
    // A package cannot replace itself from inside its own command: the task
    // asking IS the one executing it, and the old copy would be freed (or, from
    // the flash slot, erased) under the code it returns into. apps_busy_pid
    // never sees this, because it leaves out the task asking; the use a command
    // holds now refuses the unload below anyway, and this says why in words.
    if (apps_self_is(name)) {
        storage_close_source(h);
        out_errp("pkg", "'%s' cannot replace itself from inside one of its own commands.", name);
        out_multi("  Run 'sudo pkg install %s' at the prompt.", name);
        return false;
    }
    int busy = apps_busy_pid(name);
    if (busy >= 0 && !services_stand_aside(name, quiet)) {
        // Re-read it: the stop may have ended one task and been refused by
        // another, and naming the pid somebody can no longer `kill` is worse
        // than naming none.
        int still = apps_busy_pid(name);
        if (still >= 0) busy = still;
        storage_close_source(h);
        out_errp("pkg", "'%s' is running right now (task %d).", name, busy);
        out_multi("  Let it finish, or stop it with 'kill %d', then try again.", busy);
        return false;
    }

    // --- WHICH PATH, and it is decided here, before anything has been touched.
    //
    // The two are genuinely different: the copy path can put back what it
    // unloaded, because the file it loaded from was never altered. The slot path
    // cannot — pkgslot_begin erases the header first by design, so the resident
    // package is gone before the new one has been proved. That asymmetry is the
    // whole reason the checking happens up here: architecture, ABI, whether the
    // package is position-independent at all, and whether it fits the slot are
    // all answered from the section headers and one relocation scan, and every
    // one of those refusals costs nothing. The download's sha256 already proved
    // the bytes; what is left after this is the flash itself.
    PicMeasure  pm{};
    PkgRouteIn  ri{};
    int         slot = -1;
    const char *occupant = nullptr;
    if (storage_pkg_slot_count()) {
        LoadResult mrc;
        { LoaderGuard parse; mrc = app_pic_measure(src, &pm); }
        if (mrc == LOAD_OK) {
            slot          = slot_available(name, &occupant);
            ri.pic        = pm.pic;
            ri.svc        = loader_veneer_mode() == LOADER_VENEER_SVC;
            ri.slot_free  = slot >= 0;
            ri.slot_bytes = storage_pkg_slot_bytes();
            ri.need_bytes = pm.body_bound;
        }
        // A measure that fails is not an error here. app_load is about to read
        // the same file on the copy path and will refuse it with a message that
        // names the actual problem, which is a better one than this could give.
    }
    const PkgRoute route = pkg_route(ri);

    // Both reasons a package that WANTED the slot did not get it, said before
    // the copy path runs rather than after it fails. Either one ends in a
    // 184 KB allocation on a device whose largest free block is 89, and "out of
    // memory" on its own sends people looking in entirely the wrong place.
    if (ri.pic && ri.svc && ri.slot_bytes) {
        if (route == PKG_ROUTE_TOO_BIG) {
            out_warnp("pkg", "'%s' is too big for the flash slot: %lu bytes "
                             "against %lu.", name,
                      (unsigned long)pm.body_bound,
                      (unsigned long)pkgslot_body_capacity(ri.slot_bytes));
            out_multi("  Loading it into RAM instead, which needs %lu bytes in one",
                      (unsigned long)(pm.ro_bound + pm.ram_size));
            out_multi("  piece rather than %lu.", (unsigned long)pm.ram_size);
        } else if (route == PKG_ROUTE_COPY && occupant) {
            out_warnp("pkg", "The flash slot holds '%s', so '%s' loads into RAM.",
                      occupant, name);
            out_multi("  There is one slot. 'sudo pkg remove %s' frees it if that is", occupant);
            out_multi("  the package you would rather have out of RAM.");
        }
    }

    if (route == PKG_ROUTE_SLOT) {
        // NOTHING MAY BE EXECUTING WHAT IS ABOUT TO BE ERASED.
        //
        // apps_unload already makes the only test worth making — a task parked
        // inside the package's image — and the reason its answer is READ here
        // rather than dropped is that this path erases the code that task would
        // return into. On the copy path a refused unload costs an upgrade; on
        // this one it would be flash going away underneath a running task.
        if (apps_resident(name) && !apps_unload(name)) {
            out_errp("pkg", "'%s' is running right now.", name);
            out_multi("  Its code is IN the slot this would erase. Let it finish,");
            out_multi("  or 'kill' the task, then try again.");
            storage_close_source(h);
            return false;
        }
        // The pool, for the same reason the copy path asks for it: an install is
        // the largest thing this device does, even at a tenth of the old cost.
        apps_pool_reclaim();

        bool erased = false;
        LoadResult src_rc = slot_write(src, (uint32_t)slot, pm, quiet, &erased);
        storage_close_source(h);
        if (src_rc != LOAD_OK) {
            out_errp("pkg", "'%s' could not be written to the flash slot: %s",
                     name, load_result_str(src_rc));
            // NO SILENT STATE, AND NO WRONG ONE EITHER. Failing before the erase
            // and failing after it leave the device in different places, and the
            // difference is the whole of what somebody needs to know.
            if (!erased) {
                out_multi("  Nothing was erased — the slot still holds whatever it");
                out_multi("  held, and the package is unchanged. A flash write that");
                out_multi("  is refused outright is usually the other core: see");
                out_multi("  flash_safe_execute in the log.");
            } else {
                out_multi("  The slot is erased before the new package is written, so");
                out_multi("  a half-written one can never be run — it is empty now.");
                out_multi("  Nothing on the filesystem changed: whatever was installed");
                out_multi("  before is still there, and a reboot loads it into RAM.");
                out_multi("  'sudo pkg install %s' tries the slot again.", name);
            }
            return false;
        }
        return install_finish(file, name, version, quiet, consume, slot);
    }

    // Room first, THEN validate. The old copy goes now; its file is untouched,
    // so if what follows fails there is something to put back.
    bool was_resident = apps_resident(name);
    apps_unload(name);

    // AND ASK FOR THE SANDBOX POOL BACK, which is where the memory actually is.
    //
    // A task that finishes normally keeps its slot so its exit status can be
    // read, and with the slot it keeps its sandbox entry — about 23 KB of stack
    // and arena. Nothing releases that automatically: the only reclaimer runs
    // when all twelve TASK SLOTS are full, and the pool it protects is exhausted
    // at FOUR. So four background runs leave the pool empty with eight slots
    // still free, the reclaimer stays dormant because by its own measure nothing
    // is scarce, and 69 KB sits held by tasks that finished minutes ago.
    //
    // apps_pool_reclaim already frees exactly that state — claimed, not lent —
    // and was wired to `freeup` and to the allocator's own retry, but not to
    // here. Loading an image is the largest single allocation this device ever
    // makes, so it is precisely where the memory should be asked for.
    //
    // This does not remove the need for a reaper. It means an install stops
    // failing for want of memory that is sitting there unowned.
    apps_pool_reclaim();

    LoadedApp probe;
    { LoaderGuard parse; rc = app_load(src, &probe); }
    storage_close_source(h);
    if (rc != LOAD_OK) {
        out_err("Not a valid package: %s%s%s", load_result_str(rc),
            probe.detail[0] ? " - " : "", probe.detail);
        g_install_oom = rc == LOAD_ERR_OOM;
        // Quiet is a download installing: it keeps the file for the next start
        // (pkg_at_boot_queue) and says so, which beats a recipe to do it by hand.
        if (rc == LOAD_ERR_OOM && !quiet) {
            out_multi("  %lu bytes free. The image needs its size in ONE piece,",
                      (unsigned long)heap_free());
            out_multi("  so the total is not the number that decides it —");
            out_multi("  'meminfo' shows the largest block, which is.");
            out_multi("  ");
            // The specific shape this takes, said out loud, because working it
            // out from "largest block" takes longer than it should.
            //
            // Upgrading a package that GREW is the hard case: the copy being
            // replaced is unloaded first, but the hole it leaves is its own old
            // size, and the new image does not fit in it. Everything else on
            // the heap is still where it was, so the total climbs and the
            // largest block does not.
            //
            // Starting from a boot with the package not loaded at all gives one
            // large region instead of two medium ones, and that is the whole
            // difference between this failing and succeeding.
            out_multi("  An upgrade to a LARGER package is the hard case: the old");
            out_multi("  copy's space is its own old size, and the new one does");
            out_multi("  not fit in it. What works:");
            // "service clear" is the OS command, spelled out because in this
            // context — a failing `pkg install novad1` — it reads as a novad1
            // subcommand, and `novad1 service` has only start, stop, restart
            // and status. Somebody following this literally gets "unknown".
            out_multi("    service clear      the OS command, at the prompt, so");
            out_multi("                       nothing loads it at boot");
            out_multi("    reboot");
            out_multi("    pkg install %s", name);
            out_multi("    phylaxd1 setup     to put the service back (Phylax D1)");
        }
        // Put back what was working. The file was never touched, so this is a
        // genuine restore rather than a hope — and a failed upgrade leaving the
        // device without the package it had is a far worse outcome than the
        // upgrade not happening.
        if (was_resident) {
            char back[40]; pkg_path(name, back, sizeof(back));
            if (apps_launch(back, 0, /*quiet*/true) >= 0) {
                out_multi("  '%s' is still installed and has been reloaded.", name);
            } else {
                // SAID OUT LOUD. The reload fails for the same reason the
                // install did — there is no room — and this branch used to be
                // silent, which left a device whose commands had just vanished
                // with nothing on screen explaining it or saying they come
                // back. The file was never touched, so this is a message
                // rather than a recovery.
                out_multi("  '%s' could not be reloaded — the same memory it "
                          "needed to install.", name);
                out_multi("  The installed copy on flash is untouched. A reboot "
                          "brings its commands back.");
            }
        }
        return false;
    }
    app_unload(&probe);      // validated; the live copy is loaded below

    return install_finish(file, name, version, quiet, consume, /*slot*/-1);
}

static bool pkg_remove(const char *name) {
    pkg_at_boot_drop(name);          // removed is removed: it does not come back at the next start
    if (pkg_wasm_installed(name)) return pkg_wasm_remove(name);
    char path[40]; pkg_path(name, path, sizeof(path));
    bool known = storage_stat(path, nullptr, nullptr);
    int busy = apps_busy_pid(name);
    if (busy >= 0) {
        out_errp("pkg", "'%s' is running right now (task %d).", name, busy);
        out_multi("  Removing it would free code that task is about to return");
        out_multi("  into. Let it finish, or stop it with 'kill %d'.", busy);
        return false;
    }
    // Stop it and free it if resident. The answer is read, not dropped: a false
    // here means a task is inside the package's code, and the slot erase below
    // would take that code away from underneath it. apps_busy_pid answered above
    // so this should not happen — but "should not" and "cannot" are different,
    // and the difference is a slot erase.
    if (apps_resident(name) && !apps_unload(name)) {
        out_errp("pkg", "'%s' is in use (a task it started is still running).", name);
        return false;
    }
    // Typing one of its commands must not try to load what is no longer here.
    apps_demand_forget(name);
    // The slot too, if it holds this package. Leaving it would keep flash
    // describing something that is no longer installed, and — because there is
    // one slot — would stop the next package from ever using it.
    int slot = slot_holding(name);
    if (slot >= 0 && !slot_release((uint32_t)slot))
        out_warnp("pkg", "'%s' was removed, but its flash slot could not be "
                         "cleared.", name);
    storage_remove(path);
    index_remove(name);
    if (!known) { out_err("Not installed: %s", name); return false; }
    out_okp("pkg", "Removed %s", name);
    // A system package removed on purpose stays removed: nothing at boot or in
    // `update system install` puts it back until it is asked for by name.
    if (sysapps_is_pkg(name)) {
        sysapps_note_removed(name, true);
        out_multi("  It is part of the OS; 'sudo features add %s' puts it back.", name);
    }
    return true;
}

static void list_cb(void *, const char *name, const char *version) {
    out_multi("  %s%-16s%s %-8s%s", C_CYAN, name, C_RESET, version,
              pkg_wasm_installed(name) ? " WebAssembly" : sysapps_is_pkg(name) ? " (system)" : "");
}
static void pkg_list(void) {
    out_info("Installed packages:");
    index_walk(list_cb, nullptr);
    pkg_at_boot_list();
}

// --- the machine-readable form ----------------------------------------------
//
// For a browser, not for a person. The package page on the site connects over
// Web Serial, and parsing the coloured, aligned list above would mean parsing
// escape sequences and column widths — both of which are free to change.
//
// The shape is v1's, deliberately, so ONE page reads both operating systems:
//
//     PKGS_BEGIN
//     OS:v2.0.0:pico2_w
//     PKG:httpd:2.1
//     PKGS_END
//
// The OS line is the only addition. v1 does not emit one, so its absence is how
// a page knows it is talking to v1 and should offer v1's catalogue — no version
// selector to get wrong, and no guessing from a banner that is free to change.
//
// out_multi, which is the plain line printer: no prefix, no colour, no
// indentation. Anything decorative here is something a parser has to be taught
// to ignore. It also travels the data channel, so `_pkgs > file` works.
static void manifest_cb(void *, const char *name, const char *version) {
    out_multi("PKG:%s:%s", name, version);
}

static int cmd_pkgs_manifest(int, char **) {
    out_multi("PKGS_BEGIN");
    out_multi("OS:%s:%s", RPC_OS_VERSION, PICO_BOARD);
    index_walk(manifest_cb, nullptr);
    out_multi("PKGS_END");
    return 0;
}

// --- boot loading + command ------------------------------------------------

bool pkg_is_disabled(const char *name);    // diag.cpp

static void load_cb(void *ctx, const char *name, const char *) {
    bool boot = ctx != nullptr;          // pkg_load_installed's walk, not a command's load
    // A package that crashes at boot can be switched off without removing it,
    // so the device comes up and the package is still there to look at. The
    // check is here rather than in the index so the record of what is installed
    // stays separate from the decision to load it.
    bb_note_phase("pkg: checking it may load");
    if (pkg_is_disabled(name)) {
        out_warnp("pkg", "'%s' is disabled and was not loaded.", name);
        return;
    }
    // ALREADY LOADED IS NOT A REASON TO LOAD IT AGAIN. pkg_install_file loads
    // what it installs, so anything the stock updater placed a moment ago is
    // resident before this walk reaches it. Loading a second copy cannot
    // register the commands the first already owns, and the failure reads as
    // the package being broken rather than as this having asked twice.
    if (apps_resident(name)) return;
    // A WebAssembly app is run by the wasm package, which registers its command.
    if (pkg_wasm_installed(name)) return;
    // At boot, a system package's commands come from the firmware's own table:
    // noted from there, and the package loaded when one is typed (core/sysapps.h).
    // Only at boot: the load for a typed command comes through here too, and has
    // to load it.
    if (boot && sysapps_is_pkg(name)) { sysapps_seed(name); return; }

    char path[40]; pkg_path(name, path, sizeof(path));

    // THE SLOT FIRST, AND THE FILE AS A FALLBACK, which is what makes a torn or
    // failed install heal itself rather than leaving a device without its
    // package.
    //
    // A slot that is empty, from another firmware's format, or fails its CRC is
    // simply not offered here — slot_holding asks pkgslot_open, which answers no
    // to all three. The .app is still on the filesystem in every one of those
    // cases, so the ordinary copy-to-RAM load takes over, and boot is exactly
    // when it can: the heap has one large contiguous block at this point, which
    // is the difference between a 184 KB image fitting and not. Mid-session the
    // same load would fail.
    bb_note_phase("pkg: looking in the flash slot");
    int slot = slot_holding(name);
    SlotView *v = slot >= 0 ? slot_view((uint32_t)slot) : nullptr;
    if (v && v->status == PKGSLOT_OK) {
        if (apps_launch_pic(pkgslot_blob(v->base), &v->m, 0, /*quiet*/true) >= 0)
            return;
        // Refused for want of a sandbox, and already said so: the file would be
        // refused the same way, after asking again.
        if (apps_load_refused()) return;
        // It was there and it would not load. Not silent: the package is about to
        // cost three times the RAM it was supposed to, and this is the only line
        // that would ever say why.
        out_warnp("pkg", "'%s' is in the flash slot but did not load from it.", name);
        out_multi("  Loading the copy on the filesystem into RAM instead.");
    }
    bb_note_phase("pkg: loading the file");
    apps_launch(path, 0, /*quiet*/true);
}

void pkg_load_installed(void) {
    apps_boot_loading(true);       // nobody is asked anything while booting
    static const bool at_boot = true;
    index_walk(load_cb, (void *)&at_boot);
    apps_boot_loading(false);
#if RPC_WASM_BUILTIN
    wasm_builtin_load();     // the runtime in the firmware registers the apps' commands
#endif
}

// One installed package, the way boot loads it (the flash slot, else the file).
// For apps_demand_load. True when it is resident afterwards.
bool pkg_load_one(const char *name) {
    load_cb(nullptr, name, nullptr);
    return apps_resident(name);
}

struct VerLookup { const char *want; char *out; unsigned cap; bool hit; };

static void ver_cb(void *ctx, const char *name, const char *version) {
    VerLookup *v = (VerLookup *)ctx;
    if (v->hit) return;
    // Case-insensitive: the index says "RPCMark" and people type "rpcmark".
    const char *a = name, *b = v->want;
    while (*a && *b) {
        char la = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char lb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (la != lb) return;
        a++; b++;
    }
    if (*a || *b) return;
    snprintf(v->out, v->cap, "%s", version);
    v->hit = true;
}

bool pkg_installed_version(const char *name, char *out, unsigned cap) {
    char *buf = (char *)malloc(IDX_BUF);
    if (!buf) return false;
    uint32_t n = storage_read_file(PKG_INDEX, (uint8_t *)buf, IDX_BUF - 1);
    buf[n] = 0;
    VerLookup v{name, out, cap, false};
    pkgindex_walk(buf, n, ver_cb, &v);
    free(buf);
    return v.hit;
}

void pkg_init(void) { storage_mkdir(PKG_DIR); }   // no-op if it already exists

// --- for `driver` (driver.cpp): which installed packages are what ----------------

struct EachCtx { PkgEachFn cb; void *ctx; };
static void each_cb(void *ctx, const char *name, const char *version) {
    EachCtx *e = (EachCtx *)ctx;
    e->cb(e->ctx, name, version);
}

void pkg_each_installed(PkgEachFn cb, void *ctx) {
    char *buf = (char *)malloc(IDX_BUF);
    if (!buf) return;
    uint32_t n = storage_read_file(PKG_INDEX, (uint8_t *)buf, IDX_BUF - 1);
    buf[n] = 0;
    EachCtx e{cb, ctx};
    pkgindex_walk(buf, n, each_cb, &e);
    free(buf);
}

bool pkg_peek_header(const char *name, RpcAppHeader *out) {
    char path[40]; pkg_path(name, path, sizeof(path));
    AppSource src; void *h = nullptr;
    if (!storage_open_source(path, &src, &h)) return false;
    LoadResult rc;
    { LoaderGuard parse; rc = app_peek(src, out); }
    storage_close_source(h);
    return rc == LOAD_OK;
}

bool pkg_uninstall(const char *name) { return pkg_remove(name); }

bool pkg_holds_slot(const char *name) { return name && slot_holding(name) >= 0; }

// DEVICE-UNCONFIRMED: host-tested only through pkg_replace_order; the move from
// novad1 to phylaxd1 has not run on a board.
bool pkg_install_in_place_of(const char *file, const char *old, bool quiet) {
    g_install_oom = false;
    g_held_n = 0;
    // Its screen service, normally. Stood aside exactly as an upgrade of the
    // package itself would stand it aside; anything else inside it is a reason
    // to change nothing.
    if (apps_busy_pid(old) >= 0 && !services_stand_aside(old, quiet)) {
        services_resume(quiet);
        out_errp("pkg", "'%s' is in use and was left as it is.", old);
        return false;
    }
    if (!pkg_remove(old)) {
        services_resume(quiet);
        return false;
    }
    bool ok = pkg_install_file(file, quiet, /*consume*/true);
    // The install's own hold has normally started them already (and emptied the
    // list); this is for the paths that return before it is declared.
    services_resume(quiet);
    return ok;
}

#include "drvpause.h"
int pkg_repo_command(int argc, char **argv);   // pkgrepo.cpp

static int cmd_pkg(int argc, char **argv) {
    // A download here may stop a running driver for its memory (drvpause.h); the
    // driver starts again when the command returns.
    DriverPauseScope pause;
    if (argc >= 2) {
        // The repo half first: it owns install (by name), update, search, info
        // and upgrade, and returns -1 for anything it does not handle.
        int rc = pkg_repo_command(argc, argv);
        if (rc >= 0) return rc;
    }
    if (argc >= 3 && !strcmp(argv[1], "remove")) return pkg_remove(argv[2]) ? 0 : 1;
    if (argc >= 2 && !strcmp(argv[1], "list"))   { pkg_list(); return 0; }
    // help.cpp holds the forms. `stock` is among them though it is its own
    // command: `pkg stock` is what anyone looking for it types first.
    help_usage("pkg");
    return 1;
}

void pkg_register(void) {
    // Which subcommands need sudo is FORMS_PKG in core/perms.cpp: everything
    // but the ones that only look. A new subcommand that changes anything
    // needs nothing done there; one that only reads goes on its list.
    static const Command c{"pkg", "install/remove/list packages", cmd_pkg, nullptr, LEVEL_ADMIN,
                           FORMS_PKG};
    cmd_register(&c);
    // Underscored, and with no help text, because it is not for a person. It
    // reads nothing and changes nothing, so it needs no privilege.
    static const Command m{"_pkgs", "", cmd_pkgs_manifest, nullptr};
    cmd_register(&m);
}
