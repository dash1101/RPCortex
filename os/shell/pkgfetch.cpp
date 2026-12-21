// Fetching packages from the repository: `pkg update`, `pkg install <name>`,
// `pkg upgrade` and `pkg certs`.
//
// The half of the package manager that needs a network, split out of
// pkgrepo.cpp, which keeps what works offline (the catalogue: search, info and
// the repository list) and installs a package from a file. In every image: with
// Wi-Fi the download goes over it, and without Wi-Fi through the bridge, when rpc
// or the browser tool on the console offers it (httproute.h, LINK.md). `pkg
// certs` is TLS and lives with it in httptransport.cpp. The design notes on why
// an install goes in the order it does are at the top of pkgrepo.cpp.

#include "command.h"
#include "out.h"
#include "httpfetch.h"
#include "repoindex.h"
#include "storage.h"
#include "sha256.h"
#include "interrupt.h"
#include "pkg.h"
#include "pkgslot.h"
#include "apps.h"
#include "pkgwasm.h"
#include "registry.h"
#include "persist.h"
#include "pkgrepo.h"
#include "kernel.h"
#include "task.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "httproute.h"

// Each install downloads into its own file, named for its task: two installs
// running at once (two SSH sessions, a session and the console) used to share
// one, and each overwrote, then deleted, the other's download (PAR-74).
#define TMP_PKG_DIR    "/os/pkg"
#define TMP_PKG_PREFIX ".download."

static void tmp_pkg_path(char *out, uint32_t cap) {
    snprintf(out, cap, TMP_PKG_DIR "/" TMP_PKG_PREFIX "%d", task_self());
}

// A download left by a task that is gone (faulted, killed, the board lost
// power mid-way) is nobody's: removed before the next install starts. One
// whose task is still running is another install in progress, and kept.
struct StaleCtx { char names[4][32]; int n; };
static void sweep_stale_downloads(void) {
    StaleCtx c{};
    storage_walk(TMP_PKG_DIR, [](void *ctx, const char *name, bool d, uint32_t) {
        StaleCtx *x = (StaleCtx *)ctx;
        const size_t pl = sizeof(TMP_PKG_PREFIX) - 1;
        if (d || strncmp(name, TMP_PKG_PREFIX, pl) != 0 || x->n >= 4) return;
        int pid = atoi(name + pl);
        const TaskInfo *t = pid > 0 ? task_find(pid) : nullptr;
        if (t && t->state != TASK_DONE) return;
        snprintf(x->names[x->n++], sizeof(x->names[0]), "%s", name);
    }, &c);
    // The old shared name, from firmware before this one.
    storage_remove(TMP_PKG_DIR "/.download");
    for (int i = 0; i < c.n; i++) {
        char p[64];
        snprintf(p, sizeof(p), TMP_PKG_DIR "/%s", c.names[i]);
        storage_remove(p);
    }
}

struct DlSink { void *fh; Sha256Ctx sha; };

static int dl_sink(void *ctx, const uint8_t *data, uint32_t len) {
    DlSink *d = (DlSink *)ctx;
    sha256_update(&d->sha, data, len);      // hashed as it streams; never buffered
    return storage_sink_write(d->fh, data, len) ? 0 : -1;
}

static int poll_intr(void *) { return intr_check() ? 1 : 0; }

static void progress(void *, uint64_t got, uint64_t total) {
    static uint64_t last;
    if (got < last) last = 0;
    if (got - last < 4096 && got != total) return;
    last = got;
    out_progress("Downloading", got, total);
}

static void hex_of(const uint8_t *digest, char *out) {
    static const char *h = "0123456789abcdef";
    for (int i = 0; i < 32; i++) { out[i * 2] = h[digest[i] >> 4]; out[i * 2 + 1] = h[digest[i] & 15]; }
    out[64] = 0;
}

// Download `url` to `dest`, returning the hex digest of what arrived.
static bool download(const char *url, const char *dest, char *hex_out, uint64_t *bytes) {
    HttpTransport t;
    HttpVia via = http_route(&t);
    if (!via) { http_no_route(); return false; }
    if (!http_https_ready(url, via)) return false;

    DlSink d{nullptr, {}};
    sha256_init(&d.sha);
    d.fh = storage_open_sink(dest);
    if (!d.fh) { out_err("Could not write to %s.", dest); return false; }

    FetchOpts o{};
    o.poll = poll_intr;
    o.progress = progress;
    uint32_t room = storage_free_bytes();
    o.max_bytes = room > 8192 ? room - 8192 : 1;

    FetchResult r{};
    bool good = http_fetch(&t, url, dl_sink, &d, &o, &r);
    if (!storage_close_sink(d.fh) && good) { good = false; r.error = FETCH_ERR_SINK; }
    out_progress_done();

    if (!good) {
        storage_remove(dest);
        // A transport failure on its own says almost nothing. What the
        // connection actually managed (or the bridge's host said) is what
        // points at the cause.
        http_report_failure(&r);
        return false;
    }
    uint8_t digest[32];
    sha256_final(&d.sha, digest);
    hex_of(digest, hex_out);
    *bytes = r.bytes;
    return true;
}

struct UpdCtx { int ok; int failed; uint32_t total; };

static bool update_one(void *ctx, const char *url, int index) {
    UpdCtx *u = (UpdCtx *)ctx;
    char path[40]; cache_path(index, path, sizeof(path));

    out_info("%s", url);
    char hex[65]; uint64_t n = 0;
    if (!download(url, path, hex, &n)) { u->failed++; return true; }

    uint32_t len = 0;
    char *buf = (char *)malloc(INDEX_MAX);
    uint32_t got = buf ? storage_read_file(path, (uint8_t *)buf, INDEX_MAX - 1) : 0;
    if (buf) buf[got] = 0;
    len = got;
    uint32_t count = buf ? repo_walk(buf, len, nullptr, nullptr) : 0;
    int format = buf ? repo_index_format(buf, len) : 0;
    free(buf);
    // A list written for newer firmware still reads (an entry is skipped only
    // when it cannot be honoured), but it may describe more than this firmware
    // can act on. Said here, once, rather than discovered package by package.
    if (format > REPO_FORMAT_KNOWN)
        out_warn("  list format %d is newer than this firmware reads (%d); update it to see everything.",
                 format, REPO_FORMAT_KNOWN);

    if (count == 0) {
        // Keeping an unreadable list would make every later command fail with a
        // confusing "not found" instead of pointing here.
        storage_remove(path);
        out_warn("  nothing readable at this repo");
        u->failed++;
        return true;
    }
    out_ok("  %lu package%s", (unsigned long)count, count == 1 ? "" : "s");
    u->ok++;
    u->total += count;
    return true;
}

void stock_index_fetched(void);         // shell/stock.cpp

int pkg_fetch_update(void) {
    out_info("Fetching package lists...");
    UpdCtx u{0, 0, 0};
    repo_each(update_one, &u);

    if (u.ok == 0) { out_err("No package list could be fetched."); return 1; }
    stock_index_fetched();               // the cache is no longer the firmware's copy
    out_ok("%lu package%s from %d repo%s.%s", (unsigned long)u.total,
           u.total == 1 ? "" : "s", u.ok, u.ok == 1 ? "" : "s",
           u.failed ? "  Some repos failed." : "");
    return 0;
}

// One attempt: find the package in the cached list, download it, check it
// against the list, install it. INSTALL_STALE when the download does not match
// the list and this is not the last try, so the caller can refresh the list.
enum { INSTALL_STALE = 2 };

static bool replaced_here(const RepoEntry *e, char *first, size_t cap);
static void retire_replaced(const RepoEntry *e);

// An entry that replaces something installed here (`pkg install phylaxd1` where
// novad1 is, or `pkg upgrade` moving the board across) is decided here, from the
// entry as this attempt found it, so a list fetched again because the old one
// predated the entry decides the same way. When the old package is in the way
// (pkg_replace_order) it is taken out after the download has been proved and
// before the install, by pkg_install_in_place_of; whatever else the entry
// replaces is retired once it is in.
static int fetch_install_once(const char *name, bool last_try) {
    // The repository's wasm is a package, for the boards that load one.
    if (RPC_WASM_BUILTIN && !strcmp(name, "wasm")) {
        out_ok("The WebAssembly runtime is built into this firmware; there is nothing to install.");
        return 0;
    }
    char *buf; uint32_t len;
    if (!require_index(&buf, &len)) return 1;
    free(buf);
    RepoEntry e;
    if (!find_in_any_repo(name, &e)) {
        // The list may be older than the package: one published after this
        // firmware was built, or after the last `pkg update`. Fetch it once.
        if (!last_try) {
            out_info("'%s' is not in this board's package list; fetching the latest.", name);
            return INSTALL_STALE;
        }
        out_err("No package called '%s'.", name);
        out_multi("  'pkg search' lists what is available.");
        return 1;
    }

    char old_here[REPO_NAME_MAX];
    const char *in_place_of = nullptr;
    bool retire_after = false;
    if (e.replaces[0] && !e.parts[0] && replaced_here(&e, old_here, sizeof(old_here))) {
        out_info("%s replaces %s", e.name, e.replaces);
        PkgReplaceIn ri{ pkg_holds_slot(old_here), apps_resident(old_here), apps_busy_pid(old_here) >= 0 };
        if (pkg_replace_order(ri) == PKG_REPLACE_OLD_FIRST) {
            out_info("%s is in use here; it is removed once %s has downloaded.", old_here, e.name);
            in_place_of = old_here;
        }
        retire_after = true;
    }

    // Refuse what cannot run here BEFORE spending a download on it. A package
    // for the other architecture loads happily and then executes instructions
    // this chip does not have.
    //
    // A package lists a build per target and this board downloads one: its
    // own processor's, else the portable armv6m one, else WebAssembly
    // (repo_pick_build). Only that build is ever stored here. Host-tested
    // (repoindex_test, on the format 3 index); downloading an armv8m build by
    // name on a board is DEVICE-UNCONFIRMED until the repository publishes one.
    RepoBuild b;
    if (!repo_pick_build(&e, MY_ARCH, arch_runs_here(e.arch), &b)) {
        // The list may predate a build for this board (a WebAssembly one added
        // for the ESP32-S3, say): fetch it once before saying no.
        if (!last_try) {
            out_info("No build of '%s' for this board in its package list; fetching the latest.", name);
            return INSTALL_STALE;
        }
        out_err("%s is built for %s; this board is %s.", e.name, e.arch, MY_ARCH);
        out_multi("  A package can list several architectures, or target one deliberately.");
        return 1;
    }
    // And what it needs of the firmware: a newer RPCortex, a newer package API,
    // a feature this image was built without. Said now, rather than after the
    // download, as "Not a valid package" or a command that fails at its first call.
    {
        char why[REPO_NEEDS_MAX];
        PkgCompat pc = repo_compat(&e, &b, why, sizeof(why));
        if (pc != PKGCOMPAT_OK) { repo_compat_explain(&e, pc, why); return 1; }
    }

    // A WebAssembly app needs the runtime that runs it. From the repository it
    // comes along, as a dependency would: asking for 'hello' and being told to
    // go and install something else first is not what anybody asked for.
    if (!strcmp(b.target, "wasm") && strcmp(e.name, "wasm") != 0 && !pkg_wasm_runtime_installed()) {
        out_info("%s is a WebAssembly app; installing 'wasm', which runs it, first.", e.name);
        int r = fetch_install_once("wasm", last_try);
        if (r != 0) return r;
    }

    out_info("Installing %s %s", e.name, e.ver);
    sweep_stale_downloads();
    char TMP_PKG[40];
    tmp_pkg_path(TMP_PKG, sizeof(TMP_PKG));
    char hex[65]; uint64_t got = 0;
    if (!download(b.url, TMP_PKG, hex, &got)) { storage_remove(TMP_PKG); return 1; }

    // The hash is what makes this an install rather than a hope. TLS proved who
    // served the bytes; this proves they are the bytes the index describes.
    if (b.sha256[0]) {
        if (strcmp(hex, b.sha256) != 0) {
            storage_remove(TMP_PKG);
            if (!last_try) {
                // Most likely the list here is older than the repository: a
                // package was updated since it was fetched, or this is the
                // catalogue the image shipped with. Said once, then fixed.
                out_warn("The package list here is out of date for %s; fetching the current one.", e.name);
                return INSTALL_STALE;
            }
            out_err("Checksum mismatch - the download does not match the index.");
            out_multi("  expected  %s", b.sha256);
            out_multi("  received  %s", hex);
            out_multi("  Nothing was installed. The repository may be changing; try again shortly.");
            return 1;
        }
        out_ok("Checksum verified.");
    } else {
        // Loud, because silently installing an unverified package is exactly
        // the habit this design exists to avoid.
        out_warn("The index publishes no checksum for this package.");
        out_multi("  Installed unverified - only the transport was authenticated.");
    }

    bool installed = in_place_of ? pkg_install_in_place_of(TMP_PKG, in_place_of, /*quiet*/true)
                                 : pkg_install_file(TMP_PKG, /*quiet*/true, /*consume*/true);
    if (!installed) {
        // Verified, and refused only because memory is in pieces around what is
        // running: kept, and installed at the next start before anything loads.
        if (pkg_install_failed_for_memory() && pkg_at_boot_queue(TMP_PKG, e.name, e.ver)) {
            out_info("%s %s is kept and installs at the next restart, before the", e.name, e.ver);
            out_multi("  services start. 'sudo reboot' does it now; 'sudo pkg remove %s'", e.name);
            out_multi("  cancels it. Until then the copy installed now keeps working.");
            return PKG_FETCH_AT_BOOT;
        }
        storage_remove(TMP_PKG);
        out_err("The package downloaded but would not install.");
        return 1;
    }
    storage_remove(TMP_PKG);
    out_ok("Installed %s %s (%lu bytes, %s).", e.name, e.ver, (unsigned long)got, b.target);
    if (retire_after) retire_replaced(&e);
    return 0;
}

// A group is a name for several packages (comet is comet-web, comet-search and
// comet-ask, which load apart). Copies its parts, comma separated, into `out`; false
// when `name` is not a group, or is not in the list at all.
static bool group_parts(const char *name, char *out, size_t cap) {
    RepoEntry e;
    if (!find_in_any_repo(name, &e) || !e.parts[0] || strlen(e.parts) >= cap) return false;
    strcpy(out, e.parts);
    return true;
}

// One package by name, refreshing the list once if it disagrees with the repository.
static int install_with_refresh(const char *name, int first) {
    for (int attempt = first; attempt < 2; attempt++) {
        int rc = fetch_install_once(name, /*last_try*/ attempt == 1);
        if (rc != INSTALL_STALE) return rc;
        // A list that disagrees with the repository: fetch it and try once
        // more. A fresh board used to stop here with "Checksum mismatch", from
        // the catalogue its image shipped with, about a package that had been
        // updated since.
        if (pkg_fetch_update() != 0) return 1;
    }
    return 1;
}

int pkg_fetch_install(const char *name) {
    // No list yet (a new board, or one that has never run `pkg update`): fetch
    // it first rather than send the person away to type another command.
    int first = 0;
    {
        char path[40]; cache_path(0, path, sizeof(path));
        bool is_dir = false; uint32_t size = 0;
        if (!storage_stat(path, &is_dir, &size) || is_dir || !size) {
            out_info("No package list yet; fetching it first.");
            if (pkg_fetch_update() != 0) return 1;
            first = 1;                   // just fetched: no second fetch below
        }
    }
    // A group installs each of its parts, one after the other and not nested, so a
    // part that cannot run on this board is said and the rest still install. A part
    // that is itself a group is refused: one level is all there is.
    char parts[REPO_NEEDS_MAX];
    if (group_parts(name, parts, sizeof(parts))) {
        out_info("%s is %s.", name, parts);
        int worst = 0;
        const char *p = parts;
        while (*p) {
            const char *c = strchr(p, ',');
            size_t n = c ? (size_t)(c - p) : strlen(p);
            char part[REPO_NAME_MAX];
            if (n && n < sizeof(part)) {
                memcpy(part, p, n); part[n] = 0;
                char inner[REPO_NEEDS_MAX];
                if (!strcmp(part, name) || group_parts(part, inner, sizeof(inner))) {
                    out_err("%s lists %s, which is a group; a group cannot hold one.", name, part);
                    worst = 1;
                } else {
                    int rc = install_with_refresh(part, first);
                    if (rc) worst = rc;
                }
            }
            if (!c) break;
            p = c + 1;
        }
        return worst;
    }
    // Asked for by name on a board that has what it replaces (`pkg install
    // phylaxd1` where novad1 is), fetch_install_once makes the same move `pkg
    // upgrade` does, rather than put a second copy beside the first to fight it
    // for the slot and the names.
    return install_with_refresh(name, first);
}

struct UpCtx { int found; int done; int failed; int later; };

static void count(UpCtx *u, int rc) {
    if (rc == 0) u->done++;
    else if (rc == PKG_FETCH_AT_BOOT) u->later++;
    else u->failed++;
}

// Whether the installed copy is byte-for-byte what the index describes.
//
// Version numbers are the normal signal, and they miss one real case: a package
// REBUILT without its version changing. That is not a corner case during
// development, it is what happens every time — and the symptom is a repo
// serving new bytes while `pkg upgrade` reports everything up to date, with no
// way to tell from the device that the two disagree.
//
// Hashing the installed file costs one read of a few KB and only happens for
// packages whose version already matched, so it is off the common path.
static bool installed_matches(const char *name, const char *want_hex) {
    if (!want_hex || !want_hex[0]) return true;      // nothing published to compare

    char path[48];
    snprintf(path, sizeof(path), "/os/pkg/%s.app", name);

    // Whole file in one read. A package is a few KB against a heap with
    // hundreds free, and the alternative is a chunked reader this is the only
    // caller of.
    #define PKG_HASH_MAX 65536
    uint8_t *buf = (uint8_t *)malloc(PKG_HASH_MAX);
    if (!buf) return true;                            // cannot check: do not nag

    uint32_t n = storage_read_file(path, buf, PKG_HASH_MAX);
    if (n == 0) { free(buf); return true; }           // no file to compare

    Sha256Ctx c; sha256_init(&c);
    sha256_update(&c, buf, n);
    free(buf);

    uint8_t dg[SHA256_DIGEST_LEN];
    sha256_final(&c, dg);
    char hex[65];
    for (int i = 0; i < SHA256_DIGEST_LEN; i++) {
        static const char *H = "0123456789abcdef";
        hex[i * 2]     = H[dg[i] >> 4];
        hex[i * 2 + 1] = H[dg[i] & 15];
    }
    hex[64] = 0;
    return strcmp(hex, want_hex) == 0;
}

// The names in e->replaces that are installed here, one at a time.
static bool replaced_here(const RepoEntry *e, char *first, size_t cap) {
    const char *p = e->replaces;
    while (*p) {
        const char *c = strchr(p, ',');
        size_t n = c ? (size_t)(c - p) : strlen(p);
        while (n && *p == ' ') { p++; n--; }
        if (n && n < cap) {
            char name[REPO_NAME_MAX];
            if (n < sizeof(name)) {
                memcpy(name, p, n); name[n] = 0;
                char v[24];
                if (pkg_installed_version(name, v, sizeof(v))) { snprintf(first, cap, "%s", name); return true; }
            }
        }
        if (!c) break;
        p = c + 1;
    }
    return false;
}

// Remove what `e` replaces, once `e` itself is installed.
static void retire_replaced(const RepoEntry *e) {
    char old[REPO_NAME_MAX];
    while (replaced_here(e, old, sizeof(old))) {
        out_info("removing %s, now part of %s", old, e->name);
        if (!pkg_uninstall(old)) { out_warn("could not remove %s", old); break; }
    }
}

// Install `e`, which replaces something installed here, then retire what it replaces.
// In which order is fetch_install_once's to decide (pkg_replace_order): usually the
// new one first, so a failed download leaves the board as it was.
static void replace_old(UpCtx *u, const RepoEntry *e) {
    char old[REPO_NAME_MAX];
    if (!replaced_here(e, old, sizeof(old))) return;
    RepoBuild b;
    if (repo_pick_build(e, MY_ARCH, arch_runs_here(e->arch), &b)) {
        char why[REPO_NEEDS_MAX];
        PkgCompat pc = repo_compat(e, &b, why, sizeof(why));
        if (pc != PKGCOMPAT_OK) {
            char t[REPO_NEEDS_MAX + 24];
            repo_compat_tag(pc, why, t, sizeof(t));
            out_multi("  %s replaces %s but waits: it %s (this board: %s).", e->name, old, t, RPC_OS_BUILDVER);
            return;
        }
    } else {
        return;                                       // no build for this board: leave the old one
    }
    u->found++;
    count(u, install_with_refresh(e->name, 0));
}

static bool upgrade_cb(void *ctx, const RepoEntry *e) {
    UpCtx *u = (UpCtx *)ctx;
    char have[24];
    if (!pkg_installed_version(e->name, have, sizeof(have))) {
        // Not installed. But a board that has a package this one replaces is offered it:
        // browse became comet-web, and ask and websearch became comet-ask and comet-search.
        if (e->replaces[0]) replace_old(u, e);
        return true;
    }
    // Installed, and something it replaces is still here too: comet-web put in by
    // hand next to browse. The old one goes, as it would have if upgrade had installed
    // the new one; otherwise it stays on the board, unmaintained, for good.
    if (e->replaces[0]) retire_replaced(e);

    // Installed, and another entry replaces it (novad1, with phylaxd1 listed): that
    // entry moves the board across, so upgrading this one first only downloads a
    // package about to be removed, and its new copy, loaded, is what the move then
    // has to stop. Upgraded as usual when the replacement cannot run here yet (a
    // newer RPCortex, say), since then it stays.
    {
        RepoEntry r;
        RepoBuild rb;
        char why[REPO_NEEDS_MAX];
        if (find_replacement_in_any_repo(e->name, &r) &&
            repo_pick_build(&r, MY_ARCH, arch_runs_here(r.arch), &rb) &&
            repo_compat(&r, &rb, why, sizeof(why)) == PKGCOMPAT_OK)
            return true;
    }

    bool newer = repo_version_cmp(e->ver, have) > 0;
    if (!newer) {
        // Same version. Rebuilt, or genuinely identical? Compared with the build
        // this board would install, not the entry's own url: on an RP2350 that
        // is the armv8m build, and comparing it with the armv6m one would
        // reinstall it on every upgrade.
        RepoBuild b;
        if (!repo_pick_build(e, MY_ARCH, arch_runs_here(e->arch), &b)) return true;
        if (installed_matches(e->name, b.sha256)) return true;
        u->found++;
        out_info("%s %s - rebuilt, the installed copy differs", e->name, e->ver);
        count(u, pkg_fetch_install(e->name));
        return !intr_check();
    }

    // A newer version this firmware cannot run stays offered but is not fetched:
    // downloading it only to have it refused would repeat at every upgrade.
    {
        RepoBuild b;
        char why[REPO_NEEDS_MAX];
        if (repo_pick_build(e, MY_ARCH, arch_runs_here(e->arch), &b)) {
            PkgCompat pc = repo_compat(e, &b, why, sizeof(why));
            if (pc != PKGCOMPAT_OK) {
                char t[REPO_NEEDS_MAX + 24];
                repo_compat_tag(pc, why, t, sizeof(t));
                out_multi("  %s %s -> %s waits: it %s (this board: %s).", e->name, have, e->ver, t, RPC_OS_BUILDVER);
                return true;
            }
        }
    }
    u->found++;
    out_info("%s %s -> %s", e->name, have, e->ver);
    count(u, pkg_fetch_install(e->name));
    return !intr_check();
}

int pkg_fetch_upgrade(void) {
    char *buf; uint32_t len;
    if (!require_index(&buf, &len)) return 1;
    free(buf);
    UpCtx u{0, 0, 0, 0};
    walk_all_repos(upgrade_cb, &u);
    if (!u.found) { out_ok("Everything is up to date."); return 0; }
    if (u.later) out_ok("%d upgraded, %d at the next restart, %d failed.", u.done, u.later, u.failed);
    else         out_ok("%d upgraded, %d failed.", u.done, u.failed);
    return u.failed ? 1 : 0;
}
