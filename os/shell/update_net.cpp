// update check / update install — the half of `update` that needs a network.
//
// Split out of update.cpp. In every image: over Wi-Fi where the image has it, and
// otherwise through the bridge, when rpc or the browser tool on the console
// offers it (httproute.h, LINK.md). Writing an image over the firmware,
// `update from-file`, `update rollback` and the boot-time report all stay in
// update.cpp, because the recovery ladder needs them whatever the image has in
// it. The order this follows, and why, is at the top of update.cpp.

#include "command.h"
#include "out.h"
#include "httpfetch.h"
#include "repoindex.h"
#include "storage.h"
#include "sha256.h"
#include "interrupt.h"
#include "kernel.h"
#include "registry.h"
#include "users.h"
#include "session.h"
#include "rollback.h"
#include "imagefeatures.h"
#include "update.h"
#include "relsig.h"
#include "updchan.h"
#include "sysapps.h"
#include "pkg.h"
#include "pkgrepo.h"         // MY_ARCH
#ifndef RPC_SYSAPPS_BUILTIN
#define RPC_SYSAPPS_BUILTIN 0
#endif

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "httproute.h"

#ifdef RPC_MANIFEST_URL            // a test image (build.sh, RPC_TEST_MANIFEST_URL)
#define MANIFEST_URL  RPC_MANIFEST_URL
#else
#define MANIFEST_URL  "https://raw.githubusercontent.com/dash1101/RPCortex/main/releases/latest.json"
#endif
#define MANIFEST_MAX  4096
// MANIFEST_URL is the rolling channel's list; the stable one sits beside it
// (core/updchan.h). Each list's signature is the same name with .sig on the
// end, published in the same commit by tools/release.py (core/relsig.h).
#define SIG_MAX       1024
#define URL_MAX       (sizeof(MANIFEST_URL) + 16)

const char *update_channel(void) {
    return updchan_pick(reg_get("Update.Channel", ""), RPC_OS_SUFFIX);
}

// This board's list, or its signature's with ".sig". Static: one update runs
// at a time (the updater's files are fixed names too).
static const char *list_url(bool sig) {
    static char url[URL_MAX + 4];
    if (!updchan_manifest_url(update_channel(), MANIFEST_URL, url, URL_MAX)) url[0] = 0;
    if (sig) strcat(url, ".sig");
    return url;
}

static int g_last_status;         // the HTTP status of the last download, 0 when none came

// Which board this image is for. An image for another one boots into nothing.
//
// PICO_BOARD is the SDK's own name for the board, set for every file the build
// compiles, and the same string fw_board() gives packages. This used to test the
// board header's RASPBERRYPI_* macros, which this file only ever saw by way of
// the Wi-Fi headers; once it was built without them, every board fell through
// to "pico" and asked for the RP2040 image. No default, so that cannot happen
// quietly again.
#ifndef PICO_BOARD
#error "PICO_BOARD is not defined: the updater cannot tell which release image is this board's"
#endif
#define MY_BOARD PICO_BOARD

// --- downloading ------------------------------------------------------------

struct Sink { void *fh; Sha256Ctx sha; };

static int sink_write(void *ctx, const uint8_t *d, uint32_t n) {
    Sink *s = (Sink *)ctx;
    sha256_update(&s->sha, d, n);
    return storage_sink_write(s->fh, d, n) ? 0 : -1;
}

static int poll_intr(void *) { return intr_check() ? 1 : 0; }

static void progress(void *, uint64_t got, uint64_t total) {
    // Every 4 KB rather than every packet: often enough to look continuous,
    // rare enough that drawing it does not slow the thing it is measuring.
    static uint64_t last;
    if (got < last) last = 0;
    if (got - last < 4096 && got != total) return;
    last = got;
    out_progress("Downloading", got, total);
}

static void hex_of(const uint8_t *d, char *out) {
    static const char *h = "0123456789abcdef";
    for (int i = 0; i < 32; i++) { out[i * 2] = h[d[i] >> 4]; out[i * 2 + 1] = h[d[i] & 15]; }
    out[64] = 0;
}

static bool download(const char *url, const char *dest, char *hex, uint64_t *bytes,
                     bool quiet_404 = false) {
    HttpTransport t;
    HttpVia via = http_route(&t);
    if (!via) { http_no_route(); return false; }
    if (!http_https_ready(url, via)) return false;

    Sink s{nullptr, {}};
    sha256_init(&s.sha);
    s.fh = storage_open_sink(dest);
    if (!s.fh) { out_err("Could not write %s.", dest); return false; }

    FetchOpts o{};
    o.poll = poll_intr;
    o.progress = progress;
    uint32_t room = storage_free_bytes();
    o.max_bytes = room > 16384 ? room - 16384 : 1;

    FetchResult r{};
    bool good = http_fetch(&t, url, sink_write, &s, &o, &r);
    if (!storage_close_sink(s.fh) && good) { good = false; r.error = FETCH_ERR_SINK; }
    out_progress_done();

    g_last_status = r.status;
    if (!good) {
        storage_remove(dest);
        // A 404 the caller expects (a release from before per-board lists) is
        // not news; the caller says what it does instead.
        if (!(quiet_404 && r.status == 404)) http_report_failure(&r);
        return false;
    }
    uint8_t digest[32];
    sha256_final(&s.sha, digest);
    hex_of(digest, hex);
    *bytes = r.bytes;
    return true;
}

// --- the manifest -----------------------------------------------------------
//
// Same shape as a package index entry, so the same scanner reads it: one
// "packages" array whose entries are per board. That is deliberate — a second
// format would be a second parser to get wrong.

// Signed releases. The list names each image's SHA-256, so a list that is
// really the maintainer's means images that are too: checking the signature
// here covers the image as well. It runs on every path that reads the list,
// over the board's own Wi-Fi or through the computer (the bridge), because the
// check is on the bytes, not on where they came from.
//
// `unsigned_ok` is `update install --unsigned`: an admin who has decided to
// take a list nobody signed (their own fork's, or a mirror). Everything else
// that installs firmware (update from-file, a .uf2, BOOTSEL) never reads this
// list and is not affected.
// In two steps, and the order is the point. The signature is downloaded FIRST, to
// a file, before the list it signs is read into memory: each download is a TLS
// connection of its own (about 30 KB at once on a Pico W), and with the list's
// buffer already held the second one did not fit. A breadboard Pico W with 39 KB
// free failed every 'update check' that way, and was then told the list was "not
// signed" and that --unsigned would get past it.
//
// Only a 404 means there is no signature. Anything else that stops the download
// (memory, the network) is RELSIG_UNCHECKED: nobody knows yet, so it is refused
// like a bad one but never described as unsigned.
static RelSig sig_fetch(const char *sig_url) {
    char hex[65]; uint64_t n = 0;
    int keep = g_last_status;            // what the caller's own download said
    bool ok = download(sig_url, SIG_PATH, hex, &n);
    int st = g_last_status;
    g_last_status = keep;
    if (ok) return RELSIG_OK;
    return st == 404 ? RELSIG_MISSING : RELSIG_UNCHECKED;
}

// `fetched` is what sig_fetch said; the file it left is read and removed here.
static RelSig sig_verify(RelSig fetched, const char *manifest, uint32_t len) {
    if (fetched != RELSIG_OK) { storage_remove(SIG_PATH); return fetched; }
    char *sig = (char *)malloc(SIG_MAX);
    if (!sig) { storage_remove(SIG_PATH); return RELSIG_UNCHECKED; }
    uint32_t sl = storage_read_file(SIG_PATH, (uint8_t *)sig, SIG_MAX - 1);
    sig[sl] = 0;
    storage_remove(SIG_PATH);
    char which[9];
    RelSig r = relsig_check((const uint8_t *)manifest, len, sig, which);
    free(sig);
    return r;
}

// What to say when a list is refused. --unsigned is offered for a list that
// really is unsigned or signed by another key (a fork's, a mirror's), not for one
// whose signature simply did not arrive: that one is worth another try first.
static void sig_refused(const char *what, RelSig r) {
    out_err("%s is %s.", what, relsig_str(r));
    if (r == RELSIG_UNCHECKED) {
        out_multi("  Nothing was installed. Try again; if it keeps happening, 'meminfo' shows");
        out_multi("  whether the board is short of memory.");
        return;
    }
    if (r == RELSIG_BAD) {
        out_multi("  If a release was published in the last few minutes, the two files");
        out_multi("  may have been caught mid-update: try again shortly.");
    }
    out_multi("  '--unsigned' reads it anyway.");
}

// Which image to look for. A release lists each board's standard image under the
// board's name and its published variants as "<board>-<variant>" (tools/release.py,
// VARIANTS). A board stays on the variant it runs when the release has one (a Pico W
// built with Bluetooth Classic is not quietly updated to an image without it), and
// `update install --variant <name>` moves it to another, `standard` included.
static char g_variant[24];          // asked for with --variant; "" = whatever runs now

void update_set_variant(const char *v) {
    snprintf(g_variant, sizeof(g_variant), "%s", v ? v : "");
}

// The variant this update should install: what was asked for, else what is running.
static const char *wanted_variant(void) {
    if (g_variant[0]) return g_variant;
    return features_standard() ? "standard" : features_variant();
}

// The stable list does not exist until the first milestone (v2.0) is cut, and a
// 404 for it means exactly that rather than anything being wrong.
static void no_stable_yet(void) {
    if (g_last_status != 404 || strcmp(update_channel(), UPDCHAN_STABLE) != 0) return;
    out_multi("  No stable release has been published yet: the first is v2.0 \"Vela II\".");
    out_multi("  'sudo update channel rolling' follows every build until then.");
}

struct FindImage { const char *want; RepoEntry *out; bool hit; };

static bool find_image_one(void *ctx, const RepoEntry *e, const char *variant) {
    FindImage *f = (FindImage *)ctx;
    if (!variant || strcmp(variant, f->want) != 0) return true;
    *f->out = *e;
    f->hit = true;
    return false;
}

// The image called `variant` ("standard" or a name) in the board's own list.
static bool find_in_images(const char *variant, RepoEntry *out, bool unsigned_ok) {
    FindImage f{variant, out, false};
    return update_images(find_image_one, &f, unsigned_ok) && f.hit;
}

static bool fetch_manifest(RepoEntry *out, bool unsigned_ok, bool *was_signed) {
    out_info("Checking for an update (%s channel)...", update_channel());
    char hex[65]; uint64_t n = 0;
    g_last_status = 0;
    if (!download(list_url(false), MANIFEST_PATH, hex, &n)) {
        no_stable_yet();
        return false;
    }
    if (n >= MANIFEST_MAX) {
        out_err("The release list is %lu bytes, more than this firmware reads (%u).",
                (unsigned long)n, (unsigned)MANIFEST_MAX - 1);
        out_multi("  'update from-file' or a .uf2 still installs a newer version.");
        return false;
    }

    RelSig fetched = sig_fetch(list_url(true));   // before the buffer: see sig_fetch
    char *buf = (char *)malloc(MANIFEST_MAX);
    if (!buf) { storage_remove(SIG_PATH); out_err("Not enough memory."); return false; }
    uint32_t len = storage_read_file(MANIFEST_PATH, (uint8_t *)buf, MANIFEST_MAX - 1);
    buf[len] = 0;

    RelSig sig = sig_verify(fetched, buf, len);
    if (was_signed) *was_signed = sig == RELSIG_OK;
    if (sig != RELSIG_OK) {
        if (unsigned_ok) {
            out_warn("The release list is %s. Going on: --unsigned.", relsig_str(sig));
        } else {
            sig_refused("The release list", sig);
            free(buf);
            return false;
        }
    }

    const char *want = wanted_variant();
    bool hit = false;
    if (strcmp(want, "standard") != 0) {
        char name[48];
        snprintf(name, sizeof(name), "%s-%s", MY_BOARD, want);
        hit = repo_find(buf, len, name, out);
        // Most variants are only in the board's own list (images-<board>.json).
        // Not read where the board does not switch images itself: its published
        // variants are all in latest.json (tools/release.py, LATEST_VARIANTS).
        if (!hit && RPC_FEATURE_SWITCH) {
            free(buf);
            buf = nullptr;
            hit = find_in_images(want, out, unsigned_ok);
        }
        if (!hit && g_variant[0]) {
            // Asked for by name: say so, rather than install something else.
            free(buf);
            out_err("This release has no '%s' image for %s.", want, MY_BOARD);
            out_multi("  'features' lists what this image has; 'update install --variant standard'");
            out_multi("  goes back to the standard one.");
            return false;
        }
    }
    if (!hit && buf) hit = repo_find(buf, len, MY_BOARD, out);
    free(buf);
    if (RPC_FEATURE_SWITCH && !hit && !buf && strcmp(want, "standard") != 0) {
        // The variant is not offered: the standard image, from latest.json again.
        RepoEntry fallback{};
        if (find_in_images("standard", &fallback, unsigned_ok)) { *out = fallback; hit = true; }
    }

    if (!hit) {
        out_err("No release listed for this board (%s).", MY_BOARD);
        return false;
    }
    return true;
}

// --- the board's own list: every image and module the release offers it ---------
//
// latest.json carries each board's standard image and the variants that were
// published before releases had per-board lists. Firmware already out there reads
// no more than MANIFEST_MAX of it, so it stays small; everything a release offers a
// board (every variant, and the modules) is in images-<board>.json beside it,
// signed the same way (tools/release.py). A release from before those lists has
// none: then latest.json is read instead, for what it has.
#define IMAGES_MAX  8192

bool update_can_download_image(void) {
    return RPC_OTA_IMAGES && storage_total_bytes() >= storage_fw_slot_bytes();
}

struct ImagesWalk { UpdateImageFn cb; void *ctx; };

static bool images_one(void *ctx, const RepoEntry *e) {
    ImagesWalk *w = (ImagesWalk *)ctx;
    if (!strcmp(e->kind, "module")) return w->cb(w->ctx, e, nullptr);
    size_t bl = strlen(MY_BOARD);
    if (!strcmp(e->name, MY_BOARD)) return w->cb(w->ctx, e, "standard");
    if (!strncmp(e->name, MY_BOARD, bl) && e->name[bl] == '-') return w->cb(w->ctx, e, e->name + bl + 1);
    return true;
}

bool update_images(UpdateImageFn cb, void *ctx, bool unsigned_ok) {
    char url[URL_MAX + 32], sig[URL_MAX + 40];
    if (!updchan_images_url(update_channel(), MANIFEST_URL, MY_BOARD, url, sizeof(url))) url[0] = 0;
    char hex[65]; uint64_t n = 0;
    g_last_status = 0;
    out_info("Reading what the release offers a %s (%s channel)...", MY_BOARD, update_channel());
    bool own = url[0] && download(url, MANIFEST_PATH, hex, &n, /*quiet_404*/true);
    if (!own) {
        // No list of its own: a release from before them, or a network failure. A
        // 404 is the first; anything else has already been said.
        if (g_last_status != 404) return false;
        snprintf(url, sizeof(url), "%s", list_url(false));
        if (!download(url, MANIFEST_PATH, hex, &n)) { no_stable_yet(); return false; }
    }
    if (n >= IMAGES_MAX) {
        out_err("The release's list is %lu bytes, more than this firmware reads.", (unsigned long)n);
        storage_remove(MANIFEST_PATH);
        return false;
    }
    snprintf(sig, sizeof(sig), "%s.sig", url);
    RelSig fetched = sig_fetch(sig);           // before the buffer: see sig_fetch
    char *buf = (char *)malloc(IMAGES_MAX);
    if (!buf) {
        storage_remove(SIG_PATH); storage_remove(MANIFEST_PATH);
        out_err("Not enough memory to read the release's list.");
        return false;
    }
    uint32_t len = storage_read_file(MANIFEST_PATH, (uint8_t *)buf, IMAGES_MAX - 1);
    buf[len] = 0;
    storage_remove(MANIFEST_PATH);
    RelSig r = sig_verify(fetched, buf, len);
    if (r != RELSIG_OK && !unsigned_ok) {
        sig_refused("The release's list", r);
        free(buf);
        return false;
    }
    if (r != RELSIG_OK) out_warn("The release's list is %s. Going on: --unsigned.", relsig_str(r));
    ImagesWalk w{cb, ctx};
    repo_walk(buf, len, images_one, &w);
    free(buf);
    return true;
}

// Download `e` to `dest` and check it against what the list says.
static bool fetch_checked(const RepoEntry *e, const char *dest, uint32_t max_bytes) {
    if (!e->sha256[0]) {
        out_err("The release publishes no checksum for %s. Refusing it.", e->name);
        return false;
    }
    if (e->size && e->size > max_bytes) {
        out_err("%s is %lu KB, more than fits here (%lu KB).", e->name,
                (unsigned long)(e->size / 1024), (unsigned long)(max_bytes / 1024));
        return false;
    }
    if (e->size && !storage_would_fit(e->size)) {
        out_err("Not enough room for the %lu KB download: %lu KB free.",
                (unsigned long)(e->size / 1024), (unsigned long)(storage_free_bytes() / 1024));
        out_multi("  'df' shows what is using the filesystem.");
        return false;
    }
    char hex[65]; uint64_t got = 0;
    out_info("Downloading %s (%lu KB)...", e->name, (unsigned long)(e->size / 1024));
    if (!download(e->url, dest, hex, &got)) return false;
    if (strcmp(hex, e->sha256) != 0 || (e->size && got != e->size)) {
        storage_remove(dest);
        out_err("%s does not match the release's checksum. Nothing was kept.", e->name);
        return false;
    }
    out_ok("Checksum verified.");
    return true;
}

static void stage_system(const char *ver, bool unsigned_ok);

bool update_fetch_pending(const RepoEntry *e, const char *variant) {
    if (!update_can_download_image()) return false;
    if (!users_is_admin(session_user())) { out_err("Only an admin can change the firmware."); return false; }
    // Whatever waited before is replaced: the file is the same one.
    update_pending_cancel();
    // The copy of the previous firmware an earlier update kept is image-sized; with
    // it there is no room for the download on most boards (update_online says why).
    bool is_dir = false; uint32_t saved = 0;
    if (e->size && !storage_would_fit(e->size) && storage_stat(ROLLBACK_IMG, &is_dir, &saved) && saved) {
        out_warn("Removing the saved copy of the previous firmware (%lu KB) to make room.",
                 (unsigned long)(saved / 1024));
        rollback_forget();
    }
    if (!fetch_checked(e, IMAGE_PATH, storage_fw_slot_bytes())) return false;
    update_pending_set(variant, e->ver, e->sha256);
    if (repo_version_cmp(e->ver, RPC_OS_BUILDVER) != 0) stage_system(e->ver, false);
    return true;
}


// --- the command ------------------------------------------------------------

// --- system packages (core/sysapps.h) ---------------------------------------------
//
// Each build's are listed on their own, signed like the release lists:
// sys/<build>/<target>.json beside latest.json (tools/release.py writes it). A
// board fetches the list for the build it runs, or for the build `update install`
// is about to put on it, never "the newest": a package built for a newer ABI is
// refused by older firmware.
void sysapps_note_removed(const char *pkg, bool is_removed);       // sysapps.cpp
void sysapps_stage_path(const char *pkg, char *out, unsigned cap);  // sysapps.cpp

struct SysRun {
    const char *const *names;   // asked for by name, or null for all of them
    int   nnames;
    bool  stage;                // download only, for the firmware about to be installed
    int   done, failed, current, removed, offered;
};

static bool sys_named(const SysRun *r, const char *name) {
    for (int i = 0; i < r->nnames; i++) if (!strcmp(r->names[i], name)) return true;
    return false;
}

static bool sys_one(void *ctx, const RepoEntry *e) {
    SysRun *r = (SysRun *)ctx;
    // Only the names this firmware knows as its own: the list cannot install
    // anything else through here, signed or not.
    if (!sysapps_is_pkg(e->name)) return true;
    r->offered++;
    bool named = sys_named(r, e->name);
    if (r->nnames && !named) return true;
    char have[24] = "";
    bool has = !r->stage && pkg_installed_version(e->name, have, sizeof(have));
    switch (sysapps_decide(has ? have : nullptr, e->ver,
                           sysapps_list_has(reg_get("Sys.Removed", ""), e->name), named)) {
        case SYS_CURRENT: r->current++; return true;
        case SYS_REMOVED: r->removed++; return true;
        case SYS_INSTALL: break;
    }
    char path[48];
    if (r->stage) sysapps_stage_path(e->name, path, sizeof(path));
    else          snprintf(path, sizeof(path), "/os/pkg/.sys-%s.app", e->name);
    if (!fetch_checked(e, path, 256u * 1024u)) { r->failed++; return true; }
    if (r->stage) { r->done++; return true; }
    if (pkg_install_file(path, /*quiet*/false, /*consume*/true)) {
        sysapps_note_removed(e->name, false);
        r->done++;
    } else {
        r->failed++;
    }
    storage_remove(path);
    return true;
}

// The list is read from its own file: MANIFEST_PATH is the release list's, which
// `update install` keeps beside the image it is about to apply.
#define SYS_LIST_PATH "/os/sys.json"

static volatile bool g_sys_busy;          // the boot fetch and a typed one, never both

// Install (or, with `stage`, only download) build `ver`'s system packages: all of
// them, or the `n` named. 1 when everything asked for is there, 0 when something
// failed (said), -1 when the release lists none for that build (a 404).
int update_system_run(const char *ver, const char *const *names, int n, bool stage, bool unsigned_ok) {
    if (g_sys_busy) { out_err("The system packages are being fetched already (at boot): try again shortly."); return 0; }
    g_sys_busy = true;
    struct Done { ~Done() { g_sys_busy = false; } } done_;
    char url[URL_MAX + 48], sig[URL_MAX + 56];
    if (!sysapps_list_url(MANIFEST_URL, ver, MY_ARCH, url, sizeof(url))) return 0;
    out_info("Reading the system packages of %s (%s)...", ver, MY_ARCH);
    char hex[65]; uint64_t got = 0;
    g_last_status = 0;
    if (!download(url, SYS_LIST_PATH, hex, &got, /*quiet_404*/true)) {
        if (g_last_status != 404) return 0;
        out_warn("The release has no system packages for %s.", ver);
        out_multi("  A build from before them, or one that was never published: from a computer,");
        out_multi("  'rpc install' each .app in os/build_<board>/apps/ of that build.");
        return -1;
    }
    if (got >= IMAGES_MAX) { storage_remove(SYS_LIST_PATH); out_err("The list is too long to read."); return 0; }
    snprintf(sig, sizeof(sig), "%s.sig", url);
    RelSig fetched = sig_fetch(sig);           // before the buffer: see sig_fetch
    char *buf = (char *)malloc(IMAGES_MAX);
    if (!buf) {
        storage_remove(SIG_PATH); storage_remove(SYS_LIST_PATH);
        out_err("Not enough memory to read the list.");
        return 0;
    }
    uint32_t len = storage_read_file(SYS_LIST_PATH, (uint8_t *)buf, IMAGES_MAX - 1);
    buf[len] = 0;
    storage_remove(SYS_LIST_PATH);
    RelSig rs = sig_verify(fetched, buf, len);
    if (rs != RELSIG_OK && !unsigned_ok) {
        sig_refused("The list of system packages", rs);
        free(buf);
        return 0;
    }
    if (rs != RELSIG_OK) out_warn("The list is %s. Going on: --unsigned.", relsig_str(rs));
    SysRun r{names, n, stage, 0, 0, 0, 0, 0};
    repo_walk(buf, len, sys_one, &r);
    free(buf);
    for (int i = 0; i < n; i++) {
        if (sysapps_is_pkg(names[i])) continue;
        out_err("'%s' is not a system package.", names[i]);
        r.failed++;
    }
    if (stage) {
        if (r.done) storage_write_file("/os/sys.new", (const uint8_t *)ver, (uint32_t)strlen(ver));
        if (r.done) out_ok("%d system package%s for %s downloaded; installed when it starts.", r.done,
                           r.done == 1 ? "" : "s", ver);
    } else if (r.done) {
        out_ok("Installed %d system package%s for %s.", r.done, r.done == 1 ? "" : "s", ver);
    } else if (!r.failed) {
        out_ok("Nothing to install: %d already this build's%s.", r.current,
               r.removed ? ", and the ones removed on purpose stay removed" : "");
    }
    return r.failed ? 0 : 1;
}

// Before `update install` writes a new firmware: that firmware's system packages,
// downloaded now while this one has the network, installed by it at its first boot.
// A release from before them has none; the new firmware fetches them itself.
// DEVICE-UNCONFIRMED: staging during `update install` and the first boot's install
// of what it staged have run on the host only; the fetch and the install they
// share have run on a Pico W and a Pico 2.
static void stage_system(const char *ver, bool unsigned_ok) {
    // A firmware with its system packages built in (the ESP32-S3) has none to fetch.
    if (RPC_SYSAPPS_BUILTIN) return;
    if (update_system_run(ver, nullptr, 0, /*stage*/true, unsigned_ok) == 0)
        out_multi("  The new firmware fetches them at its first boot instead ('update system').");
}

#if RPC_AB
// --- update install, straight into the other partition ------------------------
//
// The file route needs the whole image in the filesystem first, and a Pico 2 W
// with its usual packages (Phylax D1, tailnet) has about 450 KB of its 1.8 MB free:
// a 1 MB update was refused at the door. On a board with partitions the download
// can go where it ends up anyway, the partition that is not running, as it
// arrives (storage.h, StageStream). Its first sector is written only after the
// download has matched the release's checksum, and matched it again as read
// back from flash, so a download cut short or tampered with leaves a partition
// the boot ROM will not start and the running firmware as it was.
//
// Only when the file will not fit: the file route keeps what the other
// partition held until the download is complete, and this one gives it up first.
struct StreamSink { StageStream *st; Sha256Ctx sha; };

static int stream_sink(void *ctx, const uint8_t *d, uint32_t n) {
    StreamSink *s = (StreamSink *)ctx;
    sha256_update(&s->sha, d, n);
    return storage_stage_stream_write(s->st, d, n) ? 0 : -1;
}

// From the heap, and never inlined: update_online calls this with the release
// list's signature already checked below it, and that check (ed25519) runs close
// to the end of the shell's 8 KB stack. Inlined, these structures grew
// update_online's frame from 888 to 1316 bytes, and the check overflowed the
// stack (STKOF, seen on a Pico 2 W) before a byte was downloaded.
struct StreamJob { HttpTransport t; FetchResult r; FetchOpts o; StreamSink s; };

static __attribute__((noinline)) int streamed_run(StreamJob *j, const RepoEntry &e, bool yes,
                                                  bool unsigned_ok) {
    char part = (char)('A' + (1 - storage_ab_part()));
    HttpVia via = http_route(&j->t);
    if (!via) { http_no_route(); return 1; }
    if (!http_https_ready(e.url, via)) return 1;

    out_info("No room in the filesystem for the %lu KB download (%lu KB free), so it",
             (unsigned long)(e.size / 1024), (unsigned long)(storage_free_bytes() / 1024));
    out_multi("  goes straight into partition %c. %sWhat partition %c kept to go back to is",
              part, C_GRAY, part);
    out_multi("  replaced; the running firmware is not touched until the end.%s", C_RESET);
    StageStream *st = update_stream_begin();
    if (!st) { out_err("Could not open partition %c for the update.", part); return 1; }

    j->s.st = st;
    sha256_init(&j->s.sha);
    j->o.poll = poll_intr;
    j->o.progress = progress;
    j->o.max_bytes = storage_fw_slot_bytes();
    out_info("Downloading %s (%lu KB) into partition %c...", e.ver,
             (unsigned long)(e.size / 1024), part);
    bool good = http_fetch(&j->t, e.url, stream_sink, &j->s, &j->o, &j->r);
    out_progress_done();
    g_last_status = j->r.status;
    if (!good) {
        storage_stage_stream_close(st);
        http_report_failure(&j->r);
        out_multi("  Nothing was changed: partition %c is left unstartable, and this", part);
        out_multi("  firmware runs as before. 'sudo update install' tries again.");
        return 1;
    }

    uint8_t dl[32], fl[32]; char hex[65];
    sha256_final(&j->s.sha, dl);
    hex_of(dl, hex);
    uint32_t n = storage_stage_stream_end(st, fl);
    if (strcmp(hex, e.sha256) != 0 || (e.size && j->r.bytes != e.size)) {
        storage_stage_stream_close(st);
        out_err("Checksum mismatch. Nothing was changed.");
        out_multi("  expected  %s", e.sha256);
        out_multi("  received  %s", hex);
        return 1;
    }
    if (!n || n != j->r.bytes || memcmp(dl, fl, 32) != 0) {
        storage_stage_stream_close(st);
        out_err("What landed in partition %c does not match the download. Nothing was changed.", part);
        return 1;
    }
    out_ok("Checksum verified, as downloaded and as written.");
    stage_system(e.ver, unsigned_ok);

    out_blank();
    out_warn("About to switch to the new firmware. Do not remove power.");
    out_multi("  The device reboots into %s.", e.ver);
    if (!yes && !session_confirm("  Continue?")) {
        storage_stage_stream_close(st);
        out_info("Cancelled. Nothing was changed; the download is discarded.");
        return 0;
    }
    bool ok = storage_stage_stream_commit(st);
    storage_stage_stream_close(st);
    if (!ok) {
        storage_ab_invalidate_idle();
        out_err("Could not finish writing partition %c. Nothing was changed.", part);
        return 1;
    }
    return update_apply_streamed(n, e.ver) ? 0 : 1;
}

static __attribute__((noinline)) int install_streamed(const RepoEntry &e, bool yes, bool unsigned_ok) {
    StreamJob *j = (StreamJob *)calloc(1, sizeof(StreamJob));
    if (!j) { out_err("Not enough memory to start the download."); return 1; }
    int rc = streamed_run(j, e, yes, unsigned_ok);
    free(j);
    return rc;
}
#endif

int update_check(bool quiet) {
    RepoEntry e;
    if (!fetch_manifest(&e, false, nullptr)) return 1;

    // Compared against version-plus-build, not the version alone. During a beta
    // the version is frozen, so comparing only that would report "up to date"
    // for every build ever published.
    int cmp = repo_version_cmp(e.ver, RPC_OS_BUILDVER);
    out_multi("  Channel    %s", update_channel());
    out_multi("  Installed  %s", RPC_OS_VERSION);
    out_multi("  Available  %s", e.ver);
    if (e.size) out_multi("  Size       %lu KB", (unsigned long)(e.size / 1024));

    // Remembered for `tips`, which says so without anyone having to ask again.
    reg_set("System.Update_Available", cmp > 0 ? e.ver : "");
    if (cmp < 0 && !quiet && !strcmp(update_channel(), UPDCHAN_STABLE)) {
        out_ok("This board runs a newer build than the stable release.");
        out_multi("  It stays on it until stable passes it. 'sudo update channel rolling'");
        out_multi("  follows every build instead.");
        return 0;
    }
    if (cmp <= 0) {
        if (!quiet) out_ok("Already up to date.");
        return 0;
    }

    if (!strcmp(reg_get("System.Rollback_Refused", ""), e.ver)) {
        out_warn("This device already rolled back from %s.", e.ver);
        out_multi("  It was installed and would not start, so the previous version");
        out_multi("  was put back. 'sudo update install --force' installs it anyway.");
        return 0;
    }

    // A board that cannot download an image (a Pico W) is told what it can do.
    if (!update_can_download_image())
        out_info("An update is available. 'rpc flash' its .uf2 from the release page, from a computer.");
    else
        out_info("An update is available. 'sudo update install' to fetch and apply it.");
    return 0;
}

int update_online(bool force, bool yes, bool unsigned_ok) {
    if (!update_can_download_image()) {
        out_err("This board's filesystem cannot hold a firmware image, so it is not updated over");
        out_multi("  the air: 'rpc flash' the .uf2 from the release page, from a computer.");
        return 1;
    }
    if (!users_is_admin(session_user())) {
        out_err("Only an admin can update the firmware.");
        return 1;
    }

    RepoEntry e;
    bool was_signed = false;
    if (!fetch_manifest(&e, unsigned_ok, &was_signed)) return 1;
    if (was_signed) out_ok("Release list signed by an RPCortex release key.");

    // Moving to another variant installs even at the same version: it is a
    // different image, not a reinstall.
    const char *running = features_standard() ? "standard" : features_variant();
    bool switching = g_variant[0] && strcmp(g_variant, running) != 0;
    if (switching)
        out_info("Moving from the %s image to the %s one.", running, g_variant);
    if (!force && !switching && repo_version_cmp(e.ver, RPC_OS_BUILDVER) <= 0) {
        out_ok("Already running %s. 'sudo update install --force' to reinstall.", RPC_OS_VERSION);
        return 0;
    }
    if (!force && !strcmp(reg_get("System.Rollback_Refused", ""), e.ver)) {
        out_err("%s was installed on this device before and would not start.", e.ver);
        out_multi("  The previous version was restored automatically. Installing it");
        out_multi("  again is unlikely to end differently unless something has changed.");
        out_multi("  'sudo update install --force' does it anyway.");
        return 1;
    }

    if (!e.sha256[0]) {
        // Refused rather than warned. A package installed unverified costs a
        // package; firmware installed unverified costs the device.
        out_err("The manifest publishes no checksum. Refusing to flash unverified.");
        return 1;
    }
    if (e.size && e.size > storage_fw_slot_bytes()) {
        out_err("The image is %lu KB; the firmware slot is %lu KB.",
                (unsigned long)(e.size / 1024),
                (unsigned long)(storage_fw_slot_bytes() / 1024));
        return 1;
    }

    // Before the download rather than part way through it. The filesystem stops
    // accepting writes at 98% full, and a transfer that reaches that point fails
    // at the last few kilobytes with no hint of why.
    //
    // The copy of the previous firmware saved by the last update is an image-sized
    // file, and on a 1.8 MB filesystem it leaves no room for the next image. The
    // one this update saves replaces it anyway, but the download arrives first, so
    // without this the second update over the air fails at the door.
    //
    // So when the download will not fit, the saved copy goes and the room is
    // measured again — not predicted from sizes first, because the sizes are not
    // always the whole story: a Pico 2 W with that copy on it was seen to report
    // itself 100% full (0 KB free, every write refused) with 1.3 MB of files on a
    // 1.8 MB filesystem, and removing the copy gave back 1164 KB at once. No sum of
    // file sizes predicts that. The RUNNING firmware is saved again before anything
    // is written, and that is the copy this update needs.
    if (e.size && !storage_would_fit((uint32_t)e.size)) {
        bool is_dir = false; uint32_t saved = 0;
        if (storage_stat(ROLLBACK_IMG, &is_dir, &saved) && !is_dir && saved) {
            out_warn("Removing the saved copy of the previous firmware (%lu KB) to make room.",
                     (unsigned long)(saved / 1024));
            if (strcmp(reg_get("Update.Keep_Rollback", "false"), "true") == 0)
                out_multi("  %sThe running firmware is saved again before anything is written.%s",
                          C_GRAY, C_RESET);
            rollback_forget();
        }
        if (!storage_would_fit((uint32_t)e.size)) {
#if RPC_AB
            // A board with partitions has somewhere else to put it.
            if (storage_ab_part() >= 0 && storage_can_stage())
                return install_streamed(e, yes, unsigned_ok);
#endif
            out_err("Not enough room for the %lu KB download: %lu KB free, %u%% used.",
                    (unsigned long)(e.size / 1024),
                    (unsigned long)(storage_free_bytes() / 1024),
                    (unsigned)storage_used_percent());
            out_multi("  The filesystem stops accepting writes at 98%% full. 'df' shows what is");
            out_multi("  using it, and 'rm' clears space.");
            return 1;
        }
    }

    // A custom image the release has no variant for is replaced by the standard
    // one. Said before the download rather than discovered after the reboot.
    char mine[48];
    snprintf(mine, sizeof(mine), "%s-%s", MY_BOARD, features_variant());
    if (!features_standard() && !switching && strcmp(e.name, mine) != 0) {
        out_warn("This is a custom image (%s). The update is the standard %s image,",
                 features_variant(), MY_BOARD);
        out_multi("  so what this image was built without comes back.");
    }

    // The download lands where a change of features waits for its reboot
    // (update.h, PENDING_KEY), so this replaces any such change.
    if (RPC_FEATURE_SWITCH && reg_get(PENDING_KEY, "")[0]) {
        out_warn("This replaces the change of features waiting for a restart.");
        reg_set(PENDING_KEY, "");
    }
    out_info("Downloading %s (%lu KB)...", e.ver, (unsigned long)(e.size / 1024));
    char hex[65]; uint64_t got = 0;
    if (!download(e.url, IMAGE_PATH, hex, &got)) return 1;

    if (strcmp(hex, e.sha256) != 0) {
        storage_remove(IMAGE_PATH);
        out_err("Checksum mismatch. Nothing was written.");
        out_multi("  expected  %s", e.sha256);
        out_multi("  received  %s", hex);
        return 1;
    }
    out_ok("Checksum verified.");

    if (got == 0 || got > storage_fw_slot_bytes()) {
        storage_remove(IMAGE_PATH);
        out_err("The download is %lu bytes, which cannot be a firmware image.",
                (unsigned long)got);
        return 1;
    }
    stage_system(e.ver, unsigned_ok);

    out_blank();
    out_warn("About to replace the firmware. Do not remove power.");
    out_multi("  The device reboots into %s when it finishes.", e.ver);
    // --yes is for scripts, as in v1. The admin check above still applies.
    if (!yes && !session_confirm("  Continue?")) { out_info("Cancelled. The download is kept."); return 0; }

    return update_apply_file(IMAGE_PATH, e.ver, /*at_boot*/false) ? 0 : 1;
}
