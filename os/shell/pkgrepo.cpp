// Installing packages from the repo — the half of the package manager v1 had
// and v2 did not.
//
// `pkg install <file>` already existed, which is a different and much smaller
// thing: it assumed the package was somehow already on the device. This is the
// part that makes `pkg install greet` mean something.
//
// The order of operations is the whole design, and it is chosen so that no
// failure leaves a half-installed package behind:
//
//   1. resolve the name in the cached index
//   2. check it can run here at all (arch, ABI) BEFORE spending a download
//   3. stream it to a temp file, never into RAM
//   4. verify the SHA-256 against what the index published
//   5. only then install
//
// Step 4 is the one that matters most. TLS proves who served the file; the hash
// proves the file is the one the index describes, which is a different claim and
// the one that protects against a repo serving a corrupt or swapped artifact.
// Without it "it downloaded successfully" only means bytes arrived.
//
// TWO FILES. This one is the half that works offline: the cached catalogue
// (`pkg search`, `pkg info`), the list of repositories, and the dispatch that
// sends `pkg install <path>` to the local installer. Everything that needs a
// network (update, install by name, upgrade, certs) is in pkgfetch.cpp, which
// an image built without Wi-Fi leaves out; net_off.cpp answers for it there,
// and a package can still be installed from a file copied onto the device.

#include "command.h"
#include "out.h"
#include "repoindex.h"
#include "storage.h"
#include "pkg.h"
#include "registry.h"
#include "persist.h"
#include "pkgrepo.h"
#include "apps.h"
#include "pkgwasm.h"
#include "imagefeatures.h"
#include "kernel.h"
#include "rpc_app.h"

#include <stdio.h>
#include <string.h>
#include "path.h"
#include "session.h"
#include "sudo.h"

const char *fs_cwd(void);
#include <stdlib.h>

// The repo list lives in the registry, one URL per comma-separated entry, so
// it survives a reboot and is editable without a filesystem format. A device
// with none configured falls back to the official one rather than being unable
// to install anything.
#define REPO_KEY      "Pkg.Repos"
#define REPO_DEFAULT  "https://raw.githubusercontent.com/dash1101/RPCortex-repo/main/repo-v2/index.json"
#define CACHE      "/os/pkg/repo.json"

// One architecture, or several separated by commas.
//
// A package author chooses: build for one board and say so, or build fat and
// serve every target from one artifact. Both are legitimate, so the field is a
// LIST — "armv6m" and "armv6m,xtensa,riscv32" are equally valid, and the second
// is what a fat package publishes.
//
// Compatibility within ARM is one-way, and getting it backwards would be
// expensive in both directions. ARMv8-M Baseline is a superset of ARMv6-M, so
// an armv6m package runs correctly on an RP2350 — refusing it would stop one
// binary serving both boards for no reason. The reverse is a real fault: armv8m
// code on an RP2040 executes instructions the chip does not have, so it is
// refused up front rather than allowed to fault later with nothing pointing at
// the cause.
static bool arch_one_runs_here(const char *a, size_t n) {
    if (n == strlen(MY_ARCH) && !strncmp(a, MY_ARCH, n)) return true;
    // WebAssembly runs on every board, through the wasm package; pkg says so
    // at install if that package is missing.
    if (n == 4 && !strncmp(a, "wasm", 4)) return true;
#if !PICO_RP2040 && !defined(ESP_PLATFORM)
    if (n == 6 && !strncmp(a, "armv6m", 6)) return true;    // baseline runs on v8-M
#endif
    return false;
}

PkgCompat repo_compat(const RepoEntry *e, const RepoBuild *b, char *what, size_t cap) {
    PkgHost h = { RPC_OS_BUILDVER, RPC_API_MAJOR, RPC_API_MINOR, features_list() };
    // The index's abi describes the entry's own url; another build's header is
    // the loader's to check.
    bool base = b && !strcmp(b->url, e->url);
    return pkgcompat_check(e, base, &h, what, cap);
}

void repo_compat_explain(const RepoEntry *e, PkgCompat c, const char *what) {
    if (c == PKGCOMPAT_NEEDS_OS) {
        out_err("%s %s needs RPCortex %s or later; this board runs %s.", e->name, e->ver, what, RPC_OS_BUILDVER);
        out_multi("  Update the firmware first ('update check' says how on this board), then install it.");
    } else if (c == PKGCOMPAT_NEEDS_API) {
        out_err("%s %s is built for package API %s; this firmware has %d.%d.", e->name, e->ver, what,
                RPC_API_MAJOR, RPC_API_MINOR);
        out_multi("  Update the firmware first ('update check' says how on this board), then install it.");
    } else if (c == PKGCOMPAT_NEEDS_FEATURE) {
        out_err("%s needs '%s', which this image was built without.", e->name, what);
#if defined(ESP_PLATFORM)
        out_multi("  No ESP32-S3 image has it yet.");
#else
        out_multi("  'sudo features add %s' switches to a published image with it.", what);
#endif
    }
}

void repo_compat_tag(PkgCompat c, const char *what, char *out, size_t cap) {
    if (c == PKGCOMPAT_NEEDS_OS)           snprintf(out, cap, "needs %s", what);
    else if (c == PKGCOMPAT_NEEDS_API)     snprintf(out, cap, "needs newer firmware");
    else if (c == PKGCOMPAT_NEEDS_FEATURE) snprintf(out, cap, "needs %s", what);
    else if (cap) out[0] = 0;
}

bool arch_runs_here(const char *arch) {
    if (!arch || !arch[0]) return true;              // unstated: allow, as v1 did
    for (const char *p = arch; *p; ) {
        while (*p == ' ') p++;
        const char *e = strchr(p, ',');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        while (n && p[n - 1] == ' ') n--;            // tolerate "a, b"
        if (n && arch_one_runs_here(p, n)) return true;
        if (!e) break;
        p = e + 1;
    }
    return false;
}

// --- helpers ----------------------------------------------------------------

// Each repo's cache is its own file, so one unreachable repo does not discard
// what the others published.
void cache_path(int index, char *out, size_t cap) {
    if (index == 0) snprintf(out, cap, "%s", CACHE);
    else            snprintf(out, cap, "/os/pkg/repo%d.json", index);
}

static char *load_cache(uint32_t *len) {
    char *buf = (char *)malloc(INDEX_MAX);
    if (!buf) return nullptr;
    uint32_t n = storage_read_file(CACHE, (uint8_t *)buf, INDEX_MAX - 1);
    if (n == 0) { free(buf); return nullptr; }
    buf[n] = 0;
    *len = n;
    return buf;
}

bool require_index(char **buf, uint32_t *len) {
    *buf = load_cache(len);
    if (*buf) return true;
    out_err("No package list. Run 'pkg update' first.");
    return false;
}

// Search every cached repo in order, so a package from the second one is found
// as readily as one from the first. Earlier repos win a name collision, which
// makes the list an explicit priority order rather than an accident.
bool find_in_any_repo(const char *name, RepoEntry *out) {
    for (int i = 0; i < 8; i++) {
        char path[40]; cache_path(i, path, sizeof(path));
        char *buf = (char *)malloc(INDEX_MAX);
        if (!buf) return false;
        uint32_t n = storage_read_file(path, (uint8_t *)buf, INDEX_MAX - 1);
        if (n == 0) { free(buf); continue; }
        buf[n] = 0;
        bool hit = repo_find(buf, n, name, out);
        free(buf);
        if (hit) return true;
    }
    return false;
}

// The entry that replaced `name` (a rename: novad1 is phylaxd1), from the first
// cached repository that has one. repo_find_replacement says what counts.
bool find_replacement_in_any_repo(const char *name, RepoEntry *out) {
    for (int i = 0; i < 8; i++) {
        char path[40]; cache_path(i, path, sizeof(path));
        char *buf = (char *)malloc(INDEX_MAX);
        if (!buf) return false;
        uint32_t n = storage_read_file(path, (uint8_t *)buf, INDEX_MAX - 1);
        if (n == 0) { free(buf); continue; }
        buf[n] = 0;
        bool hit = repo_find_replacement(buf, n, name, out);
        free(buf);
        if (hit) return true;
    }
    return false;
}

// Walk every cached repo's entries.
void walk_all_repos(RepoEntryFn cb, void *ctx) {
    for (int i = 0; i < 8; i++) {
        char path[40]; cache_path(i, path, sizeof(path));
        char *buf = (char *)malloc(INDEX_MAX);
        if (!buf) return;
        uint32_t n = storage_read_file(path, (uint8_t *)buf, INDEX_MAX - 1);
        if (n) { buf[n] = 0; repo_walk(buf, n, cb, ctx); }
        free(buf);
    }
}

// --- subcommands ------------------------------------------------------------

// Walk the configured repos, calling cb for each URL.
int repo_each(RepoUrlFn cb, void *ctx) {
    const char *list = reg_get(REPO_KEY, REPO_DEFAULT);
    if (!list[0]) list = REPO_DEFAULT;
    int n = 0;
    char url[REPO_URL_MAX];
    for (const char *p = list; *p; ) {
        while (*p == ' ' || *p == ',') p++;
        if (!*p) break;
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        while (len && p[len - 1] == ' ') len--;
        if (len && len < sizeof(url)) {
            memcpy(url, p, len); url[len] = 0;
            if (cb && !cb(ctx, url, n)) return n + 1;
            n++;
        }
        if (!e) break;
        p = e + 1;
    }
    return n;
}

// --- repo management --------------------------------------------------------

static bool print_repo(void *, const char *url, int index) {
    out_multi("  %d. %s", index + 1, url);
    return true;
}

static int do_repo(int argc, char **argv) {
    if (argc < 3 || !strcmp(argv[2], "list")) {
        out_info("Package repositories:");
        if (repo_each(print_repo, nullptr) == 0) out_multi("  (none)");
        out_multi("  'pkg repo add <url>' / 'pkg repo remove <url|number>'");
        return 0;
    }

    const char *list = reg_get(REPO_KEY, REPO_DEFAULT);
    char buf[REG_VAL_MAX];

    if (!strcmp(argv[2], "add")) {
        if (argc < 4) { out_multi("Usage: pkg repo add <url>"); return 1; }
        if (strncmp(argv[3], "http://", 7) && strncmp(argv[3], "https://", 8)) {
            out_err("A repo URL must begin with http:// or https://");
            return 1;
        }
        if (strstr(list, argv[3])) { out_ok("Already listed."); return 0; }
        int n = snprintf(buf, sizeof(buf), "%s%s%s", list, list[0] ? "," : "", argv[3]);
        if (n < 0 || (unsigned)n >= sizeof(buf)) {
            out_err("The repo list is full. Remove one first.");
            return 1;
        }
        reg_set(REPO_KEY, buf);
        persist_save_registry();
        out_ok("Added. Run 'pkg update' to fetch it.");
        return 0;
    }

    if (!strcmp(argv[2], "remove")) {
        if (argc < 4) { out_multi("Usage: pkg repo remove <url|number>"); return 1; }
        // A number, because typing a full URL to delete it is unkind.
        int want = atoi(argv[3]);
        char work[REG_VAL_MAX]; snprintf(work, sizeof(work), "%s", list);
        buf[0] = 0;
        int i = 0, removed = 0;
        for (char *p = strtok(work, ","); p; p = strtok(nullptr, ",")) {
            i++;
            if ((want > 0 && i == want) || !strcmp(p, argv[3])) { removed++; continue; }
            if (buf[0]) strncat(buf, ",", sizeof(buf) - strlen(buf) - 1);
            strncat(buf, p, sizeof(buf) - strlen(buf) - 1);
        }
        if (!removed) { out_err("No such repo."); return 1; }
        reg_set(REPO_KEY, buf);
        persist_save_registry();
        out_ok("Removed.");
        return 0;
    }

    out_multi("Usage: pkg repo list | add <url> | remove <url|number>");
    return 1;
}

struct ListCtx { const char *q; int shown; };

static bool list_cb(void *ctx, const RepoEntry *e) {
    ListCtx *c = (ListCtx *)ctx;
    if (c->q) {
        // Match either the name or the description, case-insensitively.
        char ln[REPO_NAME_MAX + REPO_DESC_MAX];
        snprintf(ln, sizeof(ln), "%s %s", e->name, e->desc);
        for (char *p = ln; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;
        char q[64];
        snprintf(q, sizeof(q), "%s", c->q);
        for (char *p = q; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;
        if (!strstr(ln, q)) return true;
    }
    // Diagnostics and examples are marked in the listing rather than hidden
    // from it. They are genuinely useful — probe is how the last four bugs were
    // found — but somebody scanning for something to install should be able to
    // see at a glance which ones are there to prove the OS works.
    const char *tag = "";
    if      (e->kind[0] == 't') tag = "  [test]";
    else if (e->kind[0] == 'e') tag = "  [example]";
    // One that has no build this board can run says so here, rather than at
    // install time (the same choice pkg install makes, repo_pick_build).
    RepoBuild b{};
    if (RPC_WASM_BUILTIN && !strcmp(e->name, "wasm")) tag = "  [built in]";
    else if (!repo_pick_build(e, MY_ARCH, arch_runs_here(e->arch), &b)) tag = "  [not for this board]";
    char need[40], why[REPO_NEEDS_MAX];
    if (!*tag || tag[3] == 't' || tag[3] == 'e') {      // a test or example can still need something
        PkgCompat pc = repo_compat(e, &b, why, sizeof(why));
        if (pc != PKGCOMPAT_OK && b.url[0]) {
            char t[REPO_NEEDS_MAX + 24];
            repo_compat_tag(pc, why, t, sizeof(t));
            snprintf(need, sizeof(need), "  [%s]", t);
            tag = need;
        }
    }
    out_multi("  %s%-14s%s %-8s %s%s", C_CYAN, e->name, C_RESET, e->ver, e->desc, tag);
    c->shown++;
    return true;
}

static int do_search(const char *query) {
    char *buf; uint32_t len;
    if (!require_index(&buf, &len)) return 1;
    free(buf);                       // only needed to prove a list exists
    ListCtx c{query, 0};
    out_info(query ? "Matching packages:" : "Available packages:");
    walk_all_repos(list_cb, &c);
    if (!c.shown) { out_warn("Nothing matched '%s'.", query ? query : ""); return 1; }
    return 0;
}

// What to type to run an installed package: its commands, or for a WebAssembly
// app its own name. Nothing printed for a package that is not installed.
static void info_commands(const char *name) {
    char cmds[160];
    if (apps_commands_of(name, cmds, sizeof(cmds)))
        out_multi("  Commands %s", cmds);
    else if (pkg_wasm_installed(name))
        out_multi("  Commands %s  (a WebAssembly app)", name);
}

static int do_info(const char *name) {
    RepoEntry e;
    char *buf; uint32_t len;
    bool listed = false;
    buf = load_cache(&len);                  // quietly: an installed package needs no list
    if (buf) { free(buf); listed = find_in_any_repo(name, &e); }
    char installed[24];
    bool have = pkg_installed_version(name, installed, sizeof(installed));
    if (!listed) {
        if (!have && !buf && !require_index(&buf, &len)) return 1;   // says to run pkg update
        if (!have) { out_err("No package called '%s'.", name); return 1; }
        // Installed from a file, or from a repository no longer configured.
        out_info("%s %s", name, installed);
        out_multi("  Installed here; no repository lists it.");
        info_commands(name);
        return 0;
    }

    out_info("%s %s", e.name, e.ver);
    if (e.desc[0])   out_multi("  %s", e.desc);
    if (e.author[0]) out_multi("  Author   %s", e.author);
    RepoBuild b;
    bool runs = repo_pick_build(&e, MY_ARCH, arch_runs_here(e.arch), &b);
    if (e.arch[0])   out_multi("  Arch     %s%s", e.arch, runs ? "" : "  (not this board)");
    if (runs && e.builds[0])
        out_multi("  Build    %s for this board, of several", b.target);
    if (e.abi[0])    out_multi("  ABI      %s", e.abi);
    if (e.minos[0])  out_multi("  Needs    RPCortex %s or later (this board: %s)", e.minos, RPC_OS_BUILDVER);
    if (e.needs[0])  out_multi("  Needs    %s (this image: %s)", e.needs, features_list());

    uint32_t size = runs ? b.size : e.size;
    if (size)        out_multi("  Size     %lu bytes", (unsigned long)size);
    out_multi("  Verified %s", (runs ? b.sha256 : e.sha256)[0] ? "yes, SHA-256"
                                                             : "NO - the index publishes no hash");

    if (pkg_installed_version(e.name, installed, sizeof(installed))) {
        int c = repo_version_cmp(e.ver, installed);
        if (c > 0) out_multi("  Installed %s - an update is available", installed);
        else       out_multi("  Installed %s - up to date", installed);
        info_commands(e.name);
    } else if (runs && !strcmp(b.target, "wasm")) {
        out_multi("  Commands %s, once installed", e.name);
    } else {
        out_multi("  Commands listed here once it is installed ('sudo pkg install %s').", e.name);
    }
    return 0;
}

// --- entry ------------------------------------------------------------------

// A path, or a bare file name with a package's extension (`pkg install
// hello.wasm` in the directory it is in); anything else is a name in the repo.
// `pkg install <old name>` for a package that was renamed (an entry's `replaces`
// lists it: novad1 became phylaxd1). Installing the old one would put a second
// copy beside the new one, fighting it for the flash slot and the command names,
// so the person is offered the new one instead, and nothing else. Where nobody
// can be asked (a script, a service, link's EXEC from RPC Studio) or with -y,
// the new one is installed and the notice still printed.
//
// Writes the name to install into `out` and returns true; false when the person
// said no, and nothing is to be installed.
static bool resolve_renamed(const char *name, bool assume_yes, char *out, size_t cap) {
    snprintf(out, cap, "%s", name);
    RepoEntry r;
    if (!find_replacement_in_any_repo(name, &r)) return true;
    char shown[32];
    repo_display_name(&r, shown, sizeof(shown));
    out_info("%s was renamed: it is %s (%s) now.", name, shown, r.name);
    if (!assume_yes && sudo_can_ask() == SUDO_CAN_ASK) {
        char q[64], ans[8];
        snprintf(q, sizeof(q), "Install %s instead? [Y/n]", r.name);
        ans[0] = 0;
        session_prompt(q, ans, sizeof(ans), false);
        if (!repo_answer_yes(ans)) {
            out_info("Nothing was installed.");
            out_multi("  'pkg info %s' says what it is; 'pkg install %s' installs it.", r.name, r.name);
            return false;
        }
    }
    snprintf(out, cap, "%s", r.name);
    return true;
}

static bool looks_like_file(const char *a) {
    if (strchr(a, '/')) return true;
    size_t n = strlen(a);
    return (n > 5 && !strcmp(a + n - 5, ".wasm")) || (n > 4 && !strcmp(a + n - 4, ".app"));
}

int pkg_repo_command(int argc, char **argv) {
    const char *sub = argv[1];
    if (!strcmp(sub, "certs")) return pkg_fetch_certs(argc, argv);
    if (!strcmp(sub, "repo"))  return do_repo(argc, argv);
    if (!strcmp(sub, "update"))  return pkg_fetch_update();
    if (!strcmp(sub, "search"))  return do_search(argc >= 3 ? argv[2] : nullptr);
    if (!strcmp(sub, "upgrade")) return pkg_fetch_upgrade();
    if (!strcmp(sub, "info")) {
        if (argc < 3) { out_multi("Usage: pkg info <name>"); return 1; }
        return do_info(argv[2]);
    }
    if (!strcmp(sub, "install")) {
        if (argc < 3) { out_multi("Usage: pkg install [-y] <name|file> [name...]"); return 1; }

        // Every name given, not just the first. Installing one package at a
        // time is the common case and taking several is free; silently doing
        // one of three is not something anyone would expect.
        //
        // A path installs from the filesystem; a bare name comes from the repo.
        // Distinguishing on the shape of the argument keeps one verb doing one
        // job from the user's side.
        int failed = 0, done = 0;
        bool assume_yes = false;
        for (int i = 2; i < argc; i++)
            if (!strcmp(argv[i], "-y") || !strcmp(argv[i], "--yes")) assume_yes = true;
        for (int i = 2; i < argc; i++) {
            int rc;
            if (!strcmp(argv[i], "-y") || !strcmp(argv[i], "--yes")) continue;
            if (looks_like_file(argv[i])) {
                char path[160];
                if (!path_resolve(fs_cwd(), argv[i], path, sizeof(path))) {
                    out_err("Path too long: %s", argv[i]);
                    rc = 1;
                } else {
                    rc = pkg_install_file(path, false) ? 0 : 1;
                }
            } else {
                char want[REPO_NAME_MAX];
                if (!resolve_renamed(argv[i], assume_yes, want, sizeof(want))) {
                    rc = 1;                              // asked, and told no
                } else {
                    rc = pkg_fetch_install(want);
                    if (rc == PKG_FETCH_AT_BOOT) rc = 0;    // said; it installs at the next start
                }
            }
            if (rc) failed++;
            else    done++;
            // Keep going after a failure. One name being wrong is no reason to
            // skip the rest, and the summary below says what happened.
        }
        if (argc > 3)
            out_infop("pkg", "%d installed, %d failed.", done, failed);
        return failed ? 1 : 0;
    }
    return -1;      // not ours
}
