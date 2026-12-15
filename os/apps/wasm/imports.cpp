// The "rpc" import module. See imports.h for the rules; PACKAGES.md for the
// list as an app author sees it.
//
// Every function here is a WAMR "raw" native: it receives the app's arguments
// as 64-bit slots and writes its result into the first. The signatures given to
// WAMR use plain i32/i64 and never '*' or '$', on purpose: WAMR would then
// translate pointers itself, and the check that matters would be one this file
// cannot be tested for. Instead every pointer goes through span() below, which
// the host test (os/host/wasmrt_test.cpp) breaks to prove it is the thing
// standing between an app and the OS's memory.
#include "imports.h"
#include "rpc_app.h"
#include <stdio.h>
#include <string.h>

uint32_t rpcw_poll_countdown = RPCW_POLL_EVERY;

static RpcwRun *g_run;          // one app at a time (wasmrt.cpp refuses a second)
static uint32_t g_last_yield;

bool rpcw_span_ok(uint64_t size, uint32_t off, uint32_t len) {
    // In 64 bits, so off + len cannot wrap: 0xfffffff0 + 0x20 is past the end,
    // not 0x10.
    return (uint64_t)off + (uint64_t)len <= size;
}

// The app's memory at [off, off+len), or null after trapping it. A zero-length
// span at the very end is fine (an empty write), one past it is not.
static uint8_t *span(wasm_exec_env_t env, uint32_t off, uint32_t len, const char *what) {
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(env);
    wasm_memory_inst_t mem = wasm_runtime_get_default_memory(inst);
    if (mem) {
        uint64_t size = wasm_memory_get_cur_page_count(mem) * wasm_memory_get_bytes_per_page(mem);
        if (rpcw_span_ok(size, off, len))
            return (uint8_t *)wasm_memory_get_base_address(mem) + off;
    }
    char msg[64];
    // `what` is always one of this file's own literals, never the app's bytes.
    snprintf(msg, sizeof(msg), "rpc.%s: buffer outside the app's memory", what);
    wasm_runtime_set_exception(inst, msg);
    return nullptr;
}

// An app's (pointer, length) string as a C string in `out`. False when the
// pointer is bad (the app has been trapped) or the string does not fit
// (*too_long set; the call answers -1 rather than trapping, since a long name
// is an error, not an attack).
static bool cstr(wasm_exec_env_t env, uint32_t off, uint32_t len, char *out, uint32_t cap,
                 const char *what, bool *too_long) {
    *too_long = false;
    const uint8_t *p = span(env, off, len, what);
    if (!p) return false;
    if (len >= cap) { *too_long = true; return false; }
    memcpy(out, p, len);
    out[len] = 0;
    // An embedded NUL would make the OS see a shorter name than the app asked
    // for; refuse it rather than act on a different path.
    if (strlen(out) != len) { *too_long = true; return false; }
    return true;
}

#define ARG_I32(i)  (*(int32_t *)&args[i])
#define ARG_U32(i)  (*(uint32_t *)&args[i])
#define RET_I32(v)  (*(int32_t *)args = (int32_t)(v))
#define RET_I64(v)  (*(int64_t *)args = (int64_t)(v))
#define TRAPPED(env) (wasm_runtime_get_exception(wasm_runtime_get_module_inst(env)) != nullptr)

// Paths: absolute, as for a native package; up to 255 characters, littlefs's limit.
#define PATH_CAP 256

// A string argument pair (index i, i+1) as a path. On a bad pointer returns
// from the native (the trap is already set); on a bad length returns -1.
// A relative path is taken from the shell's working directory, as a native
// command's would be: an app has no working directory of its own, and before
// this every relative name it was given was looked for under /. The directory
// is asked for once per run (rpcw_imports_begin forgets it), on first need.
static char   g_cwd[PATH_CAP];
static int8_t g_cwd_state;          // 0 not asked yet, 1 known, -1 could not ask: /

// Appends the segments of src to out (o bytes used), taking out "." and ".."
// and folding runs of "/". False when it would not fit.
static bool add_segments(char *out, size_t cap, size_t *o, const char *src) {
    for (const char *q = src; *q;) {
        while (*q == '/') q++;
        const char *e = q;
        while (*e && *e != '/') e++;
        size_t len = (size_t)(e - q);
        if (len == 0 || (len == 1 && q[0] == '.')) {
        } else if (len == 2 && q[0] == '.' && q[1] == '.') {
            while (*o && out[*o - 1] != '/') (*o)--;
            if (*o) (*o)--;
        } else {
            if (*o + 1 + len >= cap) return false;
            out[(*o)++] = '/';
            memcpy(out + *o, q, len);
            *o += len;
        }
        q = e;
    }
    return true;
}

static bool rpcw_abs(char *path, uint32_t cap) {
    if (path[0] == '/') return true;
    if (g_cwd_state == 0) {
        g_cwd_state = -1;
        if (fw_shell_run("pwd", g_cwd, sizeof(g_cwd)) == 0) {
            size_t n = strlen(g_cwd);
            while (n && (g_cwd[n - 1] == '\n' || g_cwd[n - 1] == '\r' || g_cwd[n - 1] == ' ')) g_cwd[--n] = 0;
            if (n && g_cwd[0] == '/') g_cwd_state = 1;
        }
    }
    char out[PATH_CAP];
    size_t o = 0;
    if (g_cwd_state == 1 && !add_segments(out, sizeof(out), &o, g_cwd)) return false;
    if (!add_segments(out, sizeof(out), &o, path)) return false;
    if (!o) out[o++] = '/';
    out[o] = 0;
    if (o >= cap) return false;
    memcpy(path, out, o + 1);
    return true;
}

#define GET_PATH(var, i, what)                                                   \
    char var[PATH_CAP];                                                          \
    do {                                                                         \
        bool too_long_;                                                          \
        if (!cstr(env, ARG_U32(i), ARG_U32((i) + 1), var, sizeof(var), what,     \
                  &too_long_)) {                                                 \
            if (too_long_) RET_I32(-1);                                          \
            return;                                                              \
        }                                                                        \
        if (!rpcw_abs(var, sizeof(var))) { RET_I32(-1); return; }                \
    } while (0)

// --- the console -------------------------------------------------------------

static void n_write(wasm_exec_env_t env, uint64_t *args) {
    uint32_t off = ARG_U32(0), len = ARG_U32(1);
    const uint8_t *p = span(env, off, len, "write");
    if (!p) return;
    // In pieces, through "%.*s": the app's bytes are data, never a format.
    for (uint32_t done = 0; done < len; ) {
        uint32_t n = len - done > 256 ? 256 : len - done;
        fw_printf("%.*s", (int)n, (const char *)p + done);
        done += n;
    }
    RET_I32(len);
}

static void n_read_line(wasm_exec_env_t env, uint64_t *args) {
    uint32_t off = ARG_U32(0), cap = ARG_U32(1);
    if (cap == 0) { RET_I32(-1); return; }
    if (cap > 0x7fffffff) cap = 0x7fffffff;
    char *p = (char *)span(env, off, cap, "read_line");
    if (!p) return;
    RET_I32(fw_line_read(p, (int)cap));
}

static void n_log(wasm_exec_env_t env, uint64_t *args) {
    int32_t level = ARG_I32(0);
    char text[120];
    bool too_long;
    uint32_t len = ARG_U32(2);
    if (len >= sizeof(text)) len = sizeof(text) - 1;   // a log line is cut, not refused
    if (!cstr(env, ARG_U32(1), len, text, sizeof(text), "log", &too_long)) {
        if (!too_long) return;
        RET_I32(-1);
        return;
    }
    char line[160];
    snprintf(line, sizeof(line), "%s: %s", g_run && g_run->app ? g_run->app : "wasm", text);
    fw_log(level < 0 ? 0 : level > 2 ? 2 : level, line);
    RET_I32(0);
}

// --- arguments ---------------------------------------------------------------

static void n_arg_count(wasm_exec_env_t env, uint64_t *args) {
    (void)env;
    RET_I32(g_run ? g_run->argc : 0);
}

// Copies argument i (0 is the command name) into the buffer and returns its
// full length, which may be more than was copied; -1 when there is no such
// argument.
static void n_arg(wasm_exec_env_t env, uint64_t *args) {
    int32_t i = ARG_I32(0);
    uint32_t off = ARG_U32(1), cap = ARG_U32(2);
    if (!g_run || i < 0 || i >= g_run->argc) { RET_I32(-1); return; }
    const char *a = g_run->argv[i];
    uint32_t n = (uint32_t)strlen(a);
    uint32_t k = n < cap ? n : cap;
    uint8_t *p = span(env, off, k, "arg");
    if (!p) return;
    memcpy(p, a, k);
    RET_I32(n);
}

// --- time and control ------------------------------------------------------------

static void n_millis(wasm_exec_env_t env, uint64_t *args) { (void)env; RET_I32(fw_millis()); }
static void n_micros(wasm_exec_env_t env, uint64_t *args) { (void)env; RET_I32(fw_micros()); }

// Sleeps, but in short steps that each look for Ctrl+C: an app asleep for a
// minute must still stop when asked. Returns 1 when it was asked to stop.
static void n_sleep_ms(wasm_exec_env_t env, uint64_t *args) {
    (void)env;
    uint32_t ms = ARG_U32(0);
    while (ms) {
        uint32_t step = ms > 50 ? 50 : ms;
        fw_task_sleep_ms(step);
        ms -= step;
        if (fw_task_should_stop()) { RET_I32(1); return; }
    }
    RET_I32(0);
}

static void n_should_stop(wasm_exec_env_t env, uint64_t *args) {
    (void)env;
    RET_I32(fw_task_should_stop() ? 1 : 0);
}

static void n_yield(wasm_exec_env_t env, uint64_t *args) {
    (void)env; (void)args;
    fw_task_yield();
}

static void n_exit(wasm_exec_env_t env, uint64_t *args) {
    if (g_run) { g_run->exited = true; g_run->exit_code = ARG_I32(0); }
    // An exception is how WAMR unwinds; wasmrt.cpp recognises this one.
    wasm_runtime_set_exception(wasm_runtime_get_module_inst(env), "rpc.exit");
}

// Seven i32s: year, month, day, hour, minute, second, weekday. Returns 1 when
// the clock has been set, 0 when it is only counting from boot.
static void n_time(wasm_exec_env_t env, uint64_t *args) {
    int32_t *p = (int32_t *)span(env, ARG_U32(0), 28, "time");
    if (!p) return;
    FwTime t;
    memset(&t, 0, sizeof(t));
    int ok = fw_time_get(&t);
    int32_t v[7] = {t.year, t.month, t.day, t.hour, t.minute, t.second, t.weekday};
    memcpy(p, v, sizeof(v));
    RET_I32(ok ? 1 : 0);
}

static void n_random(wasm_exec_env_t env, uint64_t *args) { (void)env; RET_I32((uint32_t)fw_random()); }

static void n_board(wasm_exec_env_t env, uint64_t *args) {
    uint32_t off = ARG_U32(0), cap = ARG_U32(1);
    char b[32];
    if (fw_board(b, sizeof(b)) <= 0) b[0] = 0;
    uint32_t n = (uint32_t)strlen(b), k = n < cap ? n : cap;
    uint8_t *p = span(env, off, k, "board");
    if (!p) return;
    memcpy(p, b, k);
    RET_I32(n);
}

static void n_api_version(wasm_exec_env_t env, uint64_t *args) {
    (void)env;
    RET_I32((RPCW_API_MAJOR << 16) | RPCW_API_MINOR);
}

// --- files ---------------------------------------------------------------------
//
// With the rights of whoever runs the app, exactly as for a native package: the
// OS's own file calls do the permission checks, and /os and /etc need sudo.

static void n_file_read(wasm_exec_env_t env, uint64_t *args) {
    GET_PATH(path, 0, "file_read");
    uint32_t at = ARG_U32(2), off = ARG_U32(3), cap = ARG_U32(4);
    uint8_t *p = span(env, off, cap, "file_read");
    if (!p) return;
    if (!fw_file_exists(path)) { RET_I32(-1); return; }
    RET_I32(fw_file_read_at(path, at, p, cap));
}

static void n_file_write(wasm_exec_env_t env, uint64_t *args) {
    GET_PATH(path, 0, "file_write");
    const uint8_t *p = span(env, ARG_U32(2), ARG_U32(3), "file_write");
    if (!p) return;
    RET_I32(fw_file_write(path, p, ARG_U32(3)) ? 0 : -1);
}

static void n_file_append(wasm_exec_env_t env, uint64_t *args) {
    GET_PATH(path, 0, "file_append");
    const uint8_t *p = span(env, ARG_U32(2), ARG_U32(3), "file_append");
    if (!p) return;
    RET_I32(fw_file_append(path, p, ARG_U32(3)) ? 0 : -1);
}

static void n_file_size(wasm_exec_env_t env, uint64_t *args) {
    GET_PATH(path, 0, "file_size");
    RET_I32(fw_file_exists(path) ? (int32_t)fw_file_size(path) : -1);
}

static void n_file_remove(wasm_exec_env_t env, uint64_t *args) {
    GET_PATH(path, 0, "file_remove");
    RET_I32(fw_file_remove(path) ? 0 : -1);
}

static void n_file_rename(wasm_exec_env_t env, uint64_t *args) {
    GET_PATH(from, 0, "file_rename");
    GET_PATH(to, 2, "file_rename");
    RET_I32(fw_file_rename(from, to) ? 0 : -1);
}

static void n_mkdir(wasm_exec_env_t env, uint64_t *args) {
    GET_PATH(path, 0, "mkdir");
    RET_I32(fw_mkdir(path) ? 0 : -1);
}

static void n_dir_count(wasm_exec_env_t env, uint64_t *args) {
    GET_PATH(path, 0, "dir_count");
    RET_I32(fw_dir_count(path));
}

// Entry `index` of a directory: its name into the buffer (returning the full
// length), and at `info` two u32s, its size and 1 for a directory. 0 past the
// last entry; -1 when the directory cannot be read.
static void n_dir_entry(wasm_exec_env_t env, uint64_t *args) {
    GET_PATH(path, 0, "dir_entry");
    uint32_t index = ARG_U32(2), off = ARG_U32(3), cap = ARG_U32(4), info = ARG_U32(5);
    uint8_t *ip = span(env, info, 8, "dir_entry");
    if (!ip) return;
    FwDirEntry e;
    memset(&e, 0, sizeof(e));
    int r = fw_dir_entry(path, index, &e);
    if (r <= 0) { RET_I32(r < 0 ? -1 : 0); return; }
    uint32_t n = 0;
    while (n < sizeof(e.name) && e.name[n]) n++;
    uint32_t k = n < cap ? n : cap;
    uint8_t *p = span(env, off, k, "dir_entry");
    if (!p) return;
    memcpy(p, e.name, k);
    uint32_t v[2] = {e.size, e.is_dir ? 1u : 0u};
    memcpy(ip, v, 8);
    RET_I32(n);
}

// --- the full-screen terminal ----------------------------------------------------

static void n_tui_begin(wasm_exec_env_t env, uint64_t *args) {
    (void)env;
    fw_tui_begin();
    int w = 0, h = 0;
    fw_tui_size(&w, &h);
    if (!w || !h) { fw_tui_end(); RET_I32(0); return; }
    if (g_run) g_run->tui_open = true;
    RET_I32(1);
}

static void n_tui_end(wasm_exec_env_t env, uint64_t *args) {
    (void)env; (void)args;
    if (g_run && g_run->tui_open) { fw_tui_end(); g_run->tui_open = false; }
}

// The TUI calls do nothing until tui_begin has succeeded: the grid they draw
// into does not exist before it.
#define TUI_OPEN() (g_run && g_run->tui_open)

static void n_tui_size(wasm_exec_env_t env, uint64_t *args) {
    (void)env;
    int w = 0, h = 0;
    if (TUI_OPEN()) fw_tui_size(&w, &h);
    RET_I32(((w & 0xffff) << 16) | (h & 0xffff));
}

static void n_tui_clear(wasm_exec_env_t env, uint64_t *args) {
    (void)env; (void)args;
    if (TUI_OPEN()) fw_tui_clear();
}

static void n_tui_text(wasm_exec_env_t env, uint64_t *args) {
    char text[256];
    bool too_long;
    uint32_t len = ARG_U32(3);
    if (len >= sizeof(text)) len = sizeof(text) - 1;    // wider than any terminal: cut
    if (!cstr(env, ARG_U32(2), len, text, sizeof(text), "tui_text", &too_long)) return;
    if (TUI_OPEN()) fw_tui_text(ARG_I32(0), ARG_I32(1), text, (unsigned char)ARG_U32(4),
                                (unsigned char)ARG_U32(5));
}

static void n_tui_box(wasm_exec_env_t env, uint64_t *args) {
    char title[128];
    bool too_long;
    uint32_t len = ARG_U32(5);
    if (len >= sizeof(title)) len = sizeof(title) - 1;
    if (!cstr(env, ARG_U32(4), len, title, sizeof(title), "tui_box", &too_long)) return;
    if (TUI_OPEN()) fw_tui_box(ARG_I32(0), ARG_I32(1), ARG_I32(2), ARG_I32(3),
                               title[0] ? title : nullptr, (unsigned char)ARG_U32(6),
                               (unsigned char)ARG_U32(7));
}

static void n_tui_fill(wasm_exec_env_t env, uint64_t *args) {
    (void)env;
    char ch = (char)ARG_U32(4);
    if (ch < 0x20 || ch == 0x7f) ch = ' ';   // a control byte would reach the terminal
    if (TUI_OPEN()) fw_tui_fill(ARG_I32(0), ARG_I32(1), ARG_I32(2), ARG_I32(3), ch,
                                (unsigned char)ARG_U32(5), (unsigned char)ARG_U32(6));
}

static void n_tui_present(wasm_exec_env_t env, uint64_t *args) {
    (void)env; (void)args;
    if (TUI_OPEN()) fw_tui_present();
}

// 16 bytes at `ev`: kind, mouse, ctrl, shift, alt (u8 each), 3 bytes of zero,
// key (i32), x, y (u16 each). Returns the kind: 0 nothing, 1 key, 2 mouse,
// 3 resize. Keys seen on a Pico 2 W (wasm-sdk/rust/examples/keys);
// DEVICE-UNCONFIRMED for mouse and resize events.
static void n_tui_poll(wasm_exec_env_t env, uint64_t *args) {
    uint8_t *p = span(env, ARG_U32(0), 16, "tui_poll");
    if (!p) return;
    memset(p, 0, 16);
    if (!TUI_OPEN()) { RET_I32(0); return; }
    FwTuiEvent e;
    memset(&e, 0, sizeof(e));
    int k = fw_tui_poll(&e);
    if (k <= 0) { RET_I32(0); return; }
    p[0] = e.kind; p[1] = e.mouse; p[2] = e.ctrl; p[3] = e.shift; p[4] = e.alt;
    int32_t key = e.key;
    memcpy(p + 8, &key, 4);
    uint16_t xy[2] = {e.x, e.y};
    memcpy(p + 12, xy, 4);
    RET_I32(e.kind);
}

static void n_tui_refresh(wasm_exec_env_t env, uint64_t *args) {
    (void)env;
    RET_I32(TUI_OPEN() ? fw_tui_refresh() : 0);
}

// --- the network ---------------------------------------------------------------

// A GET into the buffer: the byte count, or negative on failure. HTTPS is
// verified as for every package; with no Wi-Fi it goes through the network
// bridge when a host has offered one. DEVICE-UNCONFIRMED: no app has fetched
// anything on a board yet.
static void n_http_get(wasm_exec_env_t env, uint64_t *args) {
    char url[256];
    bool too_long;
    if (!cstr(env, ARG_U32(0), ARG_U32(1), url, sizeof(url), "http_get", &too_long)) {
        if (too_long) RET_I32(-1);
        return;
    }
    uint32_t off = ARG_U32(2), cap = ARG_U32(3);
    uint8_t *p = span(env, off, cap, "http_get");
    if (!p) return;
    RET_I32(fw_http_get(url, p, cap));
}

// --- the registry ----------------------------------------------------------------
//
// An app's settings live under "Wasm.<app>.", and nowhere else: an app cannot
// read or change a setting of the OS's or of another app's. The namespacing is
// host-tested; DEVICE-UNCONFIRMED: no app has written the registry on a board.

static bool reg_key(wasm_exec_env_t env, uint32_t off, uint32_t len, char *out, uint32_t cap,
                    bool *trapped) {
    char key[48];
    bool too_long;
    *trapped = false;
    if (!cstr(env, off, len, key, sizeof(key), "reg", &too_long)) {
        *trapped = !too_long;
        return false;
    }
    if (!key[0]) return false;
    for (const char *c = key; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
              *c == '_' || *c == '-' || *c == '.'))
            return false;
    snprintf(out, cap, "Wasm.%s.%s", g_run && g_run->app ? g_run->app : "anon", key);
    return true;
}

static void n_reg_get(wasm_exec_env_t env, uint64_t *args) {
    char key[96];
    bool trapped;
    if (!reg_key(env, ARG_U32(0), ARG_U32(1), key, sizeof(key), &trapped)) {
        if (!trapped) RET_I32(-1);
        return;
    }
    uint32_t off = ARG_U32(2), cap = ARG_U32(3);
    uint8_t *p = span(env, off, cap, "reg_get");
    if (!p) return;
    char val[128];
    if (!fw_reg_get(key, val, sizeof(val))) { RET_I32(-1); return; }
    uint32_t n = (uint32_t)strlen(val), k = n < cap ? n : cap;
    memcpy(p, val, k);
    RET_I32(n);
}

static void n_reg_set(wasm_exec_env_t env, uint64_t *args) {
    char key[96];
    bool trapped;
    if (!reg_key(env, ARG_U32(0), ARG_U32(1), key, sizeof(key), &trapped)) {
        if (!trapped) RET_I32(-1);
        return;
    }
    char val[128];
    bool too_long;
    if (!cstr(env, ARG_U32(2), ARG_U32(3), val, sizeof(val), "reg_set", &too_long)) {
        if (too_long) RET_I32(-1);
        return;
    }
    int ok = fw_reg_set(key, val);
    if (ok) fw_reg_save();
    RET_I32(ok ? 0 : -1);
}

// --- GPIO ------------------------------------------------------------------------
//
// The OS refuses the pins a board keeps for itself (the radio's on a W, the
// flash's), so these pass straight through. DEVICE-UNCONFIRMED: no app has
// driven a pin on a board yet.
static void n_gpio_usable(wasm_exec_env_t env, uint64_t *args) { (void)env; RET_I32(fw_gpio_usable(ARG_U32(0))); }
static void n_gpio_init(wasm_exec_env_t env, uint64_t *args)   { (void)env; RET_I32(fw_gpio_init(ARG_U32(0), ARG_I32(1))); }
static void n_gpio_pull(wasm_exec_env_t env, uint64_t *args)   { (void)env; RET_I32(fw_gpio_pull(ARG_U32(0), ARG_I32(1))); }
static void n_gpio_put(wasm_exec_env_t env, uint64_t *args)    { (void)env; RET_I32(fw_gpio_put(ARG_U32(0), ARG_I32(1))); }
static void n_gpio_get(wasm_exec_env_t env, uint64_t *args)    { (void)env; RET_I32(fw_gpio_get(ARG_U32(0))); }

// --- the table ---------------------------------------------------------------------
//
// NOT const: WAMR sorts it in place when it is registered. Append only, and a
// new name is a minor bump of RPCW_API_MINOR.
static NativeSymbol g_natives[] = {
    {"api_version",  (void *)n_api_version,  "()i",        nullptr},
    {"write",        (void *)n_write,        "(ii)i",      nullptr},
    {"read_line",    (void *)n_read_line,    "(ii)i",      nullptr},
    {"log",          (void *)n_log,          "(iii)i",     nullptr},
    {"arg_count",    (void *)n_arg_count,    "()i",        nullptr},
    {"arg",          (void *)n_arg,          "(iii)i",     nullptr},
    {"millis",       (void *)n_millis,       "()i",        nullptr},
    {"micros",       (void *)n_micros,       "()i",        nullptr},
    {"sleep_ms",     (void *)n_sleep_ms,     "(i)i",       nullptr},
    {"should_stop",  (void *)n_should_stop,  "()i",        nullptr},
    {"yield",        (void *)n_yield,        "()",         nullptr},
    {"exit",         (void *)n_exit,         "(i)",        nullptr},
    {"time",         (void *)n_time,         "(i)i",       nullptr},
    {"random",       (void *)n_random,       "()i",        nullptr},
    {"board",        (void *)n_board,        "(ii)i",      nullptr},
    {"file_read",    (void *)n_file_read,    "(iiiii)i",   nullptr},
    {"file_write",   (void *)n_file_write,   "(iiii)i",    nullptr},
    {"file_append",  (void *)n_file_append,  "(iiii)i",    nullptr},
    {"file_size",    (void *)n_file_size,    "(ii)i",      nullptr},
    {"file_remove",  (void *)n_file_remove,  "(ii)i",      nullptr},
    {"file_rename",  (void *)n_file_rename,  "(iiii)i",    nullptr},
    {"mkdir",        (void *)n_mkdir,        "(ii)i",      nullptr},
    {"dir_count",    (void *)n_dir_count,    "(ii)i",      nullptr},
    {"dir_entry",    (void *)n_dir_entry,    "(iiiiii)i",  nullptr},
    {"tui_begin",    (void *)n_tui_begin,    "()i",        nullptr},
    {"tui_end",      (void *)n_tui_end,      "()",         nullptr},
    {"tui_size",     (void *)n_tui_size,     "()i",        nullptr},
    {"tui_clear",    (void *)n_tui_clear,    "()",         nullptr},
    {"tui_text",     (void *)n_tui_text,     "(iiiiii)",   nullptr},
    {"tui_box",      (void *)n_tui_box,      "(iiiiiiii)", nullptr},
    {"tui_fill",     (void *)n_tui_fill,     "(iiiiiii)",  nullptr},
    {"tui_present",  (void *)n_tui_present,  "()",         nullptr},
    {"tui_poll",     (void *)n_tui_poll,     "(i)i",       nullptr},
    {"tui_refresh",  (void *)n_tui_refresh,  "()i",        nullptr},
    {"http_get",     (void *)n_http_get,     "(iiii)i",    nullptr},
    {"reg_get",      (void *)n_reg_get,      "(iiii)i",    nullptr},
    {"reg_set",      (void *)n_reg_set,      "(iiii)i",    nullptr},
    {"gpio_usable",  (void *)n_gpio_usable,  "(i)i",       nullptr},
    {"gpio_init",    (void *)n_gpio_init,    "(ii)i",      nullptr},
    {"gpio_pull",    (void *)n_gpio_pull,    "(ii)i",      nullptr},
    {"gpio_put",     (void *)n_gpio_put,     "(ii)i",      nullptr},
    {"gpio_get",     (void *)n_gpio_get,     "(i)i",       nullptr},
};

bool rpcw_imports_register(void) {
    return wasm_runtime_register_natives_raw("rpc", g_natives,
                                             sizeof(g_natives) / sizeof(g_natives[0]));
}

void rpcw_imports_begin(RpcwRun *run) {
    g_run = run;
    g_cwd_state = 0;
    rpcw_poll_countdown = RPCW_POLL_EVERY;
    g_last_yield = fw_millis();
}

void rpcw_imports_end(void) {
    // A TUI app that trapped, was stopped or simply forgot leaves the terminal
    // in full-screen mode with mouse reporting on, which looks like the board
    // typing by itself. Closed for it.
    if (g_run && g_run->tui_open) { fw_tui_end(); g_run->tui_open = false; }
    g_run = nullptr;
}

// Every RPCW_POLL_EVERY branches or calls (wasm_interp_classic.c). Asking
// whether to stop is also what tells the watchdog this task is alive, and an
// app that never calls the OS would otherwise hold its core: so it yields
// every 20 ms of running, as a native package's loop would.
extern "C" bool rpcw_poll(wasm_exec_env_t env) {
    (void)env;
    rpcw_poll_countdown = RPCW_POLL_EVERY;
    if (fw_task_should_stop()) {
        if (g_run) g_run->interrupted = true;
        return false;
    }
    uint32_t now = fw_millis();
    if (now - g_last_yield >= 20) {
        fw_task_yield();
        g_last_yield = now;
    }
    return true;
}
