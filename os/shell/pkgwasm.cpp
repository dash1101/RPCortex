// WebAssembly apps in `pkg`: install, remove, and the list the wasm package
// reads to register their commands.
//
// A .wasm app is not loaded by the OS the way an .app is. It is a file in
// /os/pkg that the wasm package (os/apps/wasm) interprets, and that package
// registers one command per app from WASM_APPS when it loads. So installing one
// is: read it (core/wasmcheck: what it calls itself and whether anything about
// its shape rules it out), copy it into place, record it in the package index
// (pkg list, pkg upgrade) and in WASM_APPS, have the runtime load and validate
// it in full (`wasm check`), and load the runtime again so the new command
// exists. Nothing here runs any of its code.
//
// Every board's image has this, whether or not the wasm package is installed:
// `pkg install` must be able to say what a .wasm needs rather than call it an
// invalid package.
#include "pkgwasm.h"
#include "apps.h"
#include "command.h"
#include "out.h"
#include "storage.h"
#include "wasmcheck.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PKG_DIR    "/os/pkg"
#define WASM_APPS  PKG_DIR "/wasm.idx"
#define WASM_PKG   "wasm"
// The largest module the runtime would ever start: an app's module and memory
// together get at most 64 KB (RPCW_BUDGET_MAX), and the module may be half.
#define WASM_FILE_MAX (32u * 1024u)
#define WASM_CHECK_REFUSED 3     // `wasm check`'s "this runtime will not run it"

bool pkg_load_one(const char *name);           // pkg.cpp
void pkg_index_add(const char *name, const char *version);
void pkg_index_remove(const char *name);
int  shell_run_line_now(char *line);           // shell.cpp

static void wasm_path(const char *name, char *out, size_t cap) {
    snprintf(out, cap, "%s/%s.wasm", PKG_DIR, name);
}

bool pkg_wasm_is(const char *file) {
    uint8_t head[8];
    return storage_read_at(file, 0, head, sizeof(head)) == sizeof(head) &&
           wasmcheck_is_wasm(head, sizeof(head));
}

bool pkg_wasm_installed(const char *name) {
    char path[48];
    wasm_path(name, path, sizeof(path));
    bool dir = false;
    return storage_stat(path, &dir, nullptr) && !dir;
}

// WASM_APPS without `name`'s line, and with `line` (if any) added.
static void apps_list_set(const char *name, const char *line) {
    const uint32_t cap = 2048;
    char *buf = (char *)malloc(cap);
    char *out = (char *)malloc(cap);
    if (!buf || !out) { free(buf); free(out); return; }
    uint32_t n = storage_read_file(WASM_APPS, (uint8_t *)buf, cap - 1);
    buf[n] = 0;
    uint32_t w = 0;
    size_t nl = strlen(name);
    for (char *p = buf; *p; ) {
        char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        bool mine = len > nl && !strncmp(p, name, nl) && p[nl] == '\t';
        if (!mine && len && w + len + 1 < cap) {
            memcpy(out + w, p, len);
            w += (uint32_t)len;
            out[w++] = '\n';
        }
        if (!e) break;
        p = e + 1;
    }
    if (line) {
        size_t len = strlen(line);
        if (w + len + 1 < cap) {
            memcpy(out + w, line, len);
            w += (uint32_t)len;
            out[w++] = '\n';
        }
    }
    storage_write_file(WASM_APPS, (const uint8_t *)out, w);
    free(buf);
    free(out);
}

// Load the runtime again, so it registers the commands WASM_APPS now lists
// (an on-demand package notes them and unloads). Not while it is running an
// app: then the change is seen at the next boot.
static void runtime_reload(bool quiet) {
#if RPC_WASM_BUILTIN
    if (wasm_builtin_busy()) {
        if (!quiet) out_warn("A WebAssembly app is running; the change shows at the next boot.");
        return;
    }
    wasm_builtin_load();
    return;
#endif
    if (apps_resident(WASM_PKG)) {
        if (!quiet) out_warn("The wasm package is running; the change shows at the next boot.");
        return;
    }
    pkg_load_one(WASM_PKG);
}

bool pkg_wasm_runtime_installed(void) {
    if (RPC_WASM_BUILTIN) return true;
    bool dir = false;
    return storage_stat(PKG_DIR "/" WASM_PKG ".app", &dir, nullptr) && !dir;
}

bool pkg_wasm_install(const char *file, bool quiet, bool consume) {
    bool dir = false;
    uint32_t size = 0;
    if (!storage_stat(file, &dir, &size) || dir) { out_err("No such file: %s", file); return false; }
    if (size > WASM_FILE_MAX) {
        out_err("%s is %lu bytes; a WebAssembly app can be at most %lu.", file,
                (unsigned long)size, (unsigned long)WASM_FILE_MAX);
        return false;
    }
    uint8_t *buf = (uint8_t *)malloc(size ? size : 1);
    if (!buf) { out_err("Not enough memory to read %s.", file); return false; }
    uint32_t got = storage_read_file(file, buf, size);
    WasmInfo info;
    WasmCheck rc = got == size ? wasmcheck_parse(buf, size, &info) : WASMCHECK_TRUNCATED;
    if (rc != WASMCHECK_OK) {
        free(buf);
        out_err("Not a WebAssembly app this OS can run: %s.", wasmcheck_str(rc));
        if (rc == WASMCHECK_FOREIGN_IMPORT) {
            out_multi("  It imports %s.%s.", info.bad_module, info.bad_field);
            if (!strncmp(info.bad_module, "wasi", 4))
                out_multi("  That is WASI (printf, malloc's sbrk, ...): use the rpc calls instead.");
        }
        return false;
    }
    if (!info.has_app) {
        free(buf);
        out_err("%s has no rpc_app section, which names the app and its version.", file);
        out_multi("  Build it with RPC_APP(...) (C) or rpc_app!(...) (Rust); 'wasm run' runs it as it is.");
        return false;
    }
    if (!info.has_entry) {
        free(buf);
        out_err("%s has no entry point: export rpc_main (RPC_MAIN in C).", file);
        return false;
    }
    const char *name = info.name;

    // A name somebody else already answers to: the runtime itself, a native
    // package, or any command, an alias included (`count` is wc's, and an app
    // called count installed and was never run: the alias answered first). A
    // reinstall of this same app is fine.
    char app_path[48];
    snprintf(app_path, sizeof(app_path), "%s/%s.app", PKG_DIR, name);
    bool app_exists = storage_stat(app_path, &dir, nullptr);
    bool reinstall = pkg_wasm_installed(name);
    if (!strcmp(name, WASM_PKG) || app_exists || (!reinstall && cmd_resolve(name))) {
        free(buf);
        out_err("'%s' is already the name of %s.", name,
                app_exists || !strcmp(name, WASM_PKG) ? "a package" : "a command");
        return false;
    }
    if (!pkg_wasm_runtime_installed()) {
        free(buf);
        out_err("WebAssembly apps run on the 'wasm' package, which is not installed.");
        out_multi("  'sudo pkg install wasm' adds it; then install this app again.");
        return false;
    }

    char path[48];
    wasm_path(name, path, sizeof(path));
    bool placed = consume ? storage_rename(file, path) : false;
    if (!placed) placed = storage_write_file(path, buf, size);
    free(buf);
    if (!placed) { out_err("Could not write %s (is the filesystem full?).", path); return false; }

    char line[96];
    snprintf(line, sizeof(line), "%s\t%s\t%s", name, info.version, info.help);
    apps_list_set(name, line);

    // The full check: the runtime parses and validates every function and
    // confirms the app fits this board. 0 is valid and WASM_CHECK_REFUSED
    // refused (os/apps/wasm/wasm.cpp). Anything else keeps the app and says
    // so, since running it checks it again: no memory to load it just now, or
    // the runtime itself not loading, which through rpc exec on a Pico is the
    // usual case and which the shell answers with 1. That is why "refused" is
    // not 1.
    char check[80];
    snprintf(check, sizeof(check), "wasm check -q %s", path);
    int crc = shell_run_line_now(check);
    if (crc == WASM_CHECK_REFUSED) {
        storage_remove(path);
        apps_list_set(name, nullptr);
        runtime_reload(true);
        out_err("'%s' was not installed: the runtime refused it (above).", name);
        return false;
    }
    pkg_index_add(name, info.version);
    runtime_reload(quiet);
    if (crc != 0)
        out_warn("'%s' is installed, but could not be checked now (memory); running it checks it.", name);
    if (!quiet) out_okp("pkg", "Installed %s %s (WebAssembly, %lu bytes).", name, info.version,
                        (unsigned long)size);
    return true;
}

bool pkg_wasm_remove(const char *name) {
    char path[48];
    wasm_path(name, path, sizeof(path));
    bool ok = storage_remove(path);
    apps_list_set(name, nullptr);
    pkg_index_remove(name);
    runtime_reload(true);
    if (ok) out_okp("pkg", "Removed %s", name);
    else    out_err("Could not remove %s", path);
    return ok;
}
