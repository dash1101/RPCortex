// The WebAssembly runtime package (os/apps/wasm) on the host: the real WAMR
// interpreter, the real "rpc" import layer and the real structural reader
// (core/wasmcheck), with the firmware's fw_* calls faked below.
//
// What it holds the import layer to, with modules built byte by byte here (no
// wasm toolchain is needed to run it):
//
//   * a pointer outside the app's memory, in every shape (past the end, length
//     past the end, offset + length wrapping 32 bits), traps the app and the OS
//     call behind it never runs;
//   * a module cannot read or write outside its memory with its own loads and
//     stores either (the interpreter's bounds checks);
//   * an app that loops for ever without calling anything is still stopped
//     when asked (the WASM_RPC_POLL patch to the interpreter);
//   * a module importing anything the runtime does not provide is refused
//     before any of its code runs;
//   * an app's settings are its own (Wasm.<app>.<key>);
//   * a module that never grows its memory gets what it uses, not 64 KB pages.
//
// And the structural reader, against cut-short and mangled modules, under
// AddressSanitizer: every prefix of a good module and a few thousand random
// mutations must be answered without reading outside the buffer.
//
// `wasmrt_test file.wasm [args]` runs a real module instead, printing what it
// printed: handy for an SDK example.
#include "../apps/wasm/wasmrt.h"
#include "../apps/wasm/imports.h"
#include "wasmcheck.h"
#include "rpc_app.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include <map>
#include <signal.h>
#include <unistd.h>

static int checks = 0, fails = 0;
static void ck(bool c, const char *m) { checks++; if (!c) { fails++; printf("  FAIL: %s\n", m); } }

// --- the fake firmware --------------------------------------------------------

static std::string g_out;                         // what the app printed
static std::map<std::string, std::string> g_files;
static std::map<std::string, std::string> g_reg;
static int g_stop_after = -1;                     // should_stop answers yes after this many asks
static int g_stop_asks;
static uint32_t g_clock_us;
static uint32_t g_heap_free = 200 * 1024;
static int g_file_calls;

extern "C" {
int fw_printf(const char *fmt, ...) {
    char b[1024];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    g_out += b;
    return n;
}
void fw_log(int, const char *msg) { g_out += "[log] "; g_out += msg; g_out += "\n"; }
uint32_t fw_millis(void) { return g_clock_us / 1000; }
uint32_t fw_micros(void) { g_clock_us += 7; return g_clock_us; }
void *fw_malloc(size_t n) { return malloc(n); }
void fw_free(void *p) { free(p); }
uint32_t fw_heap_free(void) { return g_heap_free; }
uint32_t fw_heap_largest(void) { return g_heap_free; }
int fw_task_self(void) { return 3; }
int fw_task_should_stop(void) {
    g_stop_asks++;
    return g_stop_after >= 0 && g_stop_asks > g_stop_after;
}
void fw_task_yield(void) {}
void fw_task_sleep_ms(uint32_t ms) { g_clock_us += ms * 1000; }
int fw_line_read(char *buf, int cap) { snprintf(buf, cap, "typed"); return 5; }
int fw_time_get(struct FwTime *t) { memset(t, 0, sizeof(*t)); t->year = 2026; return 1; }
unsigned long fw_random(void) { return 4; }
int fw_board(char *out, unsigned cap) { snprintf(out, cap, "host"); return 1; }
// The shell's working directory, as `pwd` prints it: the runtime asks once per
// run for a relative path (imports.cpp, rpcw_abs).
static std::string g_pwd = "/";
int fw_shell_run(const char *line, char *out, uint32_t cap) {
    if (strcmp(line, "pwd") != 0) return -1;
    snprintf(out, cap, "%s\n", g_pwd.c_str());
    return 0;
}
int fw_file_exists(const char *p) { g_file_calls++; return g_files.count(p) ? 1 : 0; }
uint32_t fw_file_size(const char *p) { g_file_calls++; return g_files.count(p) ? (uint32_t)g_files[p].size() : 0; }
uint32_t fw_file_read(const char *p, void *buf, uint32_t cap) {
    g_file_calls++;
    if (!g_files.count(p)) return 0;
    const std::string &f = g_files[p];
    uint32_t n = f.size() < cap ? (uint32_t)f.size() : cap;
    memcpy(buf, f.data(), n);
    return n;
}
uint32_t fw_file_read_at(const char *p, uint32_t off, void *buf, uint32_t cap) {
    g_file_calls++;
    if (!g_files.count(p)) return 0;
    const std::string &f = g_files[p];
    if (off >= f.size()) return 0;
    uint32_t n = f.size() - off < cap ? (uint32_t)(f.size() - off) : cap;
    memcpy(buf, f.data() + off, n);
    return n;
}
int fw_file_write(const char *p, const void *d, uint32_t n) { g_file_calls++; g_files[p] = std::string((const char *)d, n); return 1; }
int fw_file_append(const char *p, const void *d, uint32_t n) { g_file_calls++; g_files[p] += std::string((const char *)d, n); return 1; }
int fw_file_remove(const char *p) { g_file_calls++; return g_files.erase(p) ? 1 : 0; }
int fw_file_rename(const char *a, const char *b) { g_file_calls++; if (!g_files.count(a)) return 0; g_files[b] = g_files[a]; g_files.erase(a); return 1; }
int fw_mkdir(const char *) { g_file_calls++; return 1; }
int fw_dir_count(const char *) { return 0; }
int fw_dir_entry(const char *, unsigned, FwDirEntry *) { return 0; }
void fw_tui_begin(void) {}
void fw_tui_end(void) {}
void fw_tui_size(int *w, int *h) { *w = 80; *h = 24; }
void fw_tui_clear(void) {}
void fw_tui_text(int, int, const char *s, unsigned char, unsigned char) { g_out += s; }
void fw_tui_box(int, int, int, int, const char *, unsigned char, unsigned char) {}
void fw_tui_fill(int, int, int, int, char, unsigned char, unsigned char) {}
void fw_tui_present(void) {}
int fw_tui_poll(FwTuiEvent *) { return 0; }
int fw_tui_refresh(void) { return 0; }
int fw_http_get(const char *, void *, unsigned) { return -1; }
int fw_reg_get(const char *k, char *out, uint32_t cap) {
    if (!g_reg.count(k)) return 0;
    snprintf(out, cap, "%s", g_reg[k].c_str());
    return 1;
}
int fw_reg_set(const char *k, const char *v) { g_reg[k] = v; return 1; }
void fw_reg_save(void) {}
int fw_gpio_usable(unsigned) { return 0; }
int fw_gpio_init(unsigned, int) { return 0; }
int fw_gpio_pull(unsigned, int) { return 0; }
int fw_gpio_put(unsigned, int) { return 0; }
int fw_gpio_get(unsigned) { return -1; }
}

// --- building modules -----------------------------------------------------------

typedef std::vector<uint8_t> Bytes;

static void leb(Bytes &b, uint32_t v) {
    do { uint8_t x = v & 0x7f; v >>= 7; if (v) x |= 0x80; b.push_back(x); } while (v);
}
static void sleb(Bytes &b, int32_t v) {
    for (;;) {
        uint8_t x = v & 0x7f; v >>= 7;
        bool done = (v == 0 && !(x & 0x40)) || (v == -1 && (x & 0x40));
        if (!done) x |= 0x80;
        b.push_back(x);
        if (done) break;
    }
}
static void name(Bytes &b, const char *s) { leb(b, (uint32_t)strlen(s)); b.insert(b.end(), s, s + strlen(s)); }
static void section(Bytes &m, uint8_t id, const Bytes &body) { m.push_back(id); leb(m, (uint32_t)body.size()); m.insert(m.end(), body.begin(), body.end()); }

// The instructions the tests use.
#define I32_CONST(v) 0x41, (uint8_t)(v)      // small values only (0..63)
enum { OP_CALL = 0x10, OP_DROP = 0x1a, OP_END = 0x0b, OP_LOOP = 0x03, OP_BR = 0x0c,
       OP_I32_LOAD = 0x28, OP_I32_STORE = 0x36 };

struct Mod {
    struct Imp { const char *mod, *field; int type; };
    std::vector<Bytes> types;          // each a full functype encoding
    std::vector<Imp> imports;
    Bytes code;                        // rpc_main's body, without locals or end
    uint32_t mem_min = 1, mem_max = 1;
    bool has_max = true, aux = true, app = true, entry = true;
    const char *app_name = "t";
    Bytes data;                        // put at address 0
    Bytes callee;                      // a second () -> i32 function, in a table at 0
    uint32_t heap_base = 1024;

    Bytes build() const {
        Bytes m = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
        Bytes ty; leb(ty, (uint32_t)types.size() + 1);
        for (auto &t : types) ty.insert(ty.end(), t.begin(), t.end());
        Bytes mainty = {0x60, 0x00, 0x01, 0x7f};                   // () -> i32
        ty.insert(ty.end(), mainty.begin(), mainty.end());
        section(m, 1, ty);
        if (!imports.empty()) {
            Bytes im; leb(im, (uint32_t)imports.size());
            for (auto &i : imports) { name(im, i.mod); name(im, i.field); im.push_back(0); leb(im, (uint32_t)i.type); }
            section(m, 2, im);
        }
        Bytes fn; leb(fn, callee.empty() ? 1 : 2); leb(fn, (uint32_t)types.size());
        if (!callee.empty()) leb(fn, (uint32_t)types.size());
        section(m, 3, fn);
        if (!callee.empty()) {
            Bytes tb = {1, 0x70, 0x01, 1, 1};                       // one funcref table, 1..1
            section(m, 4, tb);
        }
        Bytes me; leb(me, 1); me.push_back(has_max ? 1 : 0); leb(me, mem_min); if (has_max) leb(me, mem_max);
        section(m, 5, me);
        if (aux) {
            // __stack_pointer (mutable), __data_end, __heap_base, as wasm-ld lays them out.
            Bytes gl; leb(gl, 3);
            gl.push_back(0x7f); gl.push_back(1); gl.push_back(0x41); sleb(gl, (int32_t)heap_base - 64); gl.push_back(OP_END);
            gl.push_back(0x7f); gl.push_back(0); gl.push_back(0x41); sleb(gl, (int32_t)heap_base); gl.push_back(OP_END);
            gl.push_back(0x7f); gl.push_back(0); gl.push_back(0x41); sleb(gl, (int32_t)heap_base); gl.push_back(OP_END);
            section(m, 6, gl);
        }
        Bytes ex; leb(ex, (entry ? 1 : 0) + 1 + (aux ? 2 : 0));
        name(ex, "memory"); ex.push_back(2); leb(ex, 0);
        if (entry) { name(ex, "rpc_main"); ex.push_back(0); leb(ex, (uint32_t)imports.size()); }
        if (aux) {
            name(ex, "__data_end"); ex.push_back(3); leb(ex, 1);
            name(ex, "__heap_base"); ex.push_back(3); leb(ex, 2);
        }
        section(m, 7, ex);
        if (!callee.empty()) {
            Bytes el = {1, 0x00, 0x41, 0x00, OP_END, 1};            // table[0] = the callee
            leb(el, (uint32_t)imports.size() + 1);
            section(m, 9, el);
        }
        Bytes body; leb(body, 0); body.insert(body.end(), code.begin(), code.end()); body.push_back(OP_END);
        Bytes co; leb(co, callee.empty() ? 1 : 2); leb(co, (uint32_t)body.size());
        co.insert(co.end(), body.begin(), body.end());
        if (!callee.empty()) {
            Bytes cb; leb(cb, 0); cb.insert(cb.end(), callee.begin(), callee.end()); cb.push_back(OP_END);
            leb(co, (uint32_t)cb.size()); co.insert(co.end(), cb.begin(), cb.end());
        }
        section(m, 10, co);
        if (!data.empty()) {
            Bytes da; leb(da, 1); da.push_back(0); da.push_back(0x41); sleb(da, 0); da.push_back(OP_END);
            leb(da, (uint32_t)data.size()); da.insert(da.end(), data.begin(), data.end());
            section(m, 11, da);
        }
        if (app) {
            Bytes cs; name(cs, "rpc_app");
            cs.push_back(1);
            cs.insert(cs.end(), app_name, app_name + strlen(app_name) + 1);
            const char *rest = "1.0\0help";
            cs.insert(cs.end(), rest, rest + 9);
            section(m, 0, cs);
        }
        return m;
    }
};

static const Bytes T_II_I = {0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f};   // (i32 i32) -> i32
static const Bytes T_I    = {0x60, 0x01, 0x7f, 0x00};               // (i32) -> ()
static const Bytes T_5I_I = {0x60, 0x05, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x01, 0x7f};
static const Bytes T_4I_I = {0x60, 0x04, 0x7f, 0x7f, 0x7f, 0x7f, 0x01, 0x7f};

static void push_i32(Bytes &c, int32_t v) { c.push_back(0x41); sleb(c, v); }

static int run_bytes(const Bytes &b, RpcwStats *st = nullptr, const char *app = "t") {
    g_files["/os/pkg/t.wasm"] = std::string((const char *)b.data(), b.size());
    g_out.clear();
    RpcwStats local;
    memset(&local, 0, sizeof(local));
    char a0[] = "t";
    char *argv[] = {a0};
    int rc = wasmrt_run("/os/pkg/t.wasm", app, 1, argv, st ? st : &local);
    if (getenv("WASMRT_VERBOSE")) printf("    [rc %d] %s\n", rc, g_out.c_str());
    return rc;
}

// A module whose rpc_main calls rpc.write(off, len) and returns 0.
static Bytes write_module(int32_t off, int32_t len) {
    Mod m;
    m.types = {T_II_I};
    m.imports = {{"rpc", "write", 0}};
    m.data = {'h', 'e', 'l', 'l', 'o'};
    push_i32(m.code, off); push_i32(m.code, len);
    m.code.push_back(OP_CALL); leb(m.code, 0); m.code.push_back(OP_DROP);
    push_i32(m.code, 0);
    return m.build();
}

// --- the tests --------------------------------------------------------------------

static void test_span(void) {
    ck(rpcw_span_ok(65536, 0, 65536), "the whole memory is a valid span");
    ck(rpcw_span_ok(65536, 65536, 0), "an empty span at the very end is valid");
    ck(!rpcw_span_ok(65536, 65536, 1), "one byte past the end is not");
    ck(!rpcw_span_ok(65536, 65535, 2), "a span crossing the end is not");
    ck(!rpcw_span_ok(65536, 0xfffffff0u, 0x20), "offset + length wrapping 32 bits is not");
    ck(!rpcw_span_ok(0, 0, 1), "nothing fits a memory of size 0");
    ck(rpcw_span_ok(0, 0, 0), "except nothing");
}

static void test_write(void) {
    ck(run_bytes(write_module(0, 5)) == 0, "rpc.write of a good span runs and returns 0");
    ck(g_out == "hello", "and prints exactly the bytes");

    int memsize = 1024;     // what the runtime gives a module whose data ends at 1024
    struct { int32_t off, len; const char *what; } bad[] = {
        {memsize - 2, 10, "a span running past the end"},
        {memsize, 1, "a span starting at the end"},
        {-16, 32, "an offset that wraps 32 bits with its length"},
        {0, -1, "a length of 4 GB"},
    };
    for (auto &b : bad) {
        int rc = run_bytes(write_module(b.off, b.len));
        char m[160];
        snprintf(m, sizeof(m), "rpc.write with %s traps (rc %d, out '%.60s')", b.what, rc, g_out.c_str());
        ck(rc == RPCW_EXIT_TRAP, m);
        ck(g_out.find("outside the app's memory") != std::string::npos, "and says it was outside the app's memory");
        ck(g_out.find("hello") == std::string::npos, "and nothing of the memory was printed");
    }
}

static void test_file_bounds(void) {
    // rpc.file_read(path, plen, at, buf, cap) with buf outside memory: trapped
    // before the file is touched.
    Mod m;
    m.types = {T_5I_I};
    m.imports = {{"rpc", "file_read", 0}};
    m.data = {'/', 'f'};
    g_files["/f"] = "secret";
    push_i32(m.code, 0); push_i32(m.code, 2); push_i32(m.code, 0);
    push_i32(m.code, 65530); push_i32(m.code, 100);
    m.code.push_back(OP_CALL); leb(m.code, 0); m.code.push_back(OP_DROP);
    push_i32(m.code, 0);
    int before = g_file_calls;
    int rc = run_bytes(m.build());
    ck(rc == RPCW_EXIT_TRAP, "rpc.file_read into a buffer past the end traps");
    // The runtime reads the module itself (exists, size, read): three calls.
    ck(g_file_calls - before == 3, "and the file itself was never opened");

    // A path whose (pointer, length) runs off the end: trapped the same way.
    Mod p;
    p.types = {T_5I_I};
    p.imports = {{"rpc", "file_read", 0}};
    push_i32(p.code, 65535); push_i32(p.code, 8); push_i32(p.code, 0);
    push_i32(p.code, 0); push_i32(p.code, 4);
    p.code.push_back(OP_CALL); leb(p.code, 0); p.code.push_back(OP_DROP);
    push_i32(p.code, 0);
    ck(run_bytes(p.build()) == RPCW_EXIT_TRAP, "a path running past the end traps");

    // A path with a NUL inside: an error answer, not a shorter path.
    Mod z;
    z.types = {T_4I_I};
    z.imports = {{"rpc", "file_write", 0}};
    z.data = {'/', 'a', 0, 'b', 'X'};
    push_i32(z.code, 0); push_i32(z.code, 4); push_i32(z.code, 4); push_i32(z.code, 1);
    z.code.push_back(OP_CALL); leb(z.code, 0);
    ck(run_bytes(z.build()) == -1, "a path with a NUL in it is refused (-1)");
    ck(!g_files.count("/a"), "and '/a' was not written");
}

static void test_own_memory(void) {
    // i32.store far past the end of the app's memory: the interpreter traps.
    Mod m;
    push_i32(m.code, 70000); push_i32(m.code, 42);
    m.code.push_back(OP_I32_STORE); m.code.push_back(2); leb(m.code, 0);
    push_i32(m.code, 0);
    int rc = run_bytes(m.build());
    ck(rc == RPCW_EXIT_TRAP, "a store past the end of memory traps");
    ck(g_out.find("out of bounds") != std::string::npos, "as an out-of-bounds access");

    Mod l;
    push_i32(l.code, -4);
    l.code.push_back(OP_I32_LOAD); l.code.push_back(2); leb(l.code, 0);
    ck(run_bytes(l.build()) == RPCW_EXIT_TRAP, "a load at -4 (4 GB - 4) traps");
}

// An app that is never stopped would hang this test rather than fail it.
static void spin_timeout(int) {
    static const char m[] = "  FAIL: a spinning app was not stopped within 20 s\n";
    if (write(1, m, sizeof(m) - 1) < 0) {}
    _exit(1);
}

static void test_spin(void) {
    // loop br 0 end: never calls anything.
    Mod m;
    m.code = {OP_LOOP, 0x40, OP_BR, 0x00, OP_END};
    push_i32(m.code, 0);
    g_stop_asks = 0;
    g_stop_after = 3;
    signal(SIGALRM, spin_timeout);
    alarm(20);
    int rc = run_bytes(m.build());
    alarm(0);
    g_stop_after = -1;
    ck(rc == RPCW_EXIT_INTERRUPTED, "an app spinning without calls stops when asked");
    ck(g_stop_asks == 4, "after exactly the polls it took to be asked");
}

static void test_imports(void) {
    Mod u;
    u.types = {T_I};
    u.imports = {{"rpc", "no_such_call", 0}};
    push_i32(u.code, 0);
    g_out.clear();
    int rc = run_bytes(u.build());
    ck(rc == RPCW_EXIT_FAILED, "an import the runtime does not have is refused");
    ck(g_out.find("rpc.no_such_call") != std::string::npos, "naming it");

    Mod e;
    e.types = {T_I};
    e.imports = {{"env", "write", 0}};
    push_i32(e.code, 0);
    rc = run_bytes(e.build());
    ck(rc == RPCW_EXIT_FAILED, "an import from another module is refused");
    ck(g_out.find("env.write") != std::string::npos, "naming it");

    Mod x;
    x.types = {T_I};
    x.imports = {{"rpc", "exit", 0}};
    push_i32(x.code, 7);
    x.code.push_back(OP_CALL); leb(x.code, 0);
    push_i32(x.code, 0);
    ck(run_bytes(x.build()) == 7, "rpc.exit(7) ends the app with 7");

    // call_indirect with its table index as a five-byte LEB128 zero, which is
    // how clang and rustc encode it by default now (lime1's
    // call-indirect-overlong). Patched into WAMR 2.4.6; see os/wamr/README.md.
    Mod ci;
    push_i32(ci.callee, 9);
    push_i32(ci.code, 0);
    ci.code.push_back(0x11); leb(ci.code, (uint32_t)ci.types.size());
    Bytes overlong = {0x80, 0x80, 0x80, 0x80, 0x00};
    ci.code.insert(ci.code.end(), overlong.begin(), overlong.end());
    ck(run_bytes(ci.build()) == 9, "call_indirect with an overlong table index runs");
    Mod ct = ci;
    ct.code[ct.code.size() - 5] = 0x81;     // table 1, which does not exist
    ck(run_bytes(ct.build()) == RPCW_EXIT_FAILED, "and table 1 is still refused");

    Mod n;
    n.entry = false;
    push_i32(n.code, 0);
    ck(run_bytes(n.build()) == RPCW_EXIT_FAILED, "a module with no entry point is refused");
}

static void test_registry(void) {
    Mod m;
    m.types = {T_4I_I};
    m.imports = {{"rpc", "reg_set", 0}};
    m.data = {'k', 'v'};
    push_i32(m.code, 0); push_i32(m.code, 1); push_i32(m.code, 1); push_i32(m.code, 1);
    m.code.push_back(OP_CALL); leb(m.code, 0);
    g_reg.clear();
    ck(run_bytes(m.build(), nullptr, "notes") == 0, "rpc.reg_set succeeds");
    ck(g_reg.count("Wasm.notes.k") && g_reg["Wasm.notes.k"] == "v", "under Wasm.<app>.<key>");
    ck(g_reg.size() == 1, "and nowhere else");

    Mod s;
    s.types = {T_4I_I};
    s.imports = {{"rpc", "reg_set", 0}};
    s.data = {'a', '/', 'b', 'v'};
    push_i32(s.code, 0); push_i32(s.code, 3); push_i32(s.code, 3); push_i32(s.code, 1);
    s.code.push_back(OP_CALL); leb(s.code, 0);
    g_reg.clear();
    ck(run_bytes(s.build()) == -1 && g_reg.empty(), "a key with other characters is refused");
}

static void test_memory(void) {
    // Two 64 KB pages declared, never grown, the linker's markers exported:
    // the runtime gives it what it uses.
    Mod m;
    m.aux = true;
    m.mem_min = 2; m.mem_max = 2;
    m.heap_base = 6000;
    push_i32(m.code, 0);
    RpcwStats st;
    memset(&st, 0, sizeof(st));
    ck(run_bytes(m.build(), &st) == 0, "a module with the linker's markers runs");
    char msg[96];
    snprintf(msg, sizeof(msg), "and has the %u bytes it uses, not 128 KB", (unsigned)st.memory_bytes);
    ck(st.memory_bytes > 0 && st.memory_bytes <= 6016, msg);
    ck(st.peak > 0 && st.peak <= st.budget, "its peak is within its budget");

    // One that needs more than the board can give is refused, cleanly.
    Mod big;
    big.aux = false;            // no markers: it gets the four 64 KB pages it declares
    big.mem_min = 4; big.mem_max = 4;
    push_i32(big.code, 0);
    g_heap_free = 48 * 1024;
    int rc = run_bytes(big.build());
    g_heap_free = 200 * 1024;
    ck(rc == RPCW_EXIT_FAILED, "a module whose memory does not fit is refused");
    ck(g_out.find("do not fit") != std::string::npos, "saying so");
}

static void test_wasmcheck(void) {
    Bytes good = write_module(0, 5);
    WasmInfo info;
    ck(wasmcheck_parse(good.data(), (uint32_t)good.size(), &info) == WASMCHECK_OK, "a good module reads");
    ck(info.has_app && !strcmp(info.name, "t") && !strcmp(info.version, "1.0"), "with its rpc_app section");
    ck(info.import_count == 1 && info.has_entry && info.has_memory, "its import, entry and memory");

    // Every prefix of it: answered, never read past (ASan watches). A prefix
    // that ends exactly between two sections is a smaller well-formed module;
    // every other one is cut short.
    std::vector<size_t> bounds;
    {
        size_t at = 8;
        while (at < good.size()) {
            size_t p = at + 1;
            uint32_t sz = 0, sh = 0;
            while (good[p] & 0x80) { sz |= (good[p] & 0x7f) << sh; sh += 7; p++; }
            sz |= good[p] << sh; p++;
            at = p + sz;
            bounds.push_back(at);
        }
    }
    bool prefixes_ok = true;
    for (size_t n = 0; n < good.size(); n++) {
        uint8_t *cut = (uint8_t *)malloc(n ? n : 1);
        memcpy(cut, good.data(), n);
        WasmCheck rc = wasmcheck_parse(cut, (uint32_t)n, &info);
        free(cut);
        bool boundary = n == 8;
        for (size_t b : bounds) if (b == n) boundary = true;
        WasmCheck want = n < 4 ? WASMCHECK_NOT_WASM : boundary ? WASMCHECK_OK : WASMCHECK_TRUNCATED;
        if (rc != want) { prefixes_ok = false; printf("    prefix %zu: %s\n", n, wasmcheck_str(rc)); }
    }
    ck(prefixes_ok, "every prefix is cut short, except those ending between sections");

    Mod e;
    e.types = {T_I};
    e.imports = {{"env", "f", 0}};
    Bytes eb = e.build();
    ck(wasmcheck_parse(eb.data(), (uint32_t)eb.size(), &info) == WASMCHECK_FOREIGN_IMPORT &&
       !strcmp(info.bad_module, "env") && !strcmp(info.bad_field, "f"), "a foreign import is named");

    Mod bad;
    bad.app_name = "Bad Name";
    Bytes bb = bad.build();
    ck(wasmcheck_parse(bb.data(), (uint32_t)bb.size(), &info) == WASMCHECK_BAD_APP_INFO, "a bad app name is refused");

    ck(wasmcheck_name_ok("hello") && wasmcheck_name_ok("a1-b_c"), "good names");
    ck(!wasmcheck_name_ok("") && !wasmcheck_name_ok("1abc") && !wasmcheck_name_ok("Hello") &&
       !wasmcheck_name_ok("a/b") && !wasmcheck_name_ok("abcdefghijklmnopqrst"), "bad names");

    // Random mutations of the good module.
    uint32_t seed = 12345;
    for (int i = 0; i < 4000; i++) {
        Bytes m = good;
        int flips = 1 + (i % 4);
        for (int f = 0; f < flips; f++) {
            seed = seed * 1103515245u + 12345u;
            m[8 + (seed >> 8) % (m.size() - 8)] = (uint8_t)(seed >> 20);
        }
        uint8_t *copy = (uint8_t *)malloc(m.size());
        memcpy(copy, m.data(), m.size());
        wasmcheck_parse(copy, (uint32_t)m.size(), &info);
        free(copy);
    }
    ck(true, "4000 mutated modules read without a fault");
}

// The runtime itself against mutated modules: loading must refuse or run, never
// fault. Every mutant is fed to the real loader and validator.
static void test_runtime_fuzz(void) {
    Bytes good = write_module(0, 5);
    uint32_t seed = 777;
    int ran = 0;
    g_stop_after = 50;          // a mutant that loops for ever is stopped too
    for (int i = 0; i < 1500; i++) {
        Bytes m = good;
        seed = seed * 1103515245u + 12345u;
        m[8 + (seed >> 8) % (m.size() - 8)] = (uint8_t)(seed >> 20);
        g_stop_asks = 0;
        if (run_bytes(m) == 0) ran++;
    }
    g_stop_after = -1;
    ck(true, "1500 mutated modules loaded or refused without a fault");
    ck(ran > 0, "and some still ran");
}

int main(int argc, char **argv) {
    if (argc > 1) {
        // Run a real module: wasmrt_test file.wasm [args]
        FILE *f = fopen(argv[1], "rb");
        if (!f) { printf("cannot open %s\n", argv[1]); return 2; }
        std::string b;
        char tmp[4096];
        size_t n;
        while ((n = fread(tmp, 1, sizeof(tmp), f)) > 0) b.append(tmp, n);
        fclose(f);
        g_files["/m.wasm"] = b;
        g_stop_after = 200;     // an app that runs until asked to stop (a TUI) is asked
        RpcwStats st;
        memset(&st, 0, sizeof(st));
        int rc = wasmrt_run("/m.wasm", "m", argc - 1, argv + 1, &st);
        printf("%s\n[exit %d, file %u, memory %u, peak %u of %u]\n", g_out.c_str(), rc,
               (unsigned)st.file_bytes, (unsigned)st.memory_bytes, (unsigned)st.peak, (unsigned)st.budget);
        return 0;
    }
    test_span();
    test_write();
    test_file_bounds();
    test_own_memory();
    test_spin();
    test_imports();
    test_registry();
    test_memory();
    test_wasmcheck();
    test_runtime_fuzz();
    printf("wasmrt_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
