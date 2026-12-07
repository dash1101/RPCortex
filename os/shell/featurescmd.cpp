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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// --- the table, from tools/features.py (featuretab.inc in the build directory) ----

#define FT(n, al, ti, tg, rq, cn, sd, in, fl, rm, ft) {n, al, ti, tg, rq, cn, sd, in, fl, rm, ft},
static const FeatRow kRows[] = {
#include "featuretab.inc"
};
#undef FT
static const FeatTable kTable{kRows, (int)(sizeof(kRows) / sizeof(kRows[0]))};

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

// "Bluetooth Classic, Bluetooth audio" for the bits of `m`.
static void titles(FeatMask m, char *out, size_t cap) {
    out[0] = 0;
    size_t len = 0;
    for (int i = 0; i < kTable.n; i++) {
        if (!(m & (1u << i))) continue;
        int n = snprintf(out + len, cap - len, "%s%s", len ? ", " : "", kRows[i].title);
        if (n < 0 || (size_t)n >= cap - len) break;
        len += (size_t)n;
    }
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
    out_multi("  This image: %s%s%s, for %s. What each feature costs on this board:",
              C_CYAN, running_variant(), C_RESET, FEATTAB_BOARD);
    out_blank();
    out_multi("  %-12s %-5s %8s %7s", "feature", "", "flash", "RAM");
    char none[120] = "";
    size_t nlen = 0;
    for (int i = 0; i < kTable.n; i++) {
        const FeatRow &r = kRows[i];
        if (!r.can) {
            int n = snprintf(none + nlen, sizeof(none) - nlen, "%s%s", nlen ? ", " : "", r.name);
            if (n > 0 && (size_t)n < sizeof(none) - nlen) nlen += (size_t)n;
            continue;
        }
        char f[16], m[16];
        kb(f, sizeof(f), r.flash);
        // Under half a kilobyte of RAM is no RAM worth a column.
        if (r.ram != FEAT_UNMEASURED && r.ram < 512 && r.ram > -512) snprintf(m, sizeof(m), "-");
        else kb(m, sizeof(m), r.ram);
        const char *note = !r.fits && !r.in ? "  (too big for this board)" : "";
        out_multi("  %-12s %s%-5s%s %8s %7s  %s%s", r.name, r.in ? C_GREEN : C_GRAY,
                  r.in ? "in" : "out", C_RESET, f, m, r.title, note);
    }
    if (none[0]) out_multi("  %sNot on this board: %s.%s", C_GRAY, none, C_RESET);
    out_blank();
    if (FEATTAB_MEASURED[0])
        out_multi("  %sMeasured at %s, against this board's standard image. A%s",
                  C_GRAY, FEATTAB_MEASURED, C_RESET);
    else
        out_multi("  %sNo sizes were recorded when this image was built. A%s", C_GRAY, C_RESET);
    out_multi("  %sfeature's figure includes what goes with it (Wi-Fi's has Bluetooth and SSH).%s",
              C_GRAY, C_RESET);

    char pv[32], pver[32];
    if (update_pending_get(pv, sizeof(pv), pver, sizeof(pver))) {
        out_blank();
        out_warn("Waiting for a restart: the %s image (%s).", pv, pver);
        out_multi("  'sudo reboot' installs it; 'sudo features cancel' forgets it.");
    }
    out_blank();
    out_multi("  'sudo features add <name>' or 'remove <name>' moves to an image with that set,");
    out_multi("  at the next restart. 'features available' lists what the release offers.");
}

// --- features available ------------------------------------------------------------

struct Avail { int n; };

static bool avail_one(void *ctx, const RepoEntry *e, const char *variant) {
    Avail *a = (Avail *)ctx;
    if (!variant) {
        out_multi("  %-16s %-10s %4lu KB  module: %s", e->name, e->ver,
                  (unsigned long)(e->size / 1024), e->desc);
        a->n++;
        return true;
    }
    FeatMask m = 0;
    char diff[96] = "";
    if (featset_parse(&kTable, variant, &m)) {
        FeatMask in = featset_in(&kTable);
        size_t len = 0;
        for (int i = 0; i < kTable.n; i++) {
            const char *sign = (m & ~in & (1u << i)) ? "+" : (in & ~m & (1u << i)) ? "-" : nullptr;
            if (!sign) continue;
            int n = snprintf(diff + len, sizeof(diff) - len, "%s%s%s", len ? " " : "", sign, kRows[i].name);
            if (n > 0 && (size_t)n < sizeof(diff) - len) len += (size_t)n;
        }
        if (!diff[0]) snprintf(diff, sizeof(diff), "the same features");
    } else {
        snprintf(diff, sizeof(diff), "(a set this firmware does not know)");
    }
    out_multi("  %-16s %-10s %4lu KB  %s%s", variant, e->ver, (unsigned long)(e->size / 1024), diff,
              !strcmp(variant, running_variant()) ? "  (running)" : "");
    a->n++;
    return true;
}

static int features_available(bool unsigned_ok) {
    Avail a{0};
    if (!update_images(avail_one, &a, unsigned_ok)) return 1;
    if (!a.n) out_multi("  (none listed for this board)");
    out_blank();
    out_multi("  Each image against this one: + a feature it adds, - one it leaves out.");
    out_multi("  'sudo features add|remove <name>' picks one by what it has.");
    if (!update_can_download_image())
        out_multi("  This board cannot download an image (its filesystem is smaller than one):\n"
                  "  'rpc flash rpcortex-v2-%s-<image>.uf2' from a computer.", FEATTAB_BOARD);
    return 0;
}

// --- features add | remove ---------------------------------------------------------

struct Pick {
    FeatMask   want, forbid;
    int        best_extra;         // features beyond `want` in the best so far; 99 none
    FeatMask   best_mask;
    char       variant[32];
    RepoEntry *best;               // heap: one entry is half a kilobyte
};

static bool pick_one(void *ctx, const RepoEntry *e, const char *variant) {
    Pick *p = (Pick *)ctx;
    FeatMask m = 0, extra = 0;
    if (!variant || !featset_parse(&kTable, variant, &m)) return true;
    if (featset_pick(&m, 1, p->want, p->forbid, &extra) < 0) return true;
    int x = featset_count(extra);
    if (x >= p->best_extra) return true;        // earlier entries win a tie
    p->best_extra = x;
    p->best_mask = m;
    *p->best = *e;
    snprintf(p->variant, sizeof(p->variant), "%s", variant);
    return true;
}

static int features_change(bool add, const char *name, bool yes, bool unsigned_ok) {
    int i = featset_find(&kTable, name);
    if (i < 0) {
        out_err("No feature called '%s'.", name);
        char all[160] = "";
        size_t len = 0;
        for (int k = 0; k < kTable.n; k++) {
            int n = snprintf(all + len, sizeof(all) - len, "%s%s", len ? ", " : "", kRows[k].name);
            if (n > 0 && (size_t)n < sizeof(all) - len) len += (size_t)n;
        }
        out_multi("  The features are: %s.", all);
        return 1;
    }
    const FeatRow &r = kRows[i];
    if (!r.can) {
        out_err("A %s cannot have %s.", FEATTAB_BOARD, r.title);
        return 1;
    }
    FeatMask in = featset_in(&kTable);
    FeatMask want = add ? featset_add(&kTable, in, i) : featset_remove(&kTable, in, i);
    if (want == in) {
        out_ok("%s is already %s this image.", r.title, add ? "in" : "out of");
        return 0;
    }
    FeatMask more = (FeatMask)(want & ~in), less = (FeatMask)(in & ~want);
    FeatMask self = (FeatMask)(1u << i);
    char t[160];
    if (add && (more & ~self)) {
        titles((FeatMask)(more & ~self), t, sizeof(t));
        out_info("%s needs %s, which comes too.", r.title, t);
    }
    if (!add && (less & ~self)) {
        titles((FeatMask)(less & ~self), t, sizeof(t));
        out_info("%s cannot work without %s, so it goes too.", t, r.title);
    }

    char tag[64];
    featset_tag(&kTable, want, tag, sizeof(tag));
    char args[128];
    build_args(want, args, sizeof(args));

    // What the release offers: the image with exactly this set, or the nearest
    // one with more, never one holding what is being taken out.
    Pick p{want, add ? (FeatMask)0 : less, 99, 0, "", (RepoEntry *)malloc(sizeof(RepoEntry))};
    if (!p.best) { out_err("Not enough memory."); return 1; }
    if (!update_images(pick_one, &p, unsigned_ok)) { free(p.best); return 1; }

    if (p.best_extra == 99) {
        free(p.best);
        out_err("The release publishes no %s image with that set (%s).", FEATTAB_BOARD,
                tag[0] ? tag : "standard");
        out_multi("  A computer can build it, from a checkout of RPCortex-v2:");
        out_multi("    ./build.sh %s%s", FEATTAB_BOARD, args);
        out_multi("    rpc flash out/rpcortex-v2-%s%s%s.uf2", FEATTAB_BOARD, tag[0] ? "-" : "", tag);
        out_multi("  Files and settings stay as they are.");
        return 1;
    }
    if (p.best_extra) {
        titles((FeatMask)(p.best_mask & ~want), t, sizeof(t));
        out_info("Nothing published has exactly that set; the nearest (%s) also has %s.", p.variant, t);
        out_multi("  %s'./build.sh %s%s' on a computer builds the exact one.%s", C_GRAY,
                  FEATTAB_BOARD, args, C_RESET);
    }
    bool std_img = !strcmp(p.variant, "standard");
    if (!update_can_download_image()) {
        out_info("This board cannot download an image: its filesystem is smaller than one.");
        out_multi("  From a computer: rpc flash rpcortex-v2-%s%s%s.uf2", FEATTAB_BOARD,
                  std_img ? "" : "-", std_img ? "" : p.variant);
        out_multi("  (the release page has it). Files and settings stay as they are.");
        free(p.best);
        return 1;
    }
    if (!strcmp(p.variant, running_variant()) && repo_version_cmp(p.best->ver, RPC_OS_BUILDVER) <= 0) {
        free(p.best);
        out_ok("This image (%s) is already the nearest published one.", p.variant);
        return 0;
    }
    out_multi("  Image     %s (%s, %lu KB)", p.variant, p.best->ver, (unsigned long)(p.best->size / 1024));
    if (repo_version_cmp(p.best->ver, RPC_OS_BUILDVER) > 0)
        out_multi("  This also updates the firmware from %s.", RPC_OS_VERSION);
    out_multi("  It is downloaded and checked now, and installed when the board next restarts.");
    if (!yes && !session_confirm("  Continue?")) { free(p.best); out_info("Nothing changed."); return 0; }

    bool ok = update_fetch_pending(p.best, p.variant);
    free(p.best);
    if (!ok) return 1;
    out_ok("The %s image is ready.", p.variant);
    out_multi("  'sudo reboot' installs it and restarts into it; until then nothing changes.");
    out_multi("  'sudo features cancel' forgets it.");
    return 0;
}

static int cmd_features(int argc, char **argv) {
    const char *sub = argc >= 2 ? argv[1] : "list";
    bool yes = false, unsigned_ok = false;
    const char *name = nullptr;
    for (int k = 2; k < argc; k++) {
        if (!strcmp(argv[k], "--yes") || !strcmp(argv[k], "-y")) yes = true;
        else if (!strcmp(argv[k], "--unsigned")) unsigned_ok = true;
        else if (!name) name = argv[k];
        else { out_err("Unknown option: %s", argv[k]); return 1; }
    }
    if (!strcmp(sub, "list") && !name) { list_features(); return 0; }
    if (!strcmp(sub, "available")) return features_available(unsigned_ok);
    if ((!strcmp(sub, "add") || !strcmp(sub, "remove")) && name)
        return features_change(sub[0] == 'a', name, yes, unsigned_ok);
    if (!strcmp(sub, "cancel")) {
        char pv[32], pver[32];
        if (!update_pending_get(pv, sizeof(pv), pver, sizeof(pver))) { out_ok("Nothing is waiting."); return 0; }
        update_pending_cancel();
        out_ok("Forgot the %s image; this one stays.", pv);
        return 0;
    }
    help_usage("features");
    return (!strcmp(sub, "help") || !strcmp(sub, "--help")) ? 0 : 1;
}

void features_register(void) {
    static const Command c{"features", "what this image has, its sizes, and adding or removing them",
                           cmd_features, nullptr, LEVEL_USER, FORMS_FEATURES};
    cmd_register(&c);
}
