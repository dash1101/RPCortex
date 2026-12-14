// features: what this image has, what each feature costs here, and changing them.
//
//   features                      every feature: in this image or out, with the
//                                 flash and RAM it costs on this board (measured)
//   features available            the images and modules the release offers this board
//   sudo features add <name>      switch to an image with it, at the next restart
//   sudo features remove <name>   switch to an image without it, likewise
//   sudo features cancel          forget a change that is waiting for the restart
//
// A feature (Wi-Fi, Bluetooth Classic, SSH, tabs...) is compiled in or left out
// (tools/features.py), so changing one means running another image. `add` and
// `remove` work out the set wanted (what a feature needs comes with it, what needs
// it goes with it), find the image the release publishes with exactly that set,
// or failing that the one with the fewest features beyond it, download it, check
// it, and leave it waiting: the next `reboot` writes it (update.cpp,
// update_pending_apply) into the other A/B partition on RP2350, or over the
// firmware on RP2040, and restarts into it. The flash layout does not depend on
// the features, so files and settings stay where they are.
//
// When nothing published has the set, it says which build would: ./build.sh with
// the --with/--without it takes, then `rpc flash`, on a computer.
//
// THE SIZES are measured, not estimated: tools/features.py measure builds each
// variant, and every build writes this board's figures into featuretab.inc (the
// table core/featset.h reads). They are from the build named there, not this one:
// an image cannot contain its own measurement.

#include "command.h"
#include "help.h"
#include "out.h"
#include "imagefeatures.h"
#include "update.h"
#include "storage.h"
#include "session.h"
#include "kernel.h"
#include "featset.h"
#include "repoindex.h"
#include "pkg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// --- the table, from tools/features.py (featuretab.inc in the build directory) ----

#define FT(n, al, ti, tg, rq, cn, sd, in, fl, rm, ft) {n, al, ti, tg, rq, cn, sd, in, fl, rm, ft},
#define FM(...)
static const FeatRow kRows[] = {
#include "featuretab.inc"
};
#undef FT
#undef FM
static const FeatTable kTable{kRows, (int)(sizeof(kRows) / sizeof(kRows[0]))};

// Runtime modules: features that are packages (features.py MODULES). `add` installs
// the package, `remove` removes it, with no new image and no restart.
struct ModRow {
    const char *name, *pkg, *aliases, *title;
    FeatMask    needs;         // the firmware features it runs on
    uint8_t     can;
    int32_t     file, ram;         // the .app in the filesystem; RAM while it runs
    uint8_t     sys;           // a system package: the release's, not the repository's
};
#define FT(...)
#define FM(n, pk, al, ti, rq, cn, fl, rm, sy) {n, pk, al, ti, rq, cn, fl, rm, sy},
static const ModRow kMods[] = {
#include "featuretab.inc"
};
#undef FT
#undef FM

static const ModRow *find_module(const char *name) {
    for (const ModRow &m : kMods)
        if (!strcmp(m.name, name) || !strcmp(m.pkg, name)) return &m;
    return nullptr;
}

static bool module_installed(const ModRow &m) {
    char v[16];
    return pkg_installed_version(m.pkg, v, sizeof(v));
}

int shell_run_line_now(char *line);

static int module_change(const ModRow &m, bool add) {
    FeatMask in = featset_in(&kTable);
    if (!m.can || (add && (in & m.needs) != m.needs)) {
        out_err("%s needs a feature this image lacks.", m.title);
        return 1;
    }
    if (add == module_installed(m)) { out_ok("Already %s.", add ? "installed" : "removed"); return 0; }
    char line[48];
    // A system package comes from this build's release (core/sysapps.h); any
    // other module from the package repository. Removing either is `pkg remove`,
    // which remembers a system package was removed on purpose.
    if (m.sys && add) snprintf(line, sizeof(line), "update system install %s", m.pkg);
    else              snprintf(line, sizeof(line), "pkg %s %s", add ? "install" : "remove", m.pkg);
    out_info("A module (the %s package%s): no restart.", m.pkg, m.sys ? ", part of the OS" : "");
    return shell_run_line_now(line);
}

static_assert(sizeof(kRows) / sizeof(kRows[0]) <= FEAT_MAX, "featset masks are 16 bits");

static const char *running_variant(void) {
    return features_standard() ? "standard" : features_variant();
}

// Whole kilobytes, rounded, or "-" when there is no figure.
static void kb(char *out, size_t cap, int32_t bytes) {
    if (bytes == FEAT_UNMEASURED) { snprintf(out, cap, "-"); return; }
    long k = (bytes + (bytes >= 0 ? 512 : -512)) / 1024;
    snprintf(out, cap, "%ld KB", k);
}

// "--with a,b --without c": the build.sh arguments for an image with `m`.
static void build_args(FeatMask m, char *out, size_t cap) {
    FeatMask std = featset_std(&kTable);
    size_t len = 0;
    out[0] = 0;
    for (int pass = 0; pass < 2; pass++) {
        FeatMask set = pass == 0 ? (FeatMask)(m & ~std) : (FeatMask)(std & ~m);
        bool first = true;
        for (int i = 0; i < kTable.n; i++) {
            if (!(set & (1u << i))) continue;
            int n = snprintf(out + len, cap - len, "%s%s", first ? (pass ? " --without " : " --with ") : ",",
                             kRows[i].name);
            if (n < 0 || (size_t)n >= cap - len) return;
            len += (size_t)n;
            first = false;
        }
    }
}

// --- features: the list --------------------------------------------------------------

static void list_features(void) {
    out_multi("  Image %s%s%s (%s). Each feature's cost:", C_CYAN, running_variant(), C_RESET, FEATTAB_BOARD);
    // The whole of this board's flash use in one line, for a computer to read too
    // (RPC Studio's image view): the image against its slot, and the files.
    {
        uint32_t fw = storage_firmware_bytes(), slot = storage_fw_slot_bytes();
        out_multi("  Firmware %lu KB of a %lu KB slot (%lu KB free); files %lu KB.",
                  (unsigned long)(fw / 1024), (unsigned long)(slot / 1024),
                  (unsigned long)(slot > fw ? (slot - fw) / 1024 : 0),
                  (unsigned long)(storage_total_bytes() / 1024));
    }
    out_multi("  %-12s %-4s %7s %6s", "", "", "flash", "RAM");
    for (int i = 0; i < kTable.n; i++) {
        const FeatRow &r = kRows[i];
        if (!r.can) continue;
        char f[12], m[12];
        kb(f, sizeof(f), r.flash);
        // Under half a kilobyte of RAM is no RAM worth a column.
        if (r.ram > -512 && r.ram < 512) snprintf(m, sizeof(m), "-");
        else kb(m, sizeof(m), r.ram);
        out_multi("  %-12s %s%-4s%s %7s %6s  %s%s", r.name, r.in ? C_GREEN : C_GRAY, r.in ? "in" : "out",
                  C_RESET, f, m, r.title, !r.fits && !r.in ? " (too big here)" : "");
    }
    for (const ModRow &m : kMods) {
        // The system packages on every board; the others where the board switches
        // images itself, as before.
        if (!m.can || (!RPC_FEATURE_SWITCH && !m.sys)) continue;
        bool on = module_installed(m);
        char f[12], r[12];
        kb(f, sizeof(f), m.file);
        kb(r, sizeof(r), m.ram);
        out_multi("  %-12s %s%-4s%s %7s %6s  %s (module)", m.name, on ? C_GREEN : C_GRAY,
                  on ? "in" : "out", C_RESET, f, r, m.title);
    }
    out_multi("  %sMeasured at %s; a figure includes what needs it.%s", C_GRAY,
              FEATTAB_MEASURED[0] ? FEATTAB_MEASURED : "no build", C_RESET);
    char pv[32], pver[32];
    if (RPC_FEATURE_SWITCH && update_pending_get(pv, sizeof(pv), pver, sizeof(pver)))
        out_warn("The %s image (%s) waits for 'sudo reboot'.", pv, pver);

}

// --- features available ------------------------------------------------------------

// "+btclassic -sd" for an image's set against this one's.
static void diff(FeatMask m, char *out, size_t cap) {
    FeatMask in = featset_in(&kTable);
    size_t len = 0;
    out[0] = 0;
    for (int i = 0; i < kTable.n; i++) {
        FeatMask b = (FeatMask)(1u << i);
        if (!((m ^ in) & b)) continue;
        int n = snprintf(out + len, cap - len, " %c%s", (m & b) ? '+' : '-', kRows[i].name);
        if (n < 0 || (size_t)n >= cap - len) break;
        len += (size_t)n;
    }
}

static bool avail_one(void *, const RepoEntry *e, const char *variant) {
    char d[96] = " module";
    FeatMask m = 0;
    if (variant && featset_parse(&kTable, variant, &m)) diff(m, d, sizeof(d));
    else if (variant) snprintf(d, sizeof(d), " ?");
    out_multi("  %-16s %-10s %4lu KB%s%s", variant ? variant : e->name, e->ver,
              (unsigned long)(e->size / 1024), d, variant && !strcmp(variant, running_variant()) ? " (running)" : "");
    return true;
}

// --- features add | remove ---------------------------------------------------------

// The images worth offering, from one pass over the list: the nearest that holds
// everything wanted (fewest extra), and, for when none does, the nearest that holds
// the feature asked for (fewest of the rest dropped). Earlier entries win a tie.
struct Pick {
    FeatMask   want, forbid, core;
    int        x1, d2, x2;         // 99: none yet
    FeatMask   m1, m2;
    char       v1[32], v2[32];
    RepoEntry *e1, *e2;            // heap: an entry is half a kilobyte
};

static bool pick_one(void *ctx, const RepoEntry *e, const char *variant) {
    Pick *p = (Pick *)ctx;
    FeatMask m = 0, extra = 0, dropped = 0;
    if (!variant || !featset_parse(&kTable, variant, &m)) return true;
    if (featset_pick(&m, 1, p->want, p->forbid, &extra) >= 0) {
        int x = featset_count(extra);
        if (x < p->x1) { p->x1 = x; p->m1 = m; *p->e1 = *e; snprintf(p->v1, sizeof(p->v1), "%s", variant); }
    } else if (featset_pick_nearest(&m, 1, p->want, p->core, p->forbid, &dropped, &extra) >= 0) {
        int d = featset_count(dropped), x = featset_count(extra);
        if (d < p->d2 || (d == p->d2 && x < p->x2)) {
            p->d2 = d; p->x2 = x; p->m2 = m; *p->e2 = *e;
            snprintf(p->v2, sizeof(p->v2), "%s", variant);
        }
    }
    return true;
}

static int features_change(bool add, const char *name, bool yes, bool unsigned_ok) {
    if (const ModRow *m = find_module(name)) return module_change(*m, add);
    int i = featset_find(&kTable, name);
    if (i < 0 || !kRows[i].can) {
        out_err(i < 0 ? "No feature called '%s'; 'features' lists them." : "A %s cannot have that.",
                i < 0 ? name : FEATTAB_BOARD);
        return 1;
    }
    FeatMask in = featset_in(&kTable), std = featset_std(&kTable);
    FeatMask want = add ? featset_add(&kTable, in, i) : featset_remove(&kTable, in, i);
    if (want == in) { out_ok("Already %s this image.", add ? "in" : "out of"); return 0; }
    char d[96];
    diff(want, d, sizeof(d));
    out_info("Wanted:%s", d);

    // Never an image holding what is being taken out; for an addition, the feature
    // and what it needs are the part that must be there.
    Pick p{want, add ? (FeatMask)0 : (FeatMask)(in & ~want), add ? featset_add(&kTable, 0, i) : (FeatMask)0,
           99, 99, 99, 0, 0, "", "", (RepoEntry *)malloc(sizeof(RepoEntry)), (RepoEntry *)malloc(sizeof(RepoEntry))};
    if (!p.e1 || !p.e2) { free(p.e1); free(p.e2); out_err("Not enough memory."); return 1; }
    if (!update_images(pick_one, &p, unsigned_ok)) { free(p.e1); free(p.e2); return 1; }
    bool exact = p.x1 != 99, near = !exact && p.d2 != 99;
    RepoEntry *best = exact ? p.e1 : p.e2;
    const char *variant = exact ? p.v1 : p.v2;
    FeatMask got = exact ? p.m1 : p.m2;
    char args[128];
    build_args(want, args, sizeof(args));
    if (!exact && !near) {
        free(p.e1); free(p.e2);
        out_err("The release has no %s image with that set.", FEATTAB_BOARD);
        // Measured over the slot on its own: the build needs something else out too.
        FeatMask over = 0;
        for (int k = 0; k < kTable.n; k++)
            if ((want & ~std & (1u << k)) && !kRows[k].fits) over |= (FeatMask)(1u << k);
        if (over) {
            diff((FeatMask)(in | over), d, sizeof(d));
            out_multi("  Over this board's slot (measured:%s alone): leave something else out too.", d);
        }
        out_multi("  On a computer: ./build.sh %s%s%s, then rpc flash the .uf2.", FEATTAB_BOARD, args,
                  over ? " --without <another>" : "");
        return 1;
    }
    if (exact && p.x1) {
        diff(got, d, sizeof(d));
        out_info("Nearest published: %s (%s).", variant, d + 1);
    }
    if (near) {
        diff(got, d, sizeof(d));
        out_warn("None has all of that; the nearest with %s is %s (%s).", kRows[i].name, variant, d + 1);
    }
    if (!RPC_OTA_IMAGES || !update_can_download_image()) {
        out_info("This board cannot download an image: rpc flash the %s%s%s .uf2 from the release.",
                 FEATTAB_BOARD, strcmp(variant, "standard") ? "-" : "", strcmp(variant, "standard") ? variant : "");
        free(p.e1); free(p.e2);
        return 1;
    }
    bool newer = repo_version_cmp(best->ver, RPC_OS_BUILDVER) > 0;
    if (!strcmp(variant, running_variant()) && !newer) {
        free(p.e1); free(p.e2);
        out_ok("This image is already the nearest.");
        return 0;
    }
    out_multi("  %s %s, %lu KB%s: installed at the next restart.", variant, best->ver,
              (unsigned long)(best->size / 1024), newer ? " (also an update)" : "");
    // A near pick leaves something out that was not asked about: always asked.
    if ((!yes || near) && !session_confirm("  Continue?")) { free(p.e1); free(p.e2); return 0; }
    bool ok = update_fetch_pending(best, variant);
    free(p.e1); free(p.e2);
    if (!ok) return 1;
    out_ok("Ready: 'sudo reboot' installs it, 'sudo features cancel' forgets it.");
    return 0;
}

static int cmd_features(int argc, char **argv) {
    const char *sub = argc >= 2 ? argv[1] : "list";
    bool yes = false, unsigned_ok = false;
    const char *name = nullptr;
    for (int k = 2; k < argc; k++) {
        if (!strcmp(argv[k], "--yes") || !strcmp(argv[k], "-y")) yes = true;
        else if (!strcmp(argv[k], "--unsigned")) unsigned_ok = true;
        else name = argv[k];
    }
    if (!strcmp(sub, "list")) { list_features(); return 0; }
    // A system package is added and removed the same way on every board.
    if ((!strcmp(sub, "add") || !strcmp(sub, "remove")) && name) {
        const ModRow *m = find_module(name);
        if (m && m->sys && m->can) return module_change(*m, sub[0] == 'a');
    }
    if (!RPC_FEATURE_SWITCH) {
        // The RP2040 boards change images from a computer (docs/FEATURES.md).
        if (!strcmp(sub, "help")) { help_usage("features"); return 0; }
        out_info("On a %s the image is changed from a computer: ./build.sh %s --with|--without",
                 FEATTAB_BOARD, FEATTAB_BOARD);
        out_multi("  <name>, or the release's %s-<variant>.uf2, then rpc flash. Files and settings stay.",
                  FEATTAB_BOARD);
        return 1;
    }
    if (!strcmp(sub, "available")) return update_images(avail_one, nullptr, unsigned_ok) ? 0 : 1;
    if ((!strcmp(sub, "add") || !strcmp(sub, "remove")) && name)
        return features_change(sub[0] == 'a', name, yes, unsigned_ok);
    if (!strcmp(sub, "cancel")) {
        update_pending_cancel();
        out_ok("Nothing waits for the restart.");
        return 0;
    }
    help_usage("features");
    return 1;
}

void features_register(void) {
    static const Command c{"features", "what this image has, its sizes, and adding or removing them",
                           cmd_features, nullptr, LEVEL_USER, FORMS_FEATURES};
    cmd_register(&c);
}
