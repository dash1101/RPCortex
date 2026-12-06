// wasm: runs WebAssembly apps.
//
// One .wasm runs on every board this OS supports, the ESP32-S3 included,
// because nothing in it is machine code: this package interprets it (WAMR's
// classic interpreter, vendored in os/wamr) and every call it makes to the
// outside world is one of the "rpc" imports in imports.cpp, each checked
// against the app's own memory. An app cannot reach the OS's memory or the
// hardware's registers by any instruction it can contain, which on an RP2040
// (no memory protection for packages) is the only way an untrusted program can
// be run safely at all.
//
// An app is installed with `pkg install hello.wasm`, which puts it in /os/pkg
// beside the native packages. When this package loads (at boot, and again
// after each such install) it registers one command per installed app, named by
// the app's rpc_app section, so `hello` then runs it. It is an on-demand
// package: it is in memory only while one of those commands runs.
#include "rpc_app.h"
#include "wasmrt.h"
#include "imports.h"
#include "../../core/wasmcheck.h"
#include <stdio.h>
#include <string.h>

#if defined(RPC_WASM_BUILTIN) && RPC_WASM_BUILTIN
// BUILT INTO THE FIRMWARE, on a board that cannot load a package (the
// ESP32-S3, ESP32.md): no header, app_main is renamed by the build, and its
// commands are built-ins (os/esp32/wasm_builtin.cpp has why).
#include "command.h"
#else
// On an RP2350 this package runs sandboxed and its heap is an arena: 72 KB of
// one is the 64 KB an app may have (RPCW_BUDGET_MAX) and the bookkeeping. See
// RPC_APP_HEAP_KB in rpc_app.h.
RPC_APP_VER_FLAGS("wasm", "1.0", RPC_APP_F_ON_DEMAND | RPC_APP_HEAP_KB(72));
#endif

#define PKG_DIR "/os/pkg"
// `wasm check`'s answers besides 0; shell/pkgwasm.cpp uses the same numbers.
#define WASM_CHECK_REFUSED 3
#define WASM_CHECK_UNSURE  4
#define APPS_MAX 16

// The commands registered for installed apps. Their names and help lines must
// outlive app_main: the command table points at them.
struct AppCmd { char name[20]; char help[48]; };
static AppCmd   g_apps[APPS_MAX];
static unsigned g_napps;

// strrchr is not in the package ABI.
static const char *last_of(const char *s, char c) {
    const char *hit = nullptr;
    for (; *s; s++) if (*s == c) hit = s;
    return hit;
}

// An argument as an absolute path. A package has no working directory of its
// own, so a relative one is taken from the shell's (`pwd`).
static bool abs_path(const char *in, char *out, unsigned cap) {
    if (in[0] == '/') {
        if (strlen(in) >= cap) return false;
        strcpy(out, in);
        return true;
    }
    char cwd[160];
    if (fw_shell_run("pwd", cwd, sizeof(cwd)) != 0) return false;
    size_t n = strlen(cwd);
    while (n && (cwd[n - 1] == '\n' || cwd[n - 1] == '\r' || cwd[n - 1] == ' ')) cwd[--n] = 0;
    const char *sep = (n && cwd[n - 1] == '/') ? "" : "/";
    int w = snprintf(out, cap, "%s%s%s", cwd, sep, in);
    return w > 0 && (unsigned)w < cap;
}

static void print_stats(const RpcwStats &st) {
    fw_printf("[wasm] file %u B, memory %u B, peak %u of %u B allowed, load %u.%03u ms, run %u.%03u ms\n",
              (unsigned)st.file_bytes, (unsigned)st.memory_bytes, (unsigned)st.peak,
              (unsigned)st.budget, (unsigned)(st.load_us / 1000), (unsigned)(st.load_us % 1000),
              (unsigned)(st.run_us / 1000), (unsigned)(st.run_us % 1000));
}

// An installed app's command: argv[0] is its name, and its module is
// /os/pkg/<name>.wasm.
static int app_cmd(int argc, char **argv) {
    char path[64];
    snprintf(path, sizeof(path), "%s/%s.wasm", PKG_DIR, argv[0]);
    RpcwStats st;
    memset(&st, 0, sizeof(st));
    return wasmrt_run(path, argv[0], argc, argv, &st);
}

static int usage(void) {
    fw_printf("Usage:\n");
    fw_printf("  wasm run [-v] <file.wasm> [args]   run an app without installing it\n");
    fw_printf("  wasm check [-q] <file.wasm>        load and validate it, and say whether it fits\n");
    fw_printf("  wasm info <file.wasm>              its name, version, imports and memory\n");
    fw_printf("  wasm list                          the installed apps\n");
    fw_printf("Install one with 'pkg install <file.wasm>'; it becomes a command.\n");
    fw_printf("Runtime: WAMR classic interpreter, import module rpc API %d.%d; an app gets up\n"
              "to %u KB for its module, memory and stack, as much of that as the board has free.\n",
              RPCW_API_MAJOR, RPCW_API_MINOR, (unsigned)(RPCW_BUDGET_MAX / 1024));
    return 1;
}

static int do_info(const char *path) {
    if (!fw_file_exists(path)) { fw_printf("wasm: no such file: %s\n", path); return 1; }
    uint32_t size = fw_file_size(path);
    uint8_t *buf = wasmrt_scratch(size ? size : 1);
    if (!buf) { fw_printf("wasm: an app is running, or there is no memory to read it\n"); return 1; }
    uint32_t n = fw_file_read(path, buf, size);
    WasmInfo info;
    WasmCheck rc = wasmcheck_parse(buf, n, &info);
    wasmrt_scratch_done(buf);
    fw_printf("%s: %u bytes\n", path, (unsigned)n);
    if (rc != WASMCHECK_OK) {
        fw_printf("  not runnable: %s", wasmcheck_str(rc));
        if (rc == WASMCHECK_FOREIGN_IMPORT) fw_printf(" (%s.%s)", info.bad_module, info.bad_field);
        fw_printf("\n");
        return 1;
    }
    if (info.has_app)
        fw_printf("  app      %s %s  %s\n", info.name, info.version, info.help);
    else
        fw_printf("  app      (no rpc_app section: runs with 'wasm run', cannot be installed)\n");
    fw_printf("  imports  %u from rpc\n", (unsigned)info.import_count);
    fw_printf("  entry    %s\n", info.has_entry ? "yes" : "none (needs rpc_main or _start)");
    if (info.has_memory)
        fw_printf("  memory   %u page(s) declared%s\n", (unsigned)info.mem_min_pages,
                  info.mem_growable ? ", growable" : "");
    else
        fw_printf("  memory   none\n");
    return 0;
}

static int do_list(void) {
    if (!g_napps) { fw_printf("No WebAssembly apps are installed.\n"); return 0; }
    for (unsigned i = 0; i < g_napps; i++)
        fw_printf("  %-16s %s\n", g_apps[i].name, g_apps[i].help);
    return 0;
}

static int wasm_cmd(int argc, char **argv) {
    if (argc < 2) return usage();
    const char *sub = argv[1];
    if (!strcmp(sub, "list")) return do_list();
    if (argc < 3) return usage();
    char path[160];

    if (!strcmp(sub, "run")) {
        int at = 2;
        bool verbose = false;
        if (!strcmp(argv[at], "-v")) { verbose = true; at++; }
        if (at >= argc) return usage();
        if (!abs_path(argv[at], path, sizeof(path))) { fw_printf("wasm: path too long\n"); return 1; }
        // The app sees its own name first, as an installed one does.
        char name[20];
        const char *base = last_of(path, '/');
        base = base ? base + 1 : path;
        snprintf(name, sizeof(name), "%s", base);
        char *dot = (char *)last_of(name, '.');
        if (dot) *dot = 0;
        // A copy of the list: the shell's own argv is not this package's to
        // write (on an RP2350 it is not even in reach).
        char *av[16];
        int ac = 0;
        av[ac++] = name;
        for (int i = at + 1; i < argc && ac < 16; i++) av[ac++] = argv[i];
        RpcwStats st;
        memset(&st, 0, sizeof(st));
        int code = wasmrt_run(path, name, ac, av, &st);
        if (verbose) {
            print_stats(st);
            fw_printf("[wasm] exit %d\n", code);
        }
        return code;
    }
    bool quiet = argc >= 4 && !strcmp(argv[2], "-q");
    if (!abs_path(argv[quiet ? 3 : 2], path, sizeof(path))) { fw_printf("wasm: path too long\n"); return 1; }
    if (!strcmp(sub, "check")) {
        // pkg install runs `wasm check -q` and acts on the answer: 0 valid,
        // WASM_CHECK_REFUSED, or WASM_CHECK_UNSURE (no memory to load it just
        // now). Neither is 1, which the shell itself answers when it cannot
        // run this command at all, and which must not read as "refused".
        RpcwStats st;
        memset(&st, 0, sizeof(st));
        int rc = wasmrt_check(path, &st);
        if (rc == 0 && !quiet)
            fw_printf("%s: valid; memory %u B, %u of the %u B it may use here at its peak\n", path,
                      (unsigned)st.memory_bytes, (unsigned)st.peak, (unsigned)st.budget);
        return rc == 0 ? 0 : rc == 1 ? WASM_CHECK_REFUSED : WASM_CHECK_UNSURE;
    }
    if (!strcmp(sub, "info")) return do_info(path);
    return usage();
}

// One command per installed app, from the list `pkg install` keeps
// (WASM_APPS: a line per app, "name<TAB>version<TAB>help"). Not from reading
// the modules: this runs on every load of the package, which for an on-demand
// package is every time one of its commands is typed, and it must stay cheap
// and inside the default heap.
#define WASM_APPS PKG_DIR "/wasm.idx"

static void register_apps(void) {
    g_napps = 0;
    char *buf = (char *)fw_malloc(2048);
    if (!buf) return;
    uint32_t n = fw_file_exists(WASM_APPS) ? fw_file_read(WASM_APPS, buf, 2047) : 0;
    buf[n] = 0;
    for (char *line = buf; *line && g_napps < APPS_MAX; ) {
        char *end = strchr(line, '\n');
        if (end) *end = 0;
        char *tab1 = strchr(line, '\t');
        char *tab2 = tab1 ? strchr(tab1 + 1, '\t') : nullptr;
        if (tab1) *tab1 = 0;
        AppCmd &a = g_apps[g_napps];
        char path[64];
        // Only a name pkg would have accepted, and only while its module is there.
        if (wasmcheck_name_ok(line) &&
            snprintf(path, sizeof(path), "%s/%s.wasm", PKG_DIR, line) < (int)sizeof(path) &&
            fw_file_exists(path)) {
            snprintf(a.name, sizeof(a.name), "%s", line);
            snprintf(a.help, sizeof(a.help), "%s", tab2 && tab2[1] ? tab2 + 1 : "a WebAssembly app");
            if (rpc_register_command(a.name, a.help, app_cmd)) g_napps++;
            else {
                char msg[80];
                snprintf(msg, sizeof(msg), "wasm: '%s' is already a command; the app was not added", a.name);
                fw_log(1, msg);
            }
        }
        if (!end) break;
        line = end + 1;
    }
    fw_free(buf);
}

extern "C" int app_main(int arg) {
    (void)arg;
#if defined(RPC_WASM_BUILTIN) && RPC_WASM_BUILTIN
    // Built in, this runs at boot and again after every install or removal of
    // an app, and nothing unloads it in between: the commands it registered
    // last time are still in the table, which points at g_apps' names, and
    // register_apps is about to rewrite those. So they go first.
    cmd_remove_fn(app_cmd);
    cmd_remove_fn(wasm_cmd);
#endif
    rpc_register_command("wasm", "run WebAssembly apps (wasm run|check|info|list)", wasm_cmd);
    register_apps();
    return 0;
}
