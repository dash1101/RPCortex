// System packages, on the device: what the firmware does about the commands it
// carries as packages (core/sysapps.h has the table and the reasoning).
//
//   at boot      install what an update left staged; note each installed system
//                package's commands from the table, without loading it; if any
//                is missing or from another build, fetch this build's once Wi-Fi
//                is up, in the background (update_system_run)
//   typed        a missing one says which package it is and how to get it
//   removed      `pkg remove` of one is remembered, so nothing puts it back
//                until somebody asks for it again
//
// `update system` (update.cpp) shows where they stand and installs them; the
// downloading is in update_net.cpp, beside the firmware's own.
//
// THE ESP32-S3 cannot load a package (ESP32.md), so there the same sources are
// compiled into the firmware and registered as built-ins at boot
// (RPC_SYSAPPS_BUILTIN, sysapps_builtin.cpp): nothing is missing, nothing is
// fetched.

#include "sysapps.h"
#include "command.h"
#include "out.h"
#include "registry.h"
#include "persist.h"
#include "storage.h"
#include "logring.h"
#include "kernel.h"
#include "task.h"
#include "pkg.h"
#include "repoindex.h"
#include "netlock.h"
#include "netport.h"

#include <stdio.h>
#include <string.h>

#ifndef RPC_SYSAPPS_BUILTIN
#define RPC_SYSAPPS_BUILTIN 0
#endif

#define REMOVED_KEY "Sys.Removed"
// The build for which the release had no list: not asked again at every boot
// (a board running a build of its own, which was never published).
#define UNPUBLISHED_KEY "Sys.Unpublished"

bool apps_demand_add(const char *cmd, const char *help, const char *pkg);   // apps.cpp
bool net_is_connected(void);
int  update_system_run(const char *ver, const char *const *names, int n, bool stage,
                       bool unsigned_ok);                                   // update_net.cpp

// --- what is installed ----------------------------------------------------------

static bool removed(const char *pkg) { return sysapps_list_has(reg_get(REMOVED_KEY, ""), pkg); }

void sysapps_note_removed(const char *pkg, bool is_removed) {
    if (!sysapps_is_pkg(pkg)) return;
    const char *now = reg_get(REMOVED_KEY, "");
    if (sysapps_list_has(now, pkg) == is_removed) return;
    char out[REG_VAL_MAX];
    if (!sysapps_list_set(now, pkg, is_removed, out, sizeof(out))) return;
    reg_set(REMOVED_KEY, out);
    persist_save_registry();
}

// How one system package stands: 0 this build's, 1 needs installing, 2 removed on
// purpose. `ver` gets the installed version, "" when none.
static int state_of(const char *pkg, char *ver, unsigned cap) {
    ver[0] = 0;
    bool has = pkg_installed_version(pkg, ver, cap);
    if (!has) ver[0] = 0;
    if (!has && removed(pkg)) return 2;
    return sysapps_decide(has ? ver : nullptr, RPC_OS_BUILDVER, false, false) == SYS_CURRENT ? 0 : 1;
}

// How many need installing for this build (none removed on purpose).
int sysapps_needed(void) {
    if (RPC_SYSAPPS_BUILTIN) return 0;
    int n = 0;
    char v[24];
    for (uint32_t i = 0; const char *p = sysapps_pkg_at(i); i++)
        if (state_of(p, v, sizeof(v)) == 1) n++;
    return n;
}

// `update system`: each package, its commands, and where it stands.
int sysapps_status(void) {
    if (RPC_SYSAPPS_BUILTIN) {
        out_info("The system packages are built into this firmware (it cannot load packages).");
        return 0;
    }
    out_multi("  %-10s %-12s %s", "package", "installed", "commands");
    int need = 0;
    uint32_t nt = 0;
    const SysCmd *t = sysapps_table(&nt);
    for (uint32_t i = 0; const char *p = sysapps_pkg_at(i); i++) {
        char v[24], cmds[64] = "";
        int st = state_of(p, v, sizeof(v));
        if (st == 1) need++;
        size_t l = 0;
        for (uint32_t k = 0; k < nt; k++)
            if (!strcmp(t[k].pkg, p) && l < sizeof(cmds))
                l += (size_t)snprintf(cmds + l, sizeof(cmds) - l, "%s%s", l ? " " : "", t[k].cmd);
        const char *note = st == 2 ? "  (removed; 'sudo features add' puts it back)" :
                           st == 1 && v[0] ? "  (another build's)" : "";
        out_multi("  %s%-10s%s %s%-12s%s %s%s", C_CYAN, p, C_RESET, st == 1 ? C_WARN : "",
                  v[0] ? v : (st == 2 ? "removed" : "missing"), st == 1 ? C_RESET : "", cmds, note);
    }
    if (need) {
        out_warn("%d %s not this build's (%s): 'sudo update system install'.", need,
                 need == 1 ? "is" : "are", RPC_OS_BUILDVER);
        return 1;
    }
    out_ok("This build's system packages (%s) are installed.", RPC_OS_BUILDVER);
    return 0;
}

// --- typing one -----------------------------------------------------------------

// The command is a system one that is not there: say what it is and how to get it.
// False when `cmd` is not a system command (the caller says "not a command").
bool sysapps_explain(const char *cmd) {
    const SysCmd *c = sysapps_cmd(cmd);
    if (!c || RPC_SYSAPPS_BUILTIN) return false;
    char v[24];
    if (pkg_installed_version(c->pkg, v, sizeof(v))) {
        // Installed and still not found: a maintenance boot, which loads no packages.
        out_err("'%s' is in the system package '%s', which this boot did not load.", cmd, c->pkg);
        out_multi("  A maintenance boot loads no packages: reboot normally to have it back.");
        return true;
    }
    out_err("'%s' is part of RPCortex, in the system package '%s', which is not installed.", cmd, c->pkg);
    if (removed(c->pkg)) {
        out_multi("  It was removed. 'sudo features add %s' puts it back.", c->pkg);
    } else {
        out_multi("  'sudo update system install' installs this build's system packages, over");
        out_multi("  Wi-Fi or through the computer when rpc or the browser tool is connected.");
    }
    return true;
}

// --- at boot ----------------------------------------------------------------------

// pkg.cpp's boot walk, for a system package: its commands from the table, rather
// than loading it to ask. A command typed loads it as for any package.
void sysapps_seed(const char *pkg) {
    uint32_t n = 0;
    const SysCmd *t = sysapps_table(&n);
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(t[i].pkg, pkg)) apps_demand_add(t[i].cmd, t[i].help, pkg);
}

#if !RPC_SYSAPPS_BUILTIN   // a firmware with them built in fetches and stages nothing
// What `update install` downloaded for the firmware it installed: "/os/sys.new"
// names the build, "/os/sys-<package>.new" are the packages (update_net.cpp).
#define STAGE_VER "/os/sys.new"

void sysapps_stage_path(const char *pkg, char *out, unsigned cap) {
    snprintf(out, cap, "/os/sys-%s.new", pkg);
}

static void stage_clear(void) {
    char path[48];
    for (uint32_t i = 0; const char *p = sysapps_pkg_at(i); i++) {
        sysapps_stage_path(p, path, sizeof(path));
        storage_remove(path);
    }
    storage_remove(STAGE_VER);
}

// DEVICE-UNCONFIRMED: no board has started from an `update install` that staged
// packages yet (stage_system in update_net.cpp).
static void apply_staged(void) {
    char ver[24];
    uint32_t n = storage_read_file(STAGE_VER, (uint8_t *)ver, sizeof(ver) - 1);
    if (!n) return;
    ver[n] = 0;
    int cmp = repo_version_cmp(ver, RPC_OS_BUILDVER);
    if (cmp > 0) return;                 // for a firmware not running yet: kept for it
    if (cmp == 0) {
        int done = 0;
        char path[48];
        for (uint32_t i = 0; const char *p = sysapps_pkg_at(i); i++) {
            sysapps_stage_path(p, path, sizeof(path));
            if (!storage_stat(path, nullptr, nullptr)) continue;
            if (pkg_install_file(path, /*quiet*/true, /*consume*/true)) done++;
            else log_addf(LOG_K_WARN, "sys: the staged '%s' would not install", p);
        }
        if (done) log_addf(LOG_K_OK, "sys: installed %d system package%s for %s", done,
                           done == 1 ? "" : "s", ver);
    }
    stage_clear();
}

// Fetched in the background once Wi-Fi is up, so a board flashed with a new build
// (rpc flash, the site, BOOTSEL) has its system packages without anybody asking.
// Quiet: what it printed would land in the middle of whatever somebody is typing;
// the outcome goes to the log (`logdump`), and `update system` shows the state.
//
// A way out any task may use: Wi-Fi, or the network port while `rpc bridge` serves
// it on the computer (netport.cpp). Not the console's bridge, which only the
// console's own commands may use, and nothing at all while the network is switched
// off (`network off`).
// DEVICE-UNCONFIRMED for the network port: the boot fetch has run over Wi-Fi (a
// Pico W), not through `rpc bridge`.
static bool route_up(void) {
    return !network_locked() && (net_is_connected() || netport_offered());
}

static int fetch_task(void *) {
    // Background from the start: a Ctrl+C at the console (or the one rpc sends when
    // it connects) is not for it. Without this the first `rpc` connection after a
    // flash stopped it before it had asked anything (seen on a Pico W). `kill`
    // still does.
    task_shell()->intr_detached = true;
    for (int s = 0; s < 120 && !route_up(); s++) {
        if (task_should_stop()) return 0;
        task_sleep_ms(1000);
    }
    if (!route_up()) {
        log_add(LOG_K_INFO, "sys: no network at boot; 'sudo update system install' fetches them");
        return 0;
    }
    char sink[256];                      // what it says is discarded
    out_capture_begin_all(sink, sizeof(sink));
    int r = update_system_run(RPC_OS_BUILDVER, nullptr, 0, /*stage*/false, /*unsigned_ok*/false);
    out_capture_end();
    if (r < 0) {
        // Not published: a build of somebody's own. Not tried again at every boot.
        reg_set(UNPUBLISHED_KEY, RPC_OS_BUILDVER);
        persist_save_registry();
        log_addf(LOG_K_WARN, "sys: the release has no system packages for %s", RPC_OS_BUILDVER);
    } else if (r == 0) {
        log_add(LOG_K_WARN, "sys: fetching this build's system packages failed; 'update system'");
    } else {
        log_addf(LOG_K_OK, "sys: this build's system packages are installed (%s)", RPC_OS_BUILDVER);
    }
    return 0;
}

#endif  // !RPC_SYSAPPS_BUILTIN

// main.cpp, before the packages load (never in a maintenance boot).
void sysapps_boot(void) {
#if !RPC_SYSAPPS_BUILTIN
    apply_staged();
    int need = sysapps_needed();
    if (!need) return;
    log_addf(LOG_K_WARN, "sys: %d system package%s to install for %s", need, need == 1 ? "" : "s",
             RPC_OS_BUILDVER);
    // Only where Wi-Fi can come up by itself. A board with no radio has no way out
    // at boot unless `rpc bridge` happens to be serving its network port, and a
    // task waiting two minutes on an 8 KB stack for that, at every boot, cost the
    // emulator's Pico its bg_script suite (a watchdog restart). There, `rpc flash`
    // installs them, or `update system install` through the computer.
    if (!RPC_HAS_WIFI) return;
    if (!strcmp(reg_get(UNPUBLISHED_KEY, ""), RPC_OS_BUILDVER)) return;
    // And only when it will: Wi-Fi joins by itself only with auto-join on
    // (net_autoconnect). With it off the wait could only end in two minutes, and
    // on a Pico W's 90 KB heap those 8 KB are what a package install was going to
    // use (a breadboard Pico W with its radio off, 32 KB free while it waited).
    if (strcmp(reg_get("WiFi.Auto", "false"), "true") != 0) {
        log_add(LOG_K_INFO, "sys: Wi-Fi does not join by itself; 'sudo update system install' fetches them");
        return;
    }
    task_spawn("sysfetch", "(kernel)", fetch_task, nullptr, TASK_STACK_SHELL, AFFINITY_ANY);
#endif
}

// --- registered with the built-ins -----------------------------------------------

#if RPC_SYSAPPS_BUILTIN
void sysapps_builtin_load(void);         // sysapps_builtin.cpp
#endif

void sysapps_register(void) {
    // The other names fetch answers to. An alias is the firmware's, so it works
    // the moment the package is loaded for it (shell.cpp looks the alias up first).
    cmd_alias("rpcfetch", "fetch");
    cmd_alias("neofetch", "fetch");
    cmd_alias("picofetch", "fetch");
#if RPC_SYSAPPS_BUILTIN
    sysapps_builtin_load();
#endif
}
