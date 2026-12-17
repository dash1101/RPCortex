// Packages that ship with the firmware.
//
// Their bytes are baked into flash and written into /pkg the first time the OS
// boots. They are ordinary packages from that point: `pkg remove stress` deletes
// it and it stays deleted, which is the whole difference between shipping a
// package and shipping a built-in command that calls itself one.
//
// `stock` puts them back, since the copy in flash never goes anywhere.

#include "pkg.h"
#include "command.h"
#include "out.h"
#include "storage.h"
#include "logring.h"
#include "registry.h"
#include "stockindex.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

struct StockPkg { const char *name; const unsigned char *data; const unsigned int *len; };

// The development test suite, baked in rather than published.
//
// bench, probe and stress measure what a host test cannot — real cores, real
// interrupt jitter, real timing — so a device wants them before it has a
// working network, which is when they are usually needed. They are of no use to
// somebody who just wants the OS, and publishing each one costs a build and an
// index entry every time it changes.
//
// Built with RPC_DEV_PACKAGES off, none of this exists and the table is empty.
// That is the whole switch: shipping the OS should not mean picking them back
// out of the build by hand.
#ifndef RPC_DEV_PACKAGES
#define RPC_DEV_PACKAGES 0
#endif
// Two of the system packages (core/sysapps.h), in the emulator's image only: it has
// no network or bridge to fetch them through (os/CMakeLists.txt).
#ifndef RPC_STOCK_SYSAPPS
#define RPC_STOCK_SYSAPPS 0
#endif
#if RPC_DEV_PACKAGES
extern "C" const unsigned char stock_stress_data[];
extern "C" const unsigned int  stock_stress_len;
extern "C" const unsigned char stock_bench_data[];
extern "C" const unsigned int  stock_bench_len;
extern "C" const unsigned char stock_probe_data[];
extern "C" const unsigned int  stock_probe_len;
extern "C" const unsigned char stock_havoc_data[];
extern "C" const unsigned int  stock_havoc_len;
#endif
#if RPC_STOCK_SYSAPPS
extern "C" const unsigned char stock_top_data[];
extern "C" const unsigned int  stock_top_len;
extern "C" const unsigned char stock_fetch_data[];
extern "C" const unsigned int  stock_fetch_len;
#endif

#if RPC_DEV_PACKAGES || RPC_STOCK_SYSAPPS
static const StockPkg kStock[] = {
#if RPC_DEV_PACKAGES
    {"stress", stock_stress_data, &stock_stress_len},
    {"bench",  stock_bench_data,  &stock_bench_len},
    {"probe",  stock_probe_data,  &stock_probe_len},
    {"havoc",  stock_havoc_data,  &stock_havoc_len},
#endif
#if RPC_STOCK_SYSAPPS
    {"top",      stock_top_data,      &stock_top_len},
    {"fetch",    stock_fetch_data,    &stock_fetch_len},
#endif
};
#else
// An empty array is not valid C++, and a table of one null entry would be
// walked. A count of zero with no array is the honest shape.
static const StockPkg *const kStock = nullptr;
#endif
#if RPC_DEV_PACKAGES || RPC_STOCK_SYSAPPS
  #define N_STOCK (sizeof(kStock) / sizeof(kStock[0]))
#else
  #define N_STOCK 0u
#endif

// Write one out and install it. Returns false if it could not be written.
bool apps_unload(const char *name);
int  apps_busy_pid(const char *name);

static bool stock_place(const StockPkg &p, bool quiet) {
    // DROP THE RESIDENT COPY FIRST.
    //
    // Replacing a built-in that is already loaded left the old one holding its
    // command name, so the new one loaded and then could not register - and
    // said so as though the command table were full, which it was nowhere near.
    // The version on disk was the new one and the version answering the prompt
    // was the old one, which is the confusing half.
    //
    // Not while it is running: a package mid-command is unloaded from under
    // itself, and the update can wait for the next boot.
    if (apps_busy_pid(p.name) < 0) apps_unload(p.name);

    char path[48];
    snprintf(path, sizeof(path), "/%s.app", p.name);
    if (!storage_write_file(path, p.data, *p.len)) {
        out_err("Could not write %s.", path);
        return false;
    }
    bool ok = pkg_install_file(path, quiet);
    storage_remove(path);          // pkg_install copied it into /pkg
    return ok;
}

// Called at boot.
//
// Two rules that pull against each other, and both matter:
//
//   * a package the user REMOVED stays removed. Reinstalling it every boot would
//     make `pkg remove` a no-op.
//   * a package that CHANGED with the firmware is replaced. Without this a
//     drop-in firmware update left the old copy installed forever — which is
//     exactly what happened: several firmware builds' worth of debugging
//     checkpoints were added to the self test and none of them ever ran,
//     because the device kept loading the binary from the first boot.
//
// The two are told apart by recording each package's length when it is
// installed. A different length means the firmware carries a new build; a
// missing file with a matching record means the user deleted it.
static bool stock_should_place(const StockPkg &p, bool *is_update) {
    char key[REG_KEY_MAX];
    snprintf(key, sizeof(key), "Stock.%s_len", p.name);
    const char *seen = reg_get(key, nullptr);

    if (!seen || !seen[0]) { *is_update = false; return true; }   // never installed

    uint32_t recorded = (uint32_t)strtoul(seen, nullptr, 10);
    if (recorded == *p.len) { *is_update = false; return false; } // same build

    *is_update = true;
    return true;                                                  // firmware moved on
}

static void stock_record(const StockPkg &p) {
    char key[REG_KEY_MAX], val[16];
    snprintf(key, sizeof(key), "Stock.%s_len", p.name);
    snprintf(val, sizeof(val), "%u", (unsigned)*p.len);
    reg_set(key, val);
}

// The trusted roots are not a package but ship the same way: written to
// /os/ca.pem on a first boot. stock_install_cacerts lives with the TLS layer
// that reads them (httptransport.cpp), so an image without Wi-Fi carries neither;
// net_off.cpp's version has nothing to write.
bool stock_install_cacerts(bool force);

#if RPC_STOCK_INDEX
extern "C" const unsigned char stock_index_data[];
extern "C" const unsigned int  stock_index_len;
#if RPC_STOCK_INDEX_PACKED
// Raw deflate (tools_bin2c.py --deflate); stock_index_len is the packed size.
#include "uzlib.h"
extern "C" const unsigned int  stock_index_raw_len;

// The catalogue as JSON, in one heap block the caller frees. Null when there is
// no block that size or the bytes do not unpack to exactly the size recorded.
static unsigned char *stock_index_unpack(void) {
    unsigned char *b = (unsigned char *)malloc(stock_index_raw_len);
    if (!b) return nullptr;
    uzlib_uncomp_t d;
    uzlib_uncompress_init(&d, nullptr, 0);         // the output is one buffer: no ring
    d.source = stock_index_data;
    d.source_limit = stock_index_data + stock_index_len;
    d.source_read_cb = nullptr;
    d.dest_start = d.dest = b;
    d.dest_limit = b + stock_index_raw_len;
    int r = uzlib_uncompress(&d);
    if (r < 0 || d.dest != d.dest_limit) { free(b); return nullptr; }
    return b;
}
#endif

// FNV-1a over the shipped catalogue: which one a firmware wrote, nothing more.
// Over the bytes as carried, so over the packed form where it is packed: the
// same catalogue always gives the same sum, and nothing is unpacked to know it.
static uint32_t stock_index_sum(void) {
    uint32_t h = 2166136261u;
    for (unsigned i = 0; i < stock_index_len; i++) { h ^= stock_index_data[i]; h *= 16777619u; }
    return h;
}
#endif

// The package catalogue this image shipped with, written out on a first boot
// so `pkg available` answers before the device has ever been online. v1 shipped
// its list the same way.
//
// Only when absent, never over the top: an index fetched with `pkg update` is
// newer than the one compiled in, and putting the shipped copy back after a
// firmware update would silently undo it.
bool stock_install_index(void) {
#if !RPC_STOCK_INDEX
    // This image carries no catalogue (CMakeLists.txt: the Pico); `pkg update`
    // fetches one the first time it is wanted.
    return true;
#else
    // The shipped CATALOGUE — what `pkg search` can offer before the device has
    // ever reached the network — belongs in the repository cache, next to
    // anything `pkg update` downloads later.
    //
    // It used to be written to /os/pkg/index.cfg, which is the list of what is
    // INSTALLED. Two unrelated things, one filename. On a device that already
    // had packages the write was skipped and nothing showed; on a fresh install
    // the catalogue got there first and became the installed list. After that
    // `pkg list` printed the catalogue as raw JSON, nothing loaded at boot
    // because none of it parses as an installed entry, and every package that
    // had been installed was simply gone. All of that from one path.
    //
    // A FIRMWARE UPDATE brings a newer catalogue, and it replaces the cached one
    // when that one is still what an earlier firmware wrote: Stock.index_sum
    // names the copy the firmware wrote, and `pkg update` clears it when it
    // writes its own (stock_index_fetched). A list fetched with `pkg update` is
    // left alone, since nothing says which of the two is newer; `pkg install`
    // fetches again when a name is missing from it (pkgfetch.cpp).
    const char *cache = "/os/pkg/repo.json";
    char want[12];
    snprintf(want, sizeof(want), "%08lx", (unsigned long)stock_index_sum());
    char had[12] = "";
    reg_get_copy("Stock.index_sum", had, sizeof(had));
    bool is_dir = false; uint32_t size = 0;
    bool cached = storage_stat(cache, &is_dir, &size) && size > 0;
    if (!stock_index_should_write(cached, had, want)) return true;
#if RPC_STOCK_INDEX_PACKED
    unsigned char *json = stock_index_unpack();
    if (!json) {
        log_add(LOG_K_WARN, "pkg: shipped catalogue could not be unpacked");
        return false;
    }
    const unsigned json_len = stock_index_raw_len;
#else
    const unsigned char *json = stock_index_data;
    const unsigned json_len = stock_index_len;
#endif
    bool wrote = storage_write_file(cache, json, json_len);
#if RPC_STOCK_INDEX_PACKED
    free(json);
#endif
    if (!wrote) {
        log_add(LOG_K_WARN, "pkg: shipped catalogue could not be written");
        return false;
    }
    reg_set("Stock.index_sum", want);
    log_addf(LOG_K_OK, "pkg: installed the shipped catalogue (%u bytes)", json_len);
    return true;
#endif
}

// `pkg update` wrote the cache: the copy there is no longer the firmware's.
void stock_index_fetched(void) {
#if RPC_STOCK_INDEX
    char had[12] = "";
    reg_get_copy("Stock.index_sum", had, sizeof(had));
    if (had[0]) reg_set("Stock.index_sum", "");
#endif
}

static void install_cacerts(void) { stock_install_cacerts(false); }

// Undo the damage on a device that already booted the broken version.
//
// The installed list is `name version` a line at a time. A file that begins
// with a brace is the shipped catalogue, written there by the bug above — and
// leaving it means every package stays invisible and every reinstall appends to
// something nothing can read. Moving it aside is safe: what is actually
// installed is the set of .app files in /pkg, and stock_install_once is about
// to put the built-in ones back.
static void repair_installed_index(void) {
    uint8_t first = 0;
    bool is_dir = false; uint32_t size = 0;
    if (!storage_stat("/os/pkg/index.cfg", &is_dir, &size) || size == 0) return;
    if (storage_read_file("/os/pkg/index.cfg", &first, 1) != 1) return;
    if (first != '{' && first != '[') return;          // an ordinary list

    storage_remove("/os/pkg/index.cfg");
    log_add(LOG_K_WARN, "pkg: the installed list held a catalogue; discarded it");
    out_warnp("pkg", "The installed-package list was holding a repository "
                     "catalogue, and has been cleared.");
    out_multi("  Built-in packages are being restored. Anything else will need");
    out_multi("  'sudo pkg install' again: the files are still there, only the list");
    out_multi("  of them was wrong.");
    // Whatever the registry thinks was placed, it no longer is as far as the
    // list is concerned. Forget it so the built-ins are written back.
    reg_set("System.Stock", "");
    for (unsigned i = 0; i < N_STOCK; i++) {
        char key[REG_KEY_MAX];
        snprintf(key, sizeof(key), "Stock.%s_len", kStock[i].name);
        reg_set(key, "");
    }
}

void stock_install_once(void) {
    install_cacerts();
    repair_installed_index();
    stock_install_index();
    for (unsigned i = 0; i < N_STOCK; i++) {
        bool is_update = false;
        if (!stock_should_place(kStock[i], &is_update)) continue;

        // A user-removed package that has NOT changed is left alone above. One
        // that has changed is reinstalled even if it was removed — the firmware
        // shipping a new version is a clear enough intent, and `pkg remove`
        // still works afterwards.
        if (stock_place(kStock[i], /*quiet*/!is_update)) {
            stock_record(kStock[i]);
            if (is_update)
                out_okp("pkg", "Updated built-in package '%s' to match the firmware.",
                        kStock[i].name);
        }
    }
    reg_set("System.Stock", "true");
}

static int cmd_stock(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "list")) {
        out_info("Packages built into this firmware:");
        for (unsigned i = 0; i < N_STOCK; i++)
            out_multi("  %s%-12s%s %u B", C_CYAN, kStock[i].name, C_RESET, *kStock[i].len);
        return 0;
    }
    // Reinstall them all, or one by name.
    int done = 0;
    for (unsigned i = 0; i < N_STOCK; i++) {
        if (argc >= 2 && strcmp(argv[1], kStock[i].name) != 0) continue;
        if (stock_place(kStock[i], /*quiet*/false)) done++;
    }
    if (!done) {
        out_warn("Nothing to restore. 'stock list' shows what is built in.");
        return 1;
    }
    return 0;
}

void stock_register(void) {
    // Installing, even a package the firmware carries, needs sudo. Listing does not.
    static const Command c{"stock", "restore a built-in package", cmd_stock, nullptr,
                           LEVEL_USER, FORMS_STOCK};
    cmd_register(&c);
}
