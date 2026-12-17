#include "storage.h"
#include "hardware/watchdog.h"
#include "tusb.h"
// RPCortex v2 — entry point.
//
// Bring up stdio, run the boot sequence, then hand off to the shell.
//
// The shell runs as a SPAWNED TASK rather than on this stack. That is not
// tidiness: the boot stack lives in SCRATCH_Y, which is 4 KB and cannot be made
// larger, while the shell is the deepest call chain in the system — read_line,
// the pipeline, a package's app_main, and printf's 1128-byte frame somewhere
// inside it. Running commands here overflowed and hung the device, and because
// this stack is not one the scheduler allocated, it had no tripwire to catch it.
//
// So main becomes the idle task: it boots the machine, starts the shell with a
// stack sized for the job, and then does nothing but yield. Same shape as any
// system where init spawns the real work and then gets out of the way.

#include "pico/stdlib.h"
#include "kernel.h"
#include "task.h"
#include "persist.h"
#include "shell.h"
#include "session.h"
#include "pkg.h"
#include "banner.h"

// Which board this image is for, in a form a tool can find in the .bin or the
// .uf2 (core/imagecheck.h, IMAGE_MARKER): the updater and `rpc flash` read it
// to refuse a Pico 2 W image on a Pico 2, which the chip alone cannot tell
// apart. The updater reads this copy for "this board", which also keeps it
// from being dropped as unused.
extern "C" const char rpc_image_id[];
extern "C" __attribute__((used)) const char rpc_image_id[] =
    "RPCORTEX-IMAGE board=" PICO_BOARD " build=" RPC_OS_BUILD;
#include "logring.h"
#include "blackbox.h"
#include "out.h"
#include "lock.h"
#include "mpu.h"
#include "loader.h"
#include "sandbox.h"
#include "sudo.h"
#include "perms.h"
#include "pico/flash.h"

extern "C" void fault_stack_init(void);
void net_autoconnect(void);
void task_start_core1(void);
extern "C" void usb_task_start(void);
#if CFG_TUD_MSC
void usbmsc_init(void);
#else
static inline void usbmsc_init(void) {}
#endif
void stock_install_once(void);
void sysapps_boot(void);           // shell/sysapps.cpp
void pkg_at_boot_run(void);        // shell/pkg.cpp
void update_report_boot(void);
void fs_layout_check(bool verbose);
uint32_t fs_integrity_check(bool verbose);
bool fs_accounts_check(void);
void jobs_run_startup(void);
void jobs_start_services(void);
void sshd_boot(void);
void swap_boot(void);
void blelink_boot(void);
void network_lock_boot(void);
void display_boot(void);
void driver_boot(void);
bool safeboot_consume(char *staged, uint32_t cap);
int  shell_run_line_now(char *line);
bool crashlog_save(const BlackBox *bb);
void sys_apply_boot_clock(bool last_start_failed);
void power_apply_settings(void);
void governor_start(void);
void tips_note_crash(bool crashed);

// Everything that needs a real stack. Runs as pid 2.
static int shell_task(void *) {
    // THIS BOOT WORKED — recorded here, at the top, and not after the login
    // prompt where it used to be.
    //
    // The strike counter exists to catch a device that cannot bring its OS up:
    // three failures and the recovery ladder in kboot starts undoing things.
    // Reaching this line means the kernel booted, storage mounted, the registry
    // loaded and the scheduler is running a task — the OS is up. Everything
    // after this point is either waiting for a person to type something or
    // running somebody's package, and neither is the filesystem's fault.
    //
    // Clearing it after login instead meant a device left sitting at a login
    // prompt and power-cycled three times — which is a completely ordinary
    // thing to do to a board on a desk — rebuilt its own filesystem.
#if defined(RPC_TEST_BOOTLOOP)
    // A test build only (RPC_TEST_BOOTLOOP=1): firmware that never comes up,
    // for proving the recovery ladder puts the previous firmware back. Never set
    // in a release.
    watchdog_reboot(0, 0, 10);
    while (true) tight_loop_contents();
#endif
    kboot_succeeded();

    // This task owns the console from here on, the login prompt included. It used
    // to be marked only when the shell loop started, after the first login.
    task_mark_shell();

    // Where packages run with the OS's own privileges (no sandbox: RP2040),
    // running a package file is handing it the device, and needs sudo.
    perms_set_packages_privileged(!sandbox_supported());

    net_autoconnect();       // rejoin a saved network, if one is set to auto
    session_setup();         // first-run setup, if the device has not had it

    // Before anything else prints: someone who just updated wants to know it
    // worked, and wants to know it first.
    update_report_boot();

    // A maintenance boot skips everything that could be the reason the device is
    // unusable: installed packages, services, startup items. The flag is
    // consumed here — read and cleared in one go, before anything acts on it —
    // so however this boot ends, the next one is normal. A crash between
    // reading and clearing would otherwise latch the device into maintenance
    // mode permanently, which is worse than whatever it was diagnosing.
    char staged[96];
    // Consumed unconditionally, whichever way this boot became a maintenance
    // one: the flag has to be cleared even when the ladder is what forced it,
    // or an unrelated safeboot left over from earlier would fire later.
    bool asked = safeboot_consume(staged, sizeof(staged));
    bool safe  = asked || kboot_maintenance();
    // At the console, sudo does not ask in a maintenance boot: the way back
    // from a forgotten password (PERMISSIONS.md). The SSH server stays off in
    // one, so it is the person at the device's own console or nobody.
    sudo_set_maintenance(safe);

    if (safe) {
        if (!asked)
            out_warnp("recovery", "Starting with nothing loaded, after repeated failures.");
        out_warnp("safeboot", "Maintenance boot: no packages, services or startup items.");
        out_multi("  Reboot normally to bring them back.");
    } else {
        stock_install_once();    // first boot only; a removed package stays removed
        sysapps_boot();          // the system packages: staged ones in, missing ones fetched
        pkg_at_boot_run();       // installs kept for this start, before anything loads
        swap_boot();             // before the packages, which may use it as they load
        pkg_load_installed();    // installed packages' commands go live
        jobs_start_services();
        jobs_run_startup();
#if defined(RPC_HAS_SSH) && RPC_HAS_SSH
        // The SSH server, if it was left on. After the services and the startup
        // items, and never in a maintenance boot: a device that is failing to
        // start should not also be listening on the network.
        sshd_boot();
#endif
        // The Bluetooth link, if it was left on; never in a maintenance boot either.
        blelink_boot();
        // The console on the display, if it was left on.
        // The driver chosen for each class (`driver use`), then the console mirror,
        // which shows on the display driver started here.
        driver_boot();
        display_boot();
    }

    // The login prompt comes after all of that, not before. A board with Wi-Fi
    // sitting on a charger, with nobody at a console, still loads its packages,
    // starts its services and its SSH server, and can be reached; before, nothing
    // started until somebody typed a login at the console. A maintenance boot's
    // staged command still runs after the login (below), as it always has.
    session_login();

    // A staged command runs with the machine as quiet as it gets, which is the
    // whole point of staging it. Failures are the command's to report.
    // With sudo: staging one took sudo (`safeboot <command>`, or the
    // System.SafeBoot keys, which only sudo may write).
    if (safe && staged[0]) {
        out_infop("safeboot", "Running '%s'.", staged);
        task_shell()->elevated = true;
        shell_run_line_now(staged);
        task_shell()->elevated = false;
    }

    shell_run();             // never returns
    return 0;
}

int main(void) {
    // FIRST, before anything writes a watchdog scratch register: was this a flash?
    const bool rom_restart = kboot_rom_restarted();
    // Before anything: mark the unused part of this stack, so how deep the boot
    // sequence really goes can be counted rather than guessed. It is 4 KB, it
    // cannot be made larger, and directly below it is core 1's stack — so an
    // overflow here corrupts the other processor rather than landing in spare
    // memory. `mpu` prints the number.
    task_main_stack_paint();
    // Before anything reads flash by its offset: on an RP2350 booted from a
    // partition, only that partition is mapped, and the package slot and the
    // filesystem fault until this maps the rest (storage.cpp).
    storage_map_flash();
    stdio_init_all();
    // stdio_flush() inside the wait, not just sleep.
    //
    // The device stack is no longer serviced from an interrupt — see usbdev.cpp
    // for why it had to move — so something has to call tud_task() during boot
    // or the device never enumerates. Of the stdio paths that reach it, this is
    // the only one that works before a host is attached: out_chars and in_chars
    // both check stdio_usb_connected() first, which cannot become true until
    // enumeration has happened, so relying on them is a standoff neither side
    // breaks. out_flush calls tud_task() unconditionally, and stdio_flush() is
    // the way in.
    //
    // How long to wait, measured on a Pico 2 W: the host has enumerated the
    // device about 1.2 s after reset, and a tool that reopens the port as soon
    // as it reappears has it open about 0.4 s after that. This used to wait up
    // to three seconds for a terminal, so every boot with nobody watching (the
    // usual case after a reboot, and always on battery with no host) spent
    // three seconds here. Now: until the host has enumerated it, at most two
    // seconds; then three quarters of a second for a terminal to open, so one
    // that reconnects by itself still sees the banner. Nothing is lost by not
    // waiting longer: everything printed during boot is in `log` as well.
    //
    // After this, the printf traffic through the rest of boot keeps the stack
    // turning, and the usb task takes over once the scheduler is up.
    for (int i = 0; i < 200 && !stdio_usb_connected() && !tud_mounted(); i++) {
        stdio_flush(); sleep_ms(10);
    }
    if (tud_mounted())
        for (int i = 0; i < 75 && !stdio_usb_connected(); i++) { stdio_flush(); sleep_ms(10); }
    sleep_ms(150);

    // bb_init FIRST. It lives in memory that survives a reset, so until it has
    // snapshotted and cleared the previous run its timestamps belong to a boot
    // that no longer exists — and anything reading them in between is reading
    // the future.
    bb_init();
    if (rom_restart) bb_forget_previous();
    // The boot is a "task" for the black box until the scheduler names a real
    // one, so a boot that hangs is reported at the next start with the step it
    // reached (kstep, and the notes below), instead of as nothing at all.
    bb_note_task(0, 0, "boot", 0, 0);
    // Paint the fault handler's own stacks, so how deep a crash report actually
    // goes is a measurement and not a guess. `mpu` reports it.
    fault_stack_init();
    task_watchdog_start();
    task_preempt_start();   // force-terminate a task that stops yielding entirely

    lock_hw_init();          // before core 1 exists, so the claim cannot race
    // Memory protection before the scheduler, because task_init immediately
    // arms the guard for pid 1 and there has to be something to arm.
    mpu_platform_init();
    // Which form the loader builds veneers in. A sandboxed package cannot branch
    // into the firmware, so its calls have to be supervisor calls — and that is
    // decided here, once, rather than baked in, so the same loader serves a part
    // that cannot afford the sandbox.
    loader_set_veneer_mode(sandbox_supported() ? LOADER_VENEER_SVC
                                               : LOADER_VENEER_DIRECT);
    task_init("init");
    // Routine registry saves are written behind from here on (core/persist.h).
    persist_set_clock(task_now_ms);
    bool prior = log_init();

    banner_print();
    if (prior) out_warnp("Boot", "The device restarted. 'logdump' shows what led up to it.");

    // What the previous run was doing when it stopped. A hang writes no log
    // lines — logging is something running code does — so this is the only
    // record of it, and it is the first thing worth seeing.
    //
    // bb_previous_crash, not bb_previous and a test of its own: `diag` asks the
    // same question a few hundred lines away and the two answers had already
    // drifted apart. One predicate is the only arrangement where they cannot.
    const BlackBox *bb = bb_previous_crash();
    if (bb) {
        out_errp("Crash", "Last run stopped while running '%s' (pid %d, core %u).",
                 bb->task, bb->pid, (unsigned)bb->core);
        if (bb->cmd[0])   out_multi("   Command   : %s", bb->cmd);
        // The checkpoint goes in the LOG too, not only on the console.
        //
        // This banner prints once, in the first second of boot, and a host that
        // is still re-enumerating its USB port never sees it — which is exactly
        // the situation after the reset that a hang causes. The one line that
        // says which call did not return is then lost, and the crash record
        // that survives in `logdump` names only the task. Logging it means the
        // answer is still there to be read minutes later.
        if (bb->phase[0]) {
            out_multi("   Reached   : %s%s%s   <- it stopped here",
                      C_WARN, bb->phase, C_RESET);
            log_addf(LOG_K_WARN, "[Crash] It stopped at '%s'.", bb->phase);
        }
        out_multi("   Yields    : %u before it stopped", (unsigned)bb->yields);
        // What KIND of stop it was. Logged as well as printed, for the same
        // reason the checkpoint is.
        if (bb->hw_twice) {
            out_multi("   Deadlock  : %shardware lock taken twice on core %u, from %08x%s",
                      C_WARN, (unsigned)bb->hw_twice_core, (unsigned)bb->hw_twice_pc, C_RESET);
            log_addf(LOG_K_ERR, "[Crash] hardware lock taken twice on core %u from %08x",
                     (unsigned)bb->hw_twice_core, (unsigned)bb->hw_twice_pc);
        }
        if (bb->max_stall_ms) {
            out_multi("   Longest   : %u ms held without yielding at %08x%s",
                      (unsigned)bb->max_stall_ms, (unsigned)bb->max_stall_pc,
                      bb->stall_crit ? "  (holding a lock)" : "");
            log_addf(LOG_K_WARN, "[Crash] core 0 held %u ms at %08x%s",
                     (unsigned)bb->max_stall_ms, (unsigned)bb->max_stall_pc,
                     bb->stall_crit ? " holding a lock" : "");
        }
        if (bb->stack_size)
            out_multi("   Stack     : %u of %u bytes used%s",
                      (unsigned)bb->stack_used, (unsigned)bb->stack_size,
                      bb->stack_used * 100 / bb->stack_size >= 80 ? "  (NEARLY FULL)" : "");
        // WHETHER ANYTHING COULD HAVE BEEN DONE. Without this a reboot the OS
        // watched happen, tried three things about and lost, is indistinguishable
        // from one nobody noticed — and the two lead somewhere completely
        // different. The preemption alarm records it across the reset.
        if (bb->stuck == BB_STUCK_PACKAGE && !sandbox_supported()) {
            out_multi("   Recovery  : none. It was inside a package command, and this part");
            out_multi("               cannot take a package call back — packages here run");
            out_multi("               with the OS's own privileges, so there is no call to");
            out_multi("               return from. The watchdog was the only way out.");
        } else if (bb->stuck == BB_STUCK_PACKAGE) {
            out_multi("   Recovery  : none. The package call could not be unwound, so the");
            out_multi("               watchdog was the only way out.");
        } else if (bb->stuck == BB_STUCK_TASK) {
            out_multi("   Recovery  : none. The task could not be ended while it held the");
            out_multi("               core, so the watchdog was the only way out.");
        }
        // And into the log, for the same reason the two lines above it are:
        // this banner prints in the first second of boot, into a USB port the
        // host may still be re-enumerating.
        if (bb->stuck)
            log_addf(LOG_K_ERR, "[Crash] nothing could recover it (%s)",
                     bb->stuck == BB_STUCK_PACKAGE ? "inside a package call"
                                                   : "the task could not be ended");
        out_blank();
    }

    if (!kboot()) {
        klog(LOG_ERROR, "boot failed - recovery shell not yet implemented");
    }
    // `network off` holds before anything could bring a network up (netlock.h).
    network_lock_boot();

    // The clock `pulse boot` stored, now that the registry is loaded and before
    // core 1, the radio or the card depend on it.
    sys_apply_boot_clock(bb != nullptr);
    power_apply_settings();
    tips_note_crash(bb != nullptr);

    // Before anything reads a file: put back any directory that is missing, so
    // a deleted /os is a repaired boot rather than a reflash.
    bb_note_phase("boot: checking folders and files");
    fs_layout_check(/*verbose*/false);
    fs_integrity_check(/*verbose*/false);
    fs_accounts_check();

    // The previous run's record, written down before it can be lost. The black
    // box and the ring survive a warm reset but not power being pulled, so this
    // is what keeps the cause of a crash nobody was watching.
    bb_note_phase("boot: saving the crash report");
    if (bb && crashlog_save(bb))
        out_infop("Crash", "A report was saved to /os/crash.log.");

    // Core 0 registers as a flash lockout victim before core 1 exists.
    //
    // flash_safe_execute parks the OTHER core before touching flash, and it
    // refuses outright — immediately, not after its timeout — if that core
    // never registered. Only core 1 did, so a filesystem write issued FROM
    // core 1 had no victim to park and failed on the spot. Since an unpinned
    // task lives on core 1 about 99% of the time, that is nearly every write a
    // background task makes: `stress` reported eleven refused writes out of
    // eighteen, with the wrong bytes and failed deletes that follow from a file
    // that was never written.
    //
    // Boot-time writes always worked, because those run on core 0, which is
    // exactly why this survived so long.
    bb_note_phase("boot: starting core 1");
    flash_safe_execute_core_init();
    task_start_core1();
    // After kboot, because the setting comes out of the registry and the
    // registry comes off the filesystem. A device told to keep its files to
    // itself has to still be doing that after a reboot.
    bb_note_phase("boot: starting USB");
    usbmsc_init();
    // Before the shell, so USB is being serviced by the time there is a prompt
    // to type at. It is what drives tud_task() from here on.
    usb_task_start();
    shell_register_builtins();

    bb_note_phase("boot: starting the shell");
    if (task_spawn("shell", "(kernel)", shell_task, nullptr,
                   TASK_STACK_SHELL, AFFINITY_CORE0) < 0) {
        klog(LOG_ERROR, "could not start the shell task");
    }

    // Become the idle task. Nothing else runs here, so this stack stays shallow
    // and the 4 KB it is stuck with is plenty.
    governor_start();       // after the boot clock: it lowers from wherever that left it
    task_idle_init_core();
    while (true) {
        task_yield();
        if (!task_others_runnable()) task_idle_wait_us(1000, IDLE_SITE_IDLE_TASK);
    }
}
