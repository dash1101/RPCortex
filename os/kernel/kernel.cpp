#include "kernel.h"
#include "storage.h"
#include "persist.h"
#include "registry.h"
#include "users.h"
#include "out.h"
#include "logring.h"
#include "hardware/watchdog.h"
#include "task.h"
#include "blackbox.h"
#include "lock.h"
#include "../shell/rollback.h"
#include "registry.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <malloc.h>
#include "pico/stdlib.h"
#include "pico/aon_timer.h"
#include <time.h>
#include <string.h>

extern "C" {
extern char __StackLimit;
extern char __bss_end__;
}

// Boot messages go through the same tagged, coloured output every other part of
// the OS uses, with a [POST] prefix — which is what v1's power-on self test
// looked like, and most of why a boot felt like something happening rather than
// a wall of grey text scrolling past.
void klog(LogLevel level, const char *fmt, ...) {
    char msg[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    switch (level) {
        case LOG_WARN:  out_warnp("POST", "%s", msg); break;
        case LOG_ERROR: out_errp ("POST", "%s", msg); break;
        default:
            out_okp("POST", "%s", msg);
            // out_ok is not logged (routine success would flood the ring), but
            // the boot narrative IS worth keeping — it is the context for
            // whatever went wrong afterwards.
            log_addf(LOG_K_BOOT, "%s", msg);
            break;
    }
}

// Progress rather than result — v1 drew the distinction, and it is what makes a
// boot readable: [:] is "doing", [@] is "done".
static void kstep(const char *fmt, ...) {
    char msg[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    // Into the black box too: a boot that hangs writes nothing else, and this is
    // what the next boot reports as where the last one stopped.
    bb_note_phase(msg);
    out_infop("POST", "%s", msg);
}

#if defined(ESP_PLATFORM)
// ESP-IDF's heap is several regions (the chip's own RAM in pieces, and the
// PSRAM), not one arena between the end of bss and the stack. malloc draws on
// all of them, so all of them are counted.
#include "esp_heap_caps.h"
uint32_t heap_total(void) { return (uint32_t)heap_caps_get_total_size(MALLOC_CAP_8BIT); }
uint32_t heap_free(void)  { return (uint32_t)heap_caps_get_free_size(MALLOC_CAP_8BIT); }
#elif defined(RPC_HEAP_NEWLIB)
// newlib's own allocator (cmake -DRPC_HEAP_NEWLIB=ON), kept for comparing
// against heap_rp2.cpp on the same image.
uint32_t heap_total(void) {
    return (uint32_t)(&__StackLimit - &__bss_end__);
}

uint32_t heap_free(void) {
    struct mallinfo mi = mallinfo();
    return heap_total() - (uint32_t)mi.uordblks;
}
#endif
// Otherwise heap_rp2.cpp has heap_total, heap_free and the rest.

#if defined(ESP_PLATFORM) || defined(RPC_HEAP_NEWLIB)
// An allocator that cannot say how big its largest free block is: ask it,
// halving, to the kilobyte. Free bytes do not predict whether the next
// allocation succeeds; this does.
uint32_t heap_largest(void) {
    uint32_t lo = 0, hi = heap_free(), best = 0;
    while (lo <= hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (mid == 0) break;
        void *p = malloc(mid);
        if (p) { free(p); best = mid; lo = mid + 1024; }
        else   { if (mid < 1024) break; hi = mid - 1024; }
    }
#ifdef RPC_HEAPTRACE
    heap_trace_mark(heap_free(), best, 0);  // every question about it is a point to check
#endif
    return best;
}

bool heap_info(HeapInfo *) { return false; }
const char *heap_check(void) { return nullptr; }

// Movable blocks that never move: a handle is an index into a small table.
#define MH_N 24
static void *g_mh[MH_N];
static RpcLock g_mh_lock;
int heap_mh_alloc(uint32_t n) {
    void *p = malloc(n);
    if (!p) return 0;
    LockGuard held(&g_mh_lock);
    for (int i = 0; i < MH_N; i++) if (!g_mh[i]) { g_mh[i] = p; return i + 1; }
    free(p);
    return 0;
}
void *heap_mh_lock(int id) { return (id >= 1 && id <= MH_N) ? g_mh[id - 1] : nullptr; }
void  heap_mh_unlock(int) {}
void  heap_mh_free(int id) {
    if (id < 1 || id > MH_N) return;
    void *p;
    { LockGuard held(&g_mh_lock); p = g_mh[id - 1]; g_mh[id - 1] = nullptr; }
    free(p);
}
uint32_t heap_compact_step(void) { return 0; }
// Nothing pages here: every block stays where it is.
int   heap_mh_alloc_flags(uint32_t n, uint8_t) { return heap_mh_alloc(n); }
void  heap_mh_set_flags(int, uint8_t) {}
int   heap_mh_state(int id) { return heap_mh_lock(id) ? HEAP_MH_RESIDENT : -1; }
uint32_t heap_mh_discard_idle(uint32_t) { return 0; }
Pager *heap_pager(void) { return nullptr; }
#endif

// WHERE THE BOOT-STRIKE COUNT LIVES, and why it is not scratch[4].
//
// scratch[4] is the obvious register and it is wrong, twice over. The SDK's
// watchdog_enable() writes its own marker there unconditionally, and
// task_watchdog_start() runs BEFORE kboot() reads the count — so the count
// read back as the SDK's constant on every boot, was never recognised, and
// started again from one. watchdog_reboot() with no address clears the same
// register, which is why `failboot` could not set it either. The ladder below
// compiled, passed its host tests and could not be reached on a board.
//
// scratch[6] belongs to the bootrom only when scratch[4] holds the
// reboot-to-address magic, which nothing here ever sets. No SDK call that this
// OS makes writes it, and it survives a watchdog reset like the others.
#define STRIKES (watchdog_hw->scratch[6])

// Called once the shell is running. Until then every boot counts as a failure,
// which is what makes the three-strikes rebuild safe.
void kboot_succeeded(void) { STRIKES = 0; }

// Same register, different meaning, and worth its own name. A rollback resets
// the count deliberately: the restored firmware has not failed anything, and
// letting it inherit a counter already at three would have it rebuild the
// filesystem on the first boot after being brought in to help.
void kboot_clear_strikes(void) { STRIKES = 0; }

// For proving the recovery ladder works without breaking a device to do it.
// Sets the count to one short of the threshold, so the next boot is the one
// that triggers.
void kboot_force_strikes(uint32_t n) {
    STRIKES = 0x52504300u | (n & 0xFFu);
}

// --- a restart that was asked for -------------------------------------------
//
// EVERY deliberate restart here goes through watchdog_reboot, because that is
// how a Cortex-M reboots itself on this part. So the hardware records "the
// watchdog did it" for `reboot`, `safeboot`, `factoryreset` and a firmware
// update alike — and the next boot announced that something had stopped
// responding, on a device that had done exactly what it was told.
//
// A scratch register survives the reset, which is the whole trick. Set on the
// way out, read and cleared on the way in. Deliberately NOT the same one the
// boot-strike counter uses: that one is cleared when the shell comes up, and a
// flag that outlives its own reason is worse than no flag.
#define REBOOT_MAGIC 0x52504352u        // 'RPCR'

void kboot_expect_reboot(void) { watchdog_hw->scratch[5] = REBOOT_MAGIC; }

// Set by the recovery ladder when repeated failures make it worth starting with
// nothing loaded. Not a registry setting on purpose: it applies to THIS boot
// only, and a flag written to flash could outlive the reason for it.
static bool g_forced_maintenance = false;
bool kboot_maintenance(void) { return g_forced_maintenance; }

static bool asked_for_it(void) {
    bool yes = watchdog_hw->scratch[5] == REBOOT_MAGIC;
    watchdog_hw->scratch[5] = 0;        // once, so the boot after it is honest
    return yes;
}

// Remember the wall-clock time, so a cold boot can come up near it rather than
// at the default. EVENT-DRIVEN — called when the clock is set, synced, or the
// device is cleanly rebooted — so there is no periodic flash write and no wear
// worth the name. Only saves a time it trusts (Clock_Set), so an approximate
// restored time is never re-saved as the truth.
void clock_persist(void) {
    if (!aon_timer_is_running()) return;
    if (strcmp(reg_get("System.Clock_Set", "false"), "true") != 0) return;
    struct tm t;
    if (!aon_timer_get_time_calendar(&t)) return;
    char s[24];
    snprintf(s, sizeof(s), "%04d-%02d-%02d %02d:%02d:%02d",
             t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
    reg_set("System.Clock_Last", s);
    persist_save_registry();    // flush now — a reboot will not get another chance
}

// Did the boot ROM restart the chip (a flash, BOOTSEL), rather than this OS or a
// hang? Read once, at the very top of main, before anything clears the registers
// it reads; cached after that. See kboot for what each chip leaves behind.
bool kboot_rom_restarted(void) {
    static int cached = -1;
    if (cached < 0) {
        const uint32_t s5 = watchdog_hw->scratch[5], s7 = watchdog_hw->scratch[7];
        bool yes = s7 == 0xb007c0d3u;
#if PICO_RP2040
        if (s7 != 0 && s7 < 0x4000u && s5 == (s7 ^ (0u - 0xb007c0d3u))) yes = true;
#endif
        cached = yes ? 1 : 0;
    }
    return cached == 1;
}

bool kboot(void) {
    // stdio + USB are already up (main brought them up so boot messages are
    // visible). Here: mount storage, and report the machine.
    // Why the device restarted. The single most useful line after a failure,
    // and it is free: the watchdog hardware remembers whether it was the one
    // that did it.
    //
    // A FLASH IS NOT A HANG. On RP2350 the boot ROM restarts the chip through
    // the watchdog too: entering BOOTSEL is a 10 ms watchdog countdown
    // (rom_reboot), and so is starting the firmware again after picotool or a
    // UF2 drop. Those set the same TIMER reason a hang does, so every fresh
    // flash used to open with "something stopped responding".
    //
    // What the ROM's reboot leaves behind is its magic, 0xb007c0d3, in
    // scratch[7], a register this OS never writes otherwise (the SDK only does
    // for a reboot to an address, which nothing here asks for). So it is
    // cleared at every boot, and finding the magic there next time means the
    // ROM restarted the chip since this OS last ran. Measured on a Pico 2 W:
    // after a flash scratch[7] holds the magic; after `reboot` and `sreboot`
    // it holds the 0 the previous boot left. `sreboot` still warns, which is
    // what it is for.
    //
    // The RP2040 ROM leaves a different mark, measured on a Pico and a Pico W
    // (2026-12-03): it restarts through the SDK's reboot-to-address layout, so
    // after a flash scratch[7] holds the ROM address it came back from (0x1b89),
    // scratch[5] that address XOR -0xb007c0d3 (0x4ff824a4), scratch[6] the stack
    // top, and scratch[4], the magic itself, is already cleared by the ROM that
    // consumed it. After `reboot` and `sreboot` scratch[7] is 0. Without this
    // check every flash of an RP2040 opened with "something stopped responding"
    // and saved a crash report naming the usb task, which is where the 1200-baud
    // request to enter BOOTSEL arrives. Read before asked_for_it clears scratch[5].
    const bool rom_did_it = kboot_rom_restarted();
    watchdog_hw->scratch[7] = 0;
    if (watchdog_caused_reboot() && !asked_for_it()) {
#if defined(ESP_PLATFORM)
        // On the ESP32 a crash restarts the chip through ESP-IDF's panic handler,
        // not the watchdog, and its reset reason says so (platform_esp32.cpp):
        // a crash is not a hang, and the two lead to different places.
        char what[160], bt[100];
        if (!rom_did_it && rpc_panic_describe(what, sizeof(what), bt, sizeof(bt))) {
            klog(LOG_WARN, "Last restart was a CRASH: %s.", what);
            if (bt[0]) klog(LOG_WARN, "Backtrace: %s", bt);
            klog(LOG_WARN, "'logdump' has what was happening before it.");
        } else
#endif
        if (rom_did_it) {
            klog(LOG_INFO, "Restarted by the boot ROM, as after flashing new firmware.");
        } else {
            klog(LOG_WARN, "Last restart was the WATCHDOG - something stopped responding.");
            klog(LOG_WARN, "'logdump' has what was happening before it.");
        }
    }

    task_watchdog_feed();
    kstep("Checking the machine...");
    klog(LOG_INFO, "%s  %u KB RAM, %u KB free", PICO_BOARD,
         heap_total() / 1024, heap_free() / 1024);

    // The filesystem starts at a fixed offset. If the firmware has grown past
    // it, mounting would read the tail of the firmware as a filesystem and
    // writing would destroy the firmware. Refuse, loudly, rather than either.
    if (storage_firmware_bytes() >= storage_reserve_bytes()) {
        klog(LOG_ERROR, "Firmware is %u KB but only %u KB is reserved for it.",
             storage_firmware_bytes() / 1024, storage_reserve_bytes() / 1024);
        klog(LOG_ERROR, "The filesystem would overlap the firmware. Not mounting.");
        return false;
    }

    // --- the last resort ----------------------------------------------------
    //
    // A boot counter in a watchdog scratch register, which survives a reset. It
    // goes up here and is cleared once the shell is actually running, so it only
    // grows when boots are FAILING. Three failures means the filesystem is what
    // is stopping the device, and reformatting is the only move left that does
    // not need a second computer and a nuke image.
    //
    // Losing the files is bad. Needing another machine to make the device boot
    // at all is worse, and that is the situation this exists to end.
    const uint32_t BOOT_MAGIC = 0x52504300u;
    uint32_t attempts = 0;
    if ((STRIKES & 0xFFFFFF00u) == BOOT_MAGIC)
        attempts = STRIKES & 0xFFu;
    attempts++;
    STRIKES = BOOT_MAGIC | (attempts & 0xFFu);

    if (attempts >= 3) {
        klog(LOG_ERROR, "Boot attempt %u without reaching a shell.", (unsigned)attempts);
        // The log ring survives a warm restart: this says where the last one
        // got to, even when nobody was watching the console as it went by.
        if (bb_previous() && bb_previous()->phase[0])
            log_addf(LOG_K_ERR, "boot: the last attempt stopped at '%s'", bb_previous()->phase);
    }

    // Fed at every step: mounting or rebuilding a filesystem can take seconds,
    // and the scheduler is not running yet to do it automatically.
    task_watchdog_feed();
    kstep("Mounting storage...");
    bool rebuilt = false;
    if (!storage_init(true)) {
        klog(LOG_ERROR, "Storage would not mount.");
        klog(LOG_WARN, "Rebuilding the filesystem. Files are lost; the device boots.");
        if (!storage_format_and_mount()) {
            klog(LOG_ERROR, "The flash itself will not take a filesystem.");
            return false;
        }
        klog(LOG_INFO, "Filesystem rebuilt.");
        rebuilt = true;
    }
    klog(LOG_INFO, "Filesystem mounted  (%u KB free)", storage_free_bytes() / 1024);

    // Load the registry and accounts from flash. On a first boot both come back
    // empty; the session layer seeds root/guest and writes them.
    task_watchdog_feed();
    kstep("Reading the registry...");
    persist_load_all();
    klog(LOG_INFO, "%u setting%s, %u account%s",
         (unsigned)reg_count(), reg_count() == 1 ? "" : "s",
         (unsigned)users_count(), users_count() == 1 ? "" : "s");

    // SAY IT IF THE DEVICE HEALED ITSELF.
    //
    // A restore that happens quietly teaches nobody that the flash is going,
    // and the next time it happens there may be no shadow copy left to use.
    // This is one of the few boot lines worth interrupting somebody for.
    {
        const PersistRepair *r = persist_repair_report();
        if (r->registry_restored) {
            klog(LOG_WARN, "The settings file was unreadable; the backup was used.");
            log_add(LOG_K_WARN, "persist: registry restored from backup");
        }
        if (r->users_restored) {
            klog(LOG_WARN, "The accounts file was unreadable; the backup was used.");
            log_add(LOG_K_WARN, "persist: accounts restored from backup");
        }
        if (r->registry_lost)
            klog(LOG_WARN, "No settings could be read. Defaults are in use.");
        if (r->users_lost)
            klog(LOG_WARN, "No accounts could be read. Setup will run again.");
        if (r->registry_restored || r->users_restored)
            klog(LOG_WARN, "Both copies are rewritten now. 'fscheck' shows the state.");
    }

    // --- the recovery ladder, cheapest rung first ---------------------------
    //
    // Reached only when three boots in a row have failed to bring the OS up.
    //
    // The order matters more than either step does. If the filesystem MOUNTED
    // and the device still cannot start, the filesystem is the one part that
    // has just demonstrated it works — so wiping it is simultaneously the most
    // destructive move available and the least likely to be the right one. The
    // firmware is the thing that changed.
    //
    // So the old firmware goes back first, and the filesystem is rebuilt only
    // if there was no firmware to go back to. Restoring costs a minute;
    // rebuilding costs everything on the device, and it belongs last.
    //
    // After the registry is loaded, deliberately: a rollback writes a note for
    // the next boot to read, and writing that note before the registry has been
    // read would save an EMPTY registry over the real one — losing every
    // setting on the device in the middle of trying to rescue it.
    if (attempts >= 3 && !rebuilt) {
        task_watchdog_feed();

        // Rung one: load nothing.
        //
        // The most common reason a working device stops starting is something
        // that was added to it — a package, a service, a startup command — and
        // this is what safeboot does by hand for exactly that. Doing it
        // automatically costs nothing, changes nothing, and undoes itself on the
        // next boot. If the device comes up, the person gets a shell and can see
        // for themselves, which beats any amount of guessing done down here.
        if (attempts == 3) {
            klog(LOG_WARN, "Starting with nothing loaded: no packages, services");
            klog(LOG_WARN, "or startup items. Whichever of those it is, skip it.");
            g_forced_maintenance = true;
        } else {
            // Rung two: the firmware. Reached only when a bare boot failed too,
            // which rules out everything the device had installed on it.
            rollback_try_at_boot();        // does not return when it succeeds

            // Rung three used to format the filesystem here, and that is gone.
            //
            // It assumed that a device which mounts its files and still cannot
            // start is being stopped BY those files. On 2026-12-04 a Pico W
            // proved otherwise: warm restarts looped, this rung formatted it,
            // and the loop went on regardless, until a cold start (unplugged and
            // plugged back in) came straight up on the same firmware. Every
            // account, setting and saved network was lost for nothing.
            //
            // Files that genuinely stop a boot are the registry and accounts, and
            // those are read with backups and repair; a filesystem that does not
            // mount is rebuilt above. So: nothing loaded, nothing deleted, and the
            // person told what will get them out.
            klog(LOG_ERROR, "There is no saved firmware to fall back to.");
            klog(LOG_WARN, "Starting with nothing loaded. Nothing has been deleted.");
            klog(LOG_WARN, "If it keeps restarting, unplug it and plug it back in.");
            g_forced_maintenance = true;
        }
    }

    // Keep the registry honest about what is running. After an update the new
    // firmware boots against the old values, and `ver` would keep reporting the
    // release it replaced — the same drift v1 had to fix.
    if (strcmp(reg_get("Settings.Version", ""), RPC_OS_VERSION) != 0)
        reg_set("Settings.Version", RPC_OS_VERSION);
    if (strcmp(reg_get("System.Codename", ""), RPC_OS_CODENAME) != 0)
        reg_set("System.Codename", RPC_OS_CODENAME);

    // Start the always-on clock so `date` works from boot. Started only if it is
    // not already running — a WARM reset keeps it, and its time, untouched.
    //
    // A COLD boot lost it. Rather than a hardcoded default, come up at the last
    // time the device knew — saved on the way out and whenever the clock was set
    // (see clock_persist). It is APPROXIMATE: time passed while the power was
    // off, so the clock is marked NOT set — `date` shows it, but file timestamps
    // stay withheld until a real `date set` or `ntp sync`, so nothing records a
    // stale time as though it were true.
    if (!aon_timer_is_running()) {
        struct tm t; memset(&t, 0, sizeof(t));
        int Y, Mo, D, H, Mi, S;
        const char *last = reg_get("System.Clock_Last", "");
        // siscanf, not sscanf: the integer-only scanf. sscanf here was the one
        // call that pulled newlib's float scanf engine and the strtod/mprec
        // cluster (~12 KB) into every image; the format is all %d. The integer
        // engine is already linked (tzset uses it), so this costs nothing. Keep
        // it siscanf — reverting to sscanf silently re-adds the 12 KB.
        if (last[0] && siscanf(last, "%d-%d-%d %d:%d:%d", &Y, &Mo, &D, &H, &Mi, &S) == 6) {
            t.tm_year = Y - 1900; t.tm_mon = Mo - 1; t.tm_mday = D;
            t.tm_hour = H; t.tm_min = Mi; t.tm_sec = S;
            reg_set("System.Clock_Set", "false");   // approximate — re-sync to trust it
        } else {
            t.tm_year = 2026 - 1900; t.tm_mon = 0; t.tm_mday = 1;
        }
#ifndef RPC_CONSOLE_UART
        aon_timer_start_calendar(&t);
#else
        // The emulator's RP2040 model has no RTC. The SDK writes the time, then
        // waits for a status bit the model never raises, so this call spins
        // forever and boot never reaches the shell. The clock stays "not
        // running" in an emulator build, which every reader already handles.
        (void)t;
#endif
    }
    if (strcmp(reg_get("System.Clock_Set", "false"), "true") != 0)
        out_warnp("POST", "The clock is not set. Use 'date set' or 'ntp sync'.");

    task_watchdog_feed();
    out_okp("POST", "System ready.");
    out_blank();
    return true;
}
