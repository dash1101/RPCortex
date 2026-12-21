// driver: the drivers installed and the ones the repository has, by class; using
// one; and finding out what is attached (plug and play, first part).
//
//   driver [list]                       installed drivers and the repository's, by class
//   driver info <name>                  one driver: its class, version, whether it is in use
//   sudo driver install <name>          from the repository (pkg install, for drivers)
//   sudo driver remove <name>           stopped first if it is in use
//   sudo driver use <class> <name> [key=value ...]
//                                       the driver for that class: started now and at
//                                       every boot (`driver use display none` stops it)
//   driver scan i2c <sda> <scl> [--id]  what answers on that bus, and its driver
//
// A DRIVER is a package (PACKAGES.md, "Drivers") whose header says so
// (RPC_APP_F_DRIVER) and names its class (RPC_APP_DRIVER_CLASS). It runs its own
// task and meets programs through the firmware, never through calls into each
// other: a package may not call into another package's code. For the display that
// meeting place is the display hub (shell/display.cpp, fw_display_*); the other
// classes are named now and get their hubs as their first drivers arrive.
//
// Which driver serves a class is Driver.<Class> in the registry: the package's name
// and the words its `start` takes. Only sudo may write it (core/perms.cpp), and the
// line run at boot is put together here from a name that must be an installed
// driver of that class and words that can only be key=value options, never from
// the registry text as it stands: a value written by hand cannot become a command.
//
// THE SCAN reads, and writes only the register pointers core/pnp.cpp lists (pnp.h
// has the rules). It probes only the pins it is given, or Board.I2C when a board
// profile set it, and checks first that both lines idle high with nothing pulling
// them low. It suggests; installing is a separate `sudo driver install`.

#include "command.h"
#include "help.h"
#include "out.h"
#include "registry.h"
#include "persist.h"
#include "session.h"
#include "pkg.h"
#include "pkgrepo.h"
#include "repoindex.h"
#include "rpc_app.h"
#include "drvcfg.h"
#include "drvpause.h"
#include "drvpstate.h"
#include "apps.h"
#include "task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int shell_run_line_now(char *line);

static bool pkg_is_installed(const char *name) {
    char v[16];
    return pkg_installed_version(name, v, sizeof(v));
}
bool api_i2c_in_use(unsigned bus);       // api.cpp: a package or driver has the block

// --- classes ------------------------------------------------------------------------

// Only display has a hub in the firmware yet; the others are named so that a
// driver can say what it is, and get theirs as their first drivers arrive.
struct Class { int id; const char *name; const char *key; };

static const Class kClasses[] = {
    {RPC_DRIVER_DISPLAY, "display", "Driver.Display"},
    {RPC_DRIVER_SENSOR,  "sensor",  "Driver.Sensor"},
    {RPC_DRIVER_INPUT,   "input",   "Driver.Input"},
    {RPC_DRIVER_RADIO,   "radio",   "Driver.Radio"},
    {RPC_DRIVER_STORAGE, "storage", "Driver.Storage"},
};

static const Class *class_by_name(const char *n) {
    for (const Class &c : kClasses) if (!strcmp(c.name, n)) return &c;
    return nullptr;
}
static const Class *class_by_id(int id) {
    for (const Class &c : kClasses) if (c.id == id) return &c;
    return nullptr;
}

// An installed package's class, when its header says it is a driver; 0 otherwise.
static int installed_class(const char *name) {
    RpcAppHeader h;
    if (!pkg_peek_header(name, &h)) return 0;
    if (!(h.flags & RPC_APP_F_DRIVER)) return 0;
    int c = (int)RPC_APP_DRIVER_CLASS_OF(h.flags);
    return c ? c : -1;                    // a driver that names no class
}

// What Driver.<Class> holds: the package and its words. False when nothing is set.
static bool in_use(const Class *c, char *name, size_t ncap, const char **opts) {
    return drvcfg_split(reg_get(c->key, ""), name, ncap, opts);
}

static bool word_ok(const char *w, bool option) { return option ? drvcfg_opts_ok(w) : drvcfg_name_ok(w); }
static bool opts_ok(const char *opts) { return drvcfg_opts_ok(opts); }

// "<name> <verb> <opts>", run as a line.
static int run_driver(const char *name, const char *verb, const char *opts) {
    char line[128];
    snprintf(line, sizeof(line), "%s %s%s%s", name, verb, opts && opts[0] ? " " : "", opts ? opts : "");
    return shell_run_line_now(line);
}

// --- list -----------------------------------------------------------------------------

struct ListCtx { int n; };

static void list_installed(void *ctx, const char *name, const char *ver) {
    int c = installed_class(name);
    if (!c) return;
    const Class *cl = class_by_id(c);
    char who[24];
    bool used = cl && in_use(cl, who, sizeof(who), nullptr) && !strcmp(who, name);
    out_multi("  %-12s %-8s %-8s %s", name, ver, cl ? cl->name : "?",
              used ? "in use" : "installed");
    ((ListCtx *)ctx)->n++;
}

static bool list_repo(void *ctx, const RepoEntry *e) {
    if (strcmp(e->kind, "driver") != 0) return true;
    if (pkg_is_installed(e->name)) return true;
    if (e->arch[0] && !arch_runs_here(e->arch)) return true;
    out_multi("  %-12s %-8s %-8s %s", e->name, e->ver, e->cls[0] ? e->cls : "?", e->desc);
    ((ListCtx *)ctx)->n++;
    return true;
}

static int driver_list(void) {
    ListCtx a{0};
    out_multi("  %-12s %-8s %-8s %s", "driver", "version", "class", "");
    pkg_each_installed(list_installed, &a);
    if (!a.n) out_multi("  %s(no driver installed)%s", C_GRAY, C_RESET);
    ListCtx r{0};
    out_blank();
    out_multi("  In the repository:");
    walk_all_repos(list_repo, &r);
    if (!r.n) out_multi("  %s(none more; 'pkg update' refreshes the list)%s", C_GRAY, C_RESET);
    out_blank();
    FwDisplayInfo di;
    memset(&di, 0, sizeof(di));
    di.size = sizeof(di);
    for (const Class &c : kClasses) {
        char who[24]; const char *opts = "";
        bool used = in_use(&c, who, sizeof(who), &opts);
        if (c.id == RPC_DRIVER_DISPLAY) {
            bool att = fw_display_info(&di) == 1;
            out_multi("  %-8s %s%s%s", c.name, used ? who : "none", used && opts[0] ? " " : "", used ? opts : "");
            if (att) out_multi("  %-8s attached now: %s, %dx%d", "", di.name, di.width, di.height);
        } else if (used) {
            out_multi("  %-8s %s %s", c.name, who, opts);
        }
    }
    return 0;
}

// --- info -----------------------------------------------------------------------------

static int driver_info(const char *name) {
    RpcAppHeader h;
    bool inst = pkg_peek_header(name, &h);
    RepoEntry e{};
    bool repo = find_in_any_repo(name, &e);
    if (!inst && !repo) { out_err("No driver called '%s', installed or in the repository.", name); return 1; }
    if (inst) {
        int c = (h.flags & RPC_APP_F_DRIVER) ? (int)RPC_APP_DRIVER_CLASS_OF(h.flags) : 0;
        const Class *cl = class_by_id(c);
        out_multi("  %-10s %s %s (package API %u.%u)", "Installed", h.name, h.version,
                  (unsigned)h.api_major, (unsigned)h.api_minor);
        out_multi("  %-10s %s", "Class", !(h.flags & RPC_APP_F_DRIVER) ? "none: not a driver" : cl ? cl->name : "?");
        char who[24]; const char *opts = "";
        if (cl && in_use(cl, who, sizeof(who), &opts) && !strcmp(who, name))
            out_multi("  %-10s yes, at every boot: %s%s%s", "In use", name, opts[0] ? " " : "", opts);
        else
            out_multi("  %-10s no", "In use");
    }
    if (repo) {
        out_multi("  %-10s %s %s, %lu KB: %s", "Repository", e.name, e.ver, (unsigned long)(e.size / 1024), e.desc);
        if (e.cls[0]) out_multi("  %-10s %s", "Its class", e.cls);
    }
    return 0;
}

// --- use ------------------------------------------------------------------------------

static int driver_use(const char *cls, const char *name, const char *opts) {
    const Class *c = class_by_name(cls);
    if (!c) {
        out_err("No class '%s': display, sensor, input, radio, storage.", cls);
        return 1;
    }
    char cur[24]; const char *cur_opts = "";
    bool has = in_use(c, cur, sizeof(cur), &cur_opts);
    if (!strcmp(name, "none")) {
        if (has && word_ok(cur, false)) run_driver(cur, "stop", nullptr);
        reg_set(c->key, "");
        persist_save_registry();
        out_ok("No %s driver now%s.", c->name, has ? "; the one there was stopped" : "");
        return 0;
    }
    if (!word_ok(name, false)) { out_err("'%s' is not a package name.", name); return 1; }
    int ic = installed_class(name);
    if (!ic) {
        out_err("%s is not an installed driver ('driver list').", name);
        return 1;
    }
    if (ic != c->id) {
        const Class *other = class_by_id(ic);
        out_err("%s is a %s driver, not a %s one.", name, other ? other->name : "different", c->name);
        return 1;
    }
    if (!opts_ok(opts)) {
        out_err("Options are key=value words: '%s'.", opts);
        return 1;
    }
    if (has && word_ok(cur, false)) run_driver(cur, "stop", nullptr);
    char v[128];
    snprintf(v, sizeof(v), "%s%s%s", name, opts[0] ? " " : "", opts);
    reg_set(c->key, v);
    persist_save_registry();
    out_info("Starting %s as the %s driver.", name, c->name);
    int rc = run_driver(name, "start", opts);
    if (rc != 0) {
        out_warn("%s did not start; it is tried again at boot ('driver use %s none' forgets it).", name, c->name);
        return 1;
    }
    out_ok("%s is the %s driver, now and at every boot.", name, c->name);
    return 0;
}

// Called at boot, after the packages are loaded and before the console mirror: the
// driver chosen for each class, started with its words. Nothing runs from the
// registry text itself (see the top of this file).
void driver_boot(void) {
    for (const Class &c : kClasses) {
        char name[24]; const char *opts = "";
        if (!in_use(&c, name, sizeof(name), &opts)) continue;
        if (!word_ok(name, false) || installed_class(name) != c.id || !opts_ok(opts)) {
            out_warnp("driver", "%s is not an installed %s driver with key=value options.", c.key, c.name);
            continue;
        }
        run_driver(name, "start", opts);
    }
}

// --- pausing a driver for a system download (drvpause.h) --------------------------

static DrvPauseState g_pause = { -1, 0, 0, {} };   // drvpstate.h

void sys_reboot(void);

// The driver's own stop and start, with what it prints kept off the console: a
// display driver's start explains itself at length, which belongs to the person
// who chose it, not to every download. What it printed is shown when it fails.
// Inside a pipe or a link exec a capture is already open (out.h: not nestable),
// and then it simply prints.
static int run_driver_quiet(const char *name, const char *verb, const char *opts) {
    static char said[256];
    bool held = out_capture_begin(said, sizeof(said));
    int rc = run_driver(name, verb, opts);
    if (held) {
        uint32_t n = out_capture_end();
        if (rc != 0 && n) out_write(said, n < sizeof(said) ? n : sizeof(said));
    }
    return rc;
}

void driver_pause_begin(void) { dps_begin(&g_pause, task_self()); }

bool driver_pause_one(void) {
    if (!dps_may_pause(&g_pause, task_self())) return false;
    for (const Class &c : kClasses) {
        char name[24]; const char *opts = "";
        if (!in_use(&c, name, sizeof(name), &opts)) continue;
        if (!word_ok(name, false) || installed_class(name) != c.id || !opts_ok(opts)) continue;
        if (!apps_in_use(name) || dps_has(&g_pause, name)) continue;   // not running, or done
        char entry[DPS_ENTRY];
        snprintf(entry, sizeof(entry), "%s%s%s", name, opts[0] ? " " : "", opts);
        if (!dps_add(&g_pause, entry)) return false;
        out_info("Stopping the %s driver (%s) to free memory for the download.", c.name, name);
        run_driver_quiet(name, "stop", nullptr);
        // Its task ends on its own schedule; the package is idle once it has, and
        // the next room step unloads it.
        for (int i = 0; i < 50 && apps_in_use(name); i++) task_sleep_ms(20);
        return true;
    }
    return false;
}

void driver_pause_end(void) {
    if (!dps_end(&g_pause, task_self())) return;
    bool failed = false;
    for (int i = 0; i < g_pause.n; i++) {
        char name[24]; const char *opts = "";
        if (!drvcfg_split(g_pause.entry[i], name, sizeof(name), &opts)) continue;
        int rc = run_driver_quiet(name, "start", opts);
        // The download's buffers may still be on their way back; give them a
        // moment and the idle packages one more pass before calling it a failure.
        for (int k = 0; rc != 0 && k < 3; k++) {
            apps_make_room_step();
            task_sleep_ms(200);
            rc = run_driver_quiet(name, "start", opts);
        }
        if (rc == 0) out_info("The %s driver is running again.", name);
        else { out_warn("The %s driver did not start again.", name); failed = true; }
    }
    dps_clear(&g_pause);
    if (failed) {
        // DEVICE-UNCONFIRMED: this branch. On the media Pico W (2026-12-17) the OLED
        // driver came back at the first try.
        // What the person asked for: everything back as it was. A restart starts
        // every driver and service in boot order, into an unfragmented heap.
        out_warn("Restarting the board to bring everything back.");
        sys_reboot();
    }
}

// --- install, remove --------------------------------------------------------------------

static int driver_install(const char *name) {
    RepoEntry e{};
    if (find_in_any_repo(name, &e) && strcmp(e.kind, "driver") != 0)
        out_warn("%s is not listed as a driver.", name);
    int rc = pkg_fetch_install(name);
    if (rc != 0) return rc;
    int c = installed_class(name);
    const Class *cl = class_by_id(c);
    if (cl) out_multi("  'sudo driver use %s %s' uses it.", cl->name, name);
    return 0;
}

static int driver_remove(const char *name) {
    for (const Class &c : kClasses) {
        char who[24];
        if (in_use(&c, who, sizeof(who), nullptr) && !strcmp(who, name)) {
            run_driver(name, "stop", nullptr);
            reg_set(c.key, "");
            persist_save_registry();
            out_info("No %s driver now.", c.name);
        }
    }
    return pkg_uninstall(name) ? 0 : 1;
}

// --- scan --------------------------------------------------------------------------------
//
// The scan itself is the `pnp` command of the hwkit package (apps/hwkit, core/pnp.h has its rules), so its
// table of chips is updated from the repository. This end checks the pins and
// whether the block is already in use, which only the firmware knows.

static int pin_arg(const char *s) {
    if (!s || !*s) return -1;
    int v = 0;
    for (; *s; s++) { if (*s < '0' || *s > '9' || v > 47) return -1; v = v * 10 + (*s - '0'); }
    return v;
}

static int driver_scan(int argc, char **argv) {
    bool ids = false;
    const char *pa = nullptr, *pb = nullptr;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--id")) ids = true;
        else if (strcmp(argv[i], "i2c") != 0) { if (!pa) pa = argv[i]; else pb = argv[i]; }
    }
    char prof[24];
    if (!pa) {
        // A board profile (Phylax D1's, or a person's) can name the bus once.
        snprintf(prof, sizeof(prof), "%s", reg_get("Board.I2C", ""));
        char *sp = strchr(prof, ' ');
        if (sp) { *sp = 0; pa = prof; pb = sp + 1; }
    }
    int sda = pin_arg(pa), scl = pin_arg(pb);
    unsigned bus = (unsigned)((sda / 2) % 2);
    if (sda < 0 || scl < 0 || !fw_gpio_usable((unsigned)sda) || !fw_gpio_usable((unsigned)scl) ||
        sda % 2 || scl != sda + 1) {
        out_err("Name an I2C bus's free pins, SDA then SCL: 'driver scan i2c 4 5'.");
        out_multi("  Nothing is probed on pins nobody named (Board.I2C, \"<sda> <scl>\", names them).");
        return 1;
    }
    // The scan is a command of the hwkit package (it was the pnp package until v2.0-rc3;
    // a board that still has that one scans with it).
    if (!pkg_is_installed("hwkit") && !pkg_is_installed("pnp")) {
        out_err("The scan is a module, the hwkit package: 'sudo features add scan'.");
        return 1;
    }
    bool shared = api_i2c_in_use(bus);
    if (shared) out_info("I2C%u is in use already: scanned as it is, and left so.", bus);
    char line[64];
    snprintf(line, sizeof(line), "pnp scan %d %d%s%s", sda, scl, ids ? " --id" : "", shared ? " --shared" : "");
    int rc = shell_run_line_now(line);
    out_multi("  %sNothing is installed by a scan: 'driver info <name>', then 'sudo driver install'.%s",
              C_GRAY, C_RESET);
    return rc;
}

// --- the command --------------------------------------------------------------------------

static int cmd_driver(int argc, char **argv) {
    const char *sub = argc >= 2 ? argv[1] : "list";
    if (!strcmp(sub, "list")) return driver_list();
    if (!strcmp(sub, "info") && argc >= 3) return driver_info(argv[2]);
    if (!strcmp(sub, "install") && argc >= 3) return driver_install(argv[2]);
    if (!strcmp(sub, "remove") && argc >= 3) return driver_remove(argv[2]);
    if (!strcmp(sub, "scan")) return driver_scan(argc, argv);
    if (!strcmp(sub, "use") && argc >= 4) {
        char opts[96] = "";
        size_t len = 0;
        for (int i = 4; i < argc; i++) {
            int k = snprintf(opts + len, sizeof(opts) - len, "%s%s", len ? " " : "", argv[i]);
            if (k < 0 || (size_t)k >= sizeof(opts) - len) { out_err("Too many options."); return 1; }
            len += (size_t)k;
        }
        return driver_use(argv[2], argv[3], opts);
    }
    help_usage("driver");
    return (!strcmp(sub, "help") || !strcmp(sub, "--help")) ? 0 : 1;
}

void driver_register(void) {
    static const Command c{"driver", "drivers by class: list, install, use, and scan for hardware",
                           cmd_driver, nullptr, LEVEL_USER, FORMS_DRIVER};
    cmd_register(&c);
}
