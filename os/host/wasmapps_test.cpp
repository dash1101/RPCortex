// Native packages built as WebAssembly apps (tools/pkgwasm.py, with the layer in
// wasm-sdk/c/rpc_app_wasm.cpp), run under the real runtime: WAMR's interpreter,
// the real "rpc" import module and the budget, with the firmware below them
// faked here (a filesystem with directories, the registry, a clock, a screen
// with keys to press, a network with canned answers).
//
// run_all.sh builds the modules into WASMAPPS_DIR first, from the packages'
// own sources, and skips this suite when there is no wasm32 clang. Each app
// gets a smoke run of what it is for:
//
//   fmtcheck      (os/host/wasmapps) the layer's formatter against this
//                 computer's snprintf, case by case
//   greet         prints its line
//   calc          2+3*4 is 14; `ans` comes back from the registry
//   gzip          a file through gzip and gunzip is the same file; tar packs a
//                 folder and lists it (a second command, reached as argv[1])
//   rpcmark       runs to its total
//   tuidemo       draws, and q ends it
//   comet-search  a summary from a canned reply, and a failed fetch said so
//   backup        a snapshot of the config files, listed; a restore refused
//   fileexp       lists a folder on its screen, and q ends it
//
// The runtime is built as it is in the ESP32-S3's firmware (RPC_WASM_BUILTIN:
// the budget is what is free, up to 4 MB), which is the board these slices are
// for. Each app's peak is printed beside the 64 KB a Pico can give one.
#include "../apps/wasm/wasmrt.h"
#include "../apps/wasm/imports.h"
#include "rpc_app.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

#ifndef WASMAPPS_DIR
#error "run_all.sh defines WASMAPPS_DIR: where the modules were built"
#endif

static int checks = 0, fails = 0;
static void ck(bool c, const char *what, const std::string &detail = "") {
    checks++;
    if (!c) {
        fails++;
        printf("  FAIL: %s\n", what);
        if (!detail.empty()) printf("        %s\n", detail.c_str());
    }
}
static bool has(const std::string &s, const char *sub) { return s.find(sub) != std::string::npos; }

// --- the fake firmware --------------------------------------------------------------

static std::string g_out;                          // console and screen text
static std::map<std::string, std::string> g_files;
static std::set<std::string> g_dirs;
static std::map<std::string, std::string> g_reg;
static std::deque<int> g_keys;                     // pressed one per poll, after a few empty polls
static int g_polls;
static uint64_t g_clock_us;
static std::map<std::string, std::string> g_web;   // URL -> reply; anything else fails
static std::string g_last_url;

static std::string parent_of(const std::string &p) {
    size_t s = p.rfind('/');
    return s == 0 ? "/" : p.substr(0, s);
}
static std::vector<std::pair<std::string, bool>> children(const std::string &dir) {
    std::vector<std::pair<std::string, bool>> v;
    for (auto &d : g_dirs) if (d != "/" && parent_of(d) == dir) v.push_back({d, true});
    for (auto &f : g_files) if (parent_of(f.first) == dir) v.push_back({f.first, false});
    return v;
}

extern "C" {
int fw_printf(const char *fmt, ...) {
    char b[2048];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    g_out += b;
    return n;
}
void fw_log(int, const char *msg) { g_out += "[log] "; g_out += msg; g_out += "\n"; }
uint32_t fw_millis(void) { g_clock_us += 1000; return (uint32_t)(g_clock_us / 1000); }
uint32_t fw_micros(void) { g_clock_us += 7; return (uint32_t)g_clock_us; }
void *fw_malloc(size_t n) { return malloc(n); }
void fw_free(void *p) { free(p); }
uint32_t fw_heap_free(void) { return 8u * 1024 * 1024; }
uint32_t fw_heap_largest(void) { return 8u * 1024 * 1024; }
int fw_task_self(void) { return 3; }
// An app left waiting (a screen nobody presses the right key on) is asked to
// stop after ten minutes of the fake clock, so a broken run fails rather than
// hangs. Work that calls nothing does not move the clock.
static uint64_t g_deadline_us;
int fw_task_should_stop(void) { return g_clock_us > g_deadline_us; }
void fw_task_yield(void) {}
void fw_task_sleep_ms(uint32_t ms) { g_clock_us += (uint64_t)ms * 1000; }
int fw_line_read(char *buf, int cap) { snprintf(buf, cap, "y"); return 1; }
int fw_time_get(struct FwTime *t) {
    memset(t, 0, sizeof(*t));
    t->year = 2026; t->month = 12; t->day = 5; t->hour = 9; t->minute = 8; t->second = 7;
    return 1;
}
unsigned long fw_random(void) { return 4; }
int fw_board(char *out, unsigned cap) { snprintf(out, cap, "esp32s3"); return 7; }
// The shell's working directory, as `pwd` prints it: the runtime asks once per
// run for a relative path (imports.cpp, rpcw_abs).
static std::string g_pwd = "/";
int fw_shell_run(const char *line, char *out, uint32_t cap) {
    if (strcmp(line, "pwd") != 0) return -1;
    snprintf(out, cap, "%s\n", g_pwd.c_str());
    return 0;
}

int fw_file_exists(const char *p) { return g_files.count(p) || g_dirs.count(p); }
uint32_t fw_file_size(const char *p) { return g_files.count(p) ? (uint32_t)g_files[p].size() : 0; }
uint32_t fw_file_read_at(const char *p, uint32_t off, void *buf, uint32_t cap) {
    if (!g_files.count(p)) return 0;
    const std::string &f = g_files[p];
    if (off >= f.size()) return 0;
    uint32_t n = f.size() - off < cap ? (uint32_t)(f.size() - off) : cap;
    memcpy(buf, f.data() + off, n);
    return n;
}
uint32_t fw_file_read(const char *p, void *buf, uint32_t cap) { return fw_file_read_at(p, 0, buf, cap); }
int fw_file_write(const char *p, const void *d, uint32_t n) {
    if (!g_dirs.count(parent_of(p)) || g_dirs.count(p)) return 0;
    g_files[p] = std::string((const char *)d, n);
    return 1;
}
int fw_file_append(const char *p, const void *d, uint32_t n) {
    if (!g_dirs.count(parent_of(p)) || g_dirs.count(p)) return 0;
    g_files[p] += std::string((const char *)d, n);
    return 1;
}
int fw_file_remove(const char *p) {
    if (g_files.erase(p)) return 1;
    if (g_dirs.count(p) && children(p).empty() && strcmp(p, "/")) { g_dirs.erase(p); return 1; }
    return 0;
}
int fw_file_rename(const char *a, const char *b) {
    if (!g_files.count(a) || !g_dirs.count(parent_of(b))) return 0;
    g_files[b] = g_files[a];
    g_files.erase(a);
    return 1;
}
int fw_mkdir(const char *p) {
    if (!g_dirs.count(parent_of(p)) || g_files.count(p)) return 0;
    g_dirs.insert(p);
    return 1;
}
int fw_dir_count(const char *p) { return g_dirs.count(p) ? (int)children(p).size() : -1; }
int fw_dir_entry(const char *p, unsigned i, FwDirEntry *e) {
    if (!g_dirs.count(p)) return -1;
    auto v = children(p);
    if (i >= v.size()) return 0;
    std::string leaf = v[i].first.substr(v[i].first.rfind('/') + 1);
    snprintf(e->name, sizeof(e->name), "%s", leaf.c_str());
    e->is_dir = v[i].second;
    e->size = v[i].second ? 0 : (uint32_t)g_files[v[i].first].size();
    return 1;
}

static bool g_tui;
void fw_tui_begin(void) { g_tui = true; g_polls = 0; }
void fw_tui_end(void) { g_tui = false; }
void fw_tui_size(int *w, int *h) { *w = g_tui ? 80 : 0; *h = g_tui ? 24 : 0; }
void fw_tui_clear(void) {}
void fw_tui_text(int, int, const char *s, unsigned char, unsigned char) { g_out += s; g_out += "\n"; }
void fw_tui_box(int, int, int, int, const char *t, unsigned char, unsigned char) {
    if (t) { g_out += t; g_out += "\n"; }
}
void fw_tui_fill(int, int, int, int, char, unsigned char, unsigned char) {}
void fw_tui_present(void) {}
int fw_tui_poll(FwTuiEvent *e) {
    // A few frames with nothing pressed, then the next key.
    if (++g_polls < 5 || g_keys.empty()) return 0;
    memset(e, 0, sizeof(*e));
    e->kind = 1;
    e->key = g_keys.front();
    g_keys.pop_front();
    return 1;
}
int fw_tui_refresh(void) { return 0; }

int fw_http_get(const char *url, void *buf, unsigned cap) {
    g_last_url = url;
    auto it = g_web.find(url);
    if (it == g_web.end()) return -1;
    unsigned n = it->second.size() < cap ? (unsigned)it->second.size() : cap;
    memcpy(buf, it->second.data(), n);
    return (int)n;
}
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

// --- running one ------------------------------------------------------------------

static const uint32_t PICO_BUDGET = 64 * 1024;
static std::map<std::string, uint32_t> g_peaks;

// Runs WASMAPPS_DIR/<app>.wasm with `args` (argv[0] is the app's name, as the
// shell gives it). Returns the exit code; the output is in g_out.
static int run(const char *app, std::vector<std::string> args) {
    std::string path = std::string(WASMAPPS_DIR) + "/" + app + ".wasm";
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) { ck(false, "the module was built", path); return -999; }
    std::string bytes;
    char tmp[4096];
    size_t n;
    while ((n = fread(tmp, 1, sizeof(tmp), f)) > 0) bytes.append(tmp, n);
    fclose(f);
    g_dirs.insert("/os"); g_dirs.insert("/os/pkg");
    std::string at = std::string("/os/pkg/") + app + ".wasm";
    g_files[at] = bytes;

    args.insert(args.begin(), app);
    std::vector<char *> argv;
    for (auto &a : args) argv.push_back((char *)a.c_str());
    argv.push_back(nullptr);
    g_out.clear();
    g_deadline_us = g_clock_us + 600ull * 1000 * 1000;
    RpcwStats st;
    memset(&st, 0, sizeof(st));
    int rc = wasmrt_run(at.c_str(), app, (int)args.size(), argv.data(), &st);
    g_files.erase(at);
    if (st.peak > g_peaks[app]) g_peaks[app] = st.peak;
    return rc;
}

static void reset_fs(void) {
    g_files.clear();
    g_dirs.clear();
    for (const char *d : {"/", "/os", "/etc", "/tmp", "/home", "/home/me"}) g_dirs.insert(d);
}

// --- the apps ---------------------------------------------------------------------

static void test_fmtcheck(void) {
    reset_fs();
    int rc = run("fmtcheck", {});
    ck(rc == 0, "fmtcheck: exit 0", g_out);
    std::string want;
    char b[96];
#define X(...) snprintf(b, sizeof(b), __VA_ARGS__); want += b; want += "\n";
#include "wasmapps/fmtcheck/fmt_cases.inc"
#undef X
    int nb = snprintf(b, 5, "%s", "truncated");
    char line[64];
    snprintf(line, sizeof(line), "cut:%s:%d\n", b, nb);
    want += line;
    want += "long:" + std::string(299, 'w') + ":7\n";
    if (g_out != want) {
        // Name the first case that differs.
        size_t i = 0;
        while (i < g_out.size() && i < want.size() && g_out[i] == want[i]) i++;
        size_t ls = want.rfind('\n', i ? i - 1 : 0);
        ls = ls == std::string::npos ? 0 : ls + 1;
        std::string w = want.substr(ls, want.find('\n', ls) - ls);
        std::string g = g_out.substr(ls < g_out.size() ? ls : g_out.size());
        g = g.substr(0, g.find('\n'));
        ck(false, "fmtcheck: every case formats as the C library does",
           "wanted \"" + w + "\", got \"" + g + "\"");
    } else {
        ck(true, "fmtcheck");
    }
}

static void test_greet(void) {
    reset_fs();
    int rc = run("greet", {});
    ck(rc == 0 && g_out == "hello from the greet package (argc=1)\n", "greet: its line", g_out);
    run("greet", {"a", "b"});
    ck(has(g_out, "(argc=3)"), "greet: its arguments are counted", g_out);
}

static void test_calc(void) {
    reset_fs();
    g_reg.clear();
    int rc = run("calc", {"2+3*4"});
    ck(rc == 0 && g_out == "14\n", "calc: 2+3*4 is 14", g_out);
    ck(g_reg.count("Wasm.calc.Apps.Calc_Ans") == 1, "calc: the answer is kept, under the app's own keys");
    rc = run("calc", {"ans*2"});
    ck(rc == 0 && g_out == "28\n", "calc: ans comes back from the registry", g_out);
    rc = run("calc", {"1/0"});
    ck(rc == 1 && has(g_out, "Division by zero"), "calc: its own error", g_out);
    rc = run("calc", {"7/2"});
    ck(rc == 0 && g_out == "3.5\n", "calc: a fraction", g_out);
}

static void test_gzip(void) {
    reset_fs();
    std::string text;
    for (int i = 0; i < 400; i++) {
        char l[64];
        snprintf(l, sizeof(l), "line %d of a file worth compressing, %d\n", i, (i * 7919) % 1000);
        text += l;
    }
    g_dirs.insert("/home/me/docs");
    g_files["/home/me/docs/notes.txt"] = text;
    g_files["/home/me/docs/b.txt"] = "short\n";

    int rc = run("gzip", {"/home/me/docs/notes.txt"});
    ck(rc == 0, "gzip: compresses", g_out);
    ck(!g_files.count("/home/me/docs/notes.txt"), "gzip: the original goes, as gzip does");
    ck(g_files.count("/home/me/docs/notes.txt.gz") && g_files["/home/me/docs/notes.txt.gz"].size() < text.size() / 2,
       "gzip: the .gz is smaller", g_out);
    std::string gz = g_files["/home/me/docs/notes.txt.gz"];
    ck(gz.size() > 2 && (uint8_t)gz[0] == 0x1f && (uint8_t)gz[1] == 0x8b, "gzip: a gzip header");

    rc = run("gzip", {"gunzip", "/home/me/docs/notes.txt.gz"});
    ck(rc == 0, "gunzip (as gzip's argument): decompresses", g_out);
    ck(g_files.count("/home/me/docs/notes.txt") && g_files["/home/me/docs/notes.txt"] == text,
       "gzip: the round trip gives the same bytes");

    rc = run("gzip", {"-k", "/home/me/docs/b.txt"});
    rc = run("gzip", {"zcat", "/home/me/docs/b.txt.gz"});
    ck(rc == 0 && has(g_out, "short"), "zcat: prints it", g_out);

    rc = run("gzip", {"tar", "czf", "/home/me/d.tar.gz", "/home/me/docs"});
    ck(rc == 0 && g_files.count("/home/me/d.tar.gz"), "tar: packs a folder", g_out);
    rc = run("gzip", {"tar", "tzf", "/home/me/d.tar.gz"});
    ck(rc == 0 && has(g_out, "notes.txt") && has(g_out, "b.txt.gz"), "tar: lists it", g_out);

    // A relative name is taken from the shell's working directory, as a native
    // command's is; "." and ".." work, and the name is shown as it was typed.
    g_pwd = "/home/me/docs";
    rc = run("gzip", {"-k", "notes.txt"});
    ck(rc == 0 && g_files.count("/home/me/docs/notes.txt.gz") && has(g_out, "notes.txt.gz") &&
       !has(g_out, "./"), "gzip: a relative name is taken from the working directory", g_out);
    rc = run("gzip", {"zcat", "../docs/./notes.txt.gz"});
    ck(rc == 0 && has(g_out, g_files["/home/me/docs/notes.txt"].c_str()), "zcat: with . and ..", g_out);
    g_pwd = "/";
    g_files["/r.txt"] = "root file\n";
    rc = run("gzip", {"r.txt"});
    ck(rc == 0 && g_files.count("/r.txt.gz"), "gzip: from /, a relative name is under /", g_out);
    rc = run("gzip", {"--help"});
    ck(rc == 0 && has(g_out, "Usage: gzip") && !has(g_out, "unknown option"), "gzip --help", g_out);
}

static void test_rpcmark(void) {
    reset_fs();
    int rc = run("rpcmark", {});
    ck(rc == 0 && has(g_out, "TOTAL") && has(g_out, "integer") && has(g_out, "filesys"),
       "rpcmark: runs to its total", g_out);
    ck(!g_files.count("/tmp/bench.tmp"), "rpcmark: its file is gone");
}

static void test_tuidemo(void) {
    reset_fs();
    g_keys = {'q', 'y'};
    int rc = run("tuidemo", {});
    ck(rc == 0 && has(g_out, "tuidemo: finished"), "tuidemo: q, then yes, ends it", g_out);
    ck(g_out.size() > 40, "tuidemo: it drew", g_out);
    ck(!g_tui, "tuidemo: the screen was closed");
}

static void test_comet_search(void) {
    reset_fs();
    g_web.clear();
    g_web["https://en.wikipedia.org/api/rest_v1/page/summary/Raspberry_Pi"] =
        "{\"title\":\"Raspberry Pi\",\"extract\":\"The Raspberry Pi is a series of small single-board computers.\"}";
    int rc = run("comet-search", {"comet-wiki", "Raspberry", "Pi"});
    ck(rc == 0 && has(g_out, "single-board computers"), "comet-wiki: a summary", g_out + " url " + g_last_url);
    rc = run("comet-search", {"pico"});
    ck(rc == 1 && has(g_out, "The request failed"), "comet-search: a failed fetch is said so", g_out);
}

static void test_backup(void) {
    reset_fs();
    g_files["/os/registry.cfg"] = "Sys.Name=dev\n";
    g_files["/os/users.cfg"] = "me:x\n";
    g_files["/etc/startup.cfg"] = "";
    int rc = run("backup", {"create", "one"});
    ck(rc == 0, "backup create: ok", g_out);
    ck(g_files.count("/etc/backups/one/registry.cfg") && g_files["/etc/backups/one/registry.cfg"] == "Sys.Name=dev\n",
       "backup create: the registry is copied", g_out);
    ck(g_files.count("/etc/backups/one/startup.cfg"), "backup create: an empty file is copied too");
    rc = run("backup", {"list"});
    ck(rc == 0 && has(g_out, "one"), "backup list: shows it", g_out);
    g_files["/os/registry.cfg"] = "Sys.Name=changed\n";
    rc = run("backup", {"restore", "one", "-y"});
    ck(rc != 0 && g_files["/os/registry.cfg"] == "Sys.Name=changed\n",
       "backup restore: refused, nothing written (it would need a reboot)", g_out);
}

static void test_fileexp(void) {
    reset_fs();
    g_files["/home/me/hello.txt"] = "hi\n";
    g_keys = {'q'};
    int rc = run("fileexp", {"/home/me"});
    ck(rc == 0, "fileexp: q ends it", g_out);
    ck(has(g_out, "hello.txt"), "fileexp: lists the folder", g_out);
    ck(!g_tui, "fileexp: the screen was closed");
}

int main(int argc, char **argv) {
    // wasmapps_test [name]: only the apps whose name contains it.
    struct { const char *name; void (*fn)(void); } tests[] = {
        {"fmtcheck", test_fmtcheck}, {"greet", test_greet}, {"calc", test_calc},
        {"gzip", test_gzip}, {"rpcmark", test_rpcmark}, {"tuidemo", test_tuidemo},
        {"comet-search", test_comet_search}, {"backup", test_backup}, {"fileexp", test_fileexp},
    };
    for (auto &t : tests) {
        if (argc > 1 && !strstr(t.name, argv[1])) continue;
        printf("%s\n", t.name);
        fflush(stdout);
        t.fn();
    }
    for (auto &p : g_peaks)
        printf("  %-13s peak %6u bytes  %s\n", p.first.c_str(), (unsigned)p.second,
               p.second <= PICO_BUDGET ? "" : "(more than a Pico gives an app)");
    printf("wasmapps_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
