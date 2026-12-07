// The system packages (core/sysapps.h): the firmware's table of them, and the three
// packages themselves (os/apps/top, fetch, settings) against a fake device.
//
// What this proves:
//   * the table's arithmetic: the removed list, what to install, where a build's
//     list is published;
//   * that each package registers exactly the commands the table says it does,
//     with the same help line, under the package name the table gives (the
//     firmware notes a command from the table at boot and loads that package
//     when it is typed: a mismatch is a command that cannot be found);
//   * that a command which needed admin or sudo built in has the same level in the
//     table (settings: admin), since a package cannot say so itself;
//   * what each command prints, from the fake device's figures, and that settings
//     changes and saves a setting from the keys a person would press.
//
// The packages are included in namespaces, as packages_test does: each is a
// translation unit of its own on the device and defines rpc_app_header.

#include "rpc_app.h"
#include "rpc_tui.h"
#include "sysapps.h"
#include "perms.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

static int checks = 0, fails = 0;
static void ck(bool c, const std::string &what) {
    checks++;
    if (!c) { fails++; printf("  FAIL: %s\n", what.c_str()); }
}

// --- the fake device -----------------------------------------------------------------

static std::string g_out;
static uint32_t g_ms;
static int g_stop, g_keys;
struct Reg { std::string k, v; };
static std::vector<Reg> g_reg;
static int g_reg_saves, g_reg_refuse;
struct Registered { std::string name, help; };
static std::vector<Registered> g_cmds;

extern "C" {
int fw_printf(const char *fmt, ...) {
    char b[1024];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    g_out += b;
    return n;
}
void *fw_malloc(size_t n) { return malloc(n); }
void fw_free(void *p) { free(p); }
uint32_t fw_millis(void) { return g_ms; }
void fw_task_sleep_ms(uint32_t ms) { g_ms += ms; }
int fw_task_should_stop(void) { return g_stop; }
// g_keys: how many calls answer "nothing" before a key arrives (0: never).
int fw_key_get(void) {
    if (g_keys <= 0) return -1;
    return --g_keys == 0 ? 'x' : -1;
}
uint32_t fw_heap_total(void) { return 300 * 1024; }
uint32_t fw_heap_free(void) { return 200 * 1024; }
uint32_t fw_heap_largest(void) { return 150 * 1024; }
uint32_t fw_cpu_percent(void) { return 7; }
uint32_t fw_cores(void) { return 2; }
uint32_t fw_clock_hz(void) { return 150000000; }
int fw_board(char *out, unsigned cap) { snprintf(out, cap, "pico2_w"); return 1; }
int fw_power_source(void) { return FW_POWER_USB; }
int fw_net_connected(void) { return 1; }
int fw_net_ssid(char *out, unsigned cap) { return snprintf(out, cap, "dash_"); }
int fw_sys_info(FwSysInfo *out, uint32_t size) {
    FwSysInfo s;
    memset(&s, 0, sizeof(s));
    s.size = sizeof(s);
    snprintf(s.os, sizeof(s.os), "v2.0.950-beta");
    snprintf(s.codename, sizeof(s.codename), "Vela II");
    snprintf(s.image, sizeof(s.image), "standard");
    snprintf(s.user, sizeof(s.user), "dash");
    s.uptime_s = 3725;
    s.commands = 141;
    s.users = 2;
    s.base_mhz = 150;
    s.tips = 1;
    s.cached = 20 * 1024;
    s.screen = 0;                       // as rpc exec: top draws one frame
    if (size > sizeof(s)) size = sizeof(s);
    memcpy(out, &s, size);
    return (int)size;
}
int fw_pkg_loaded(FwPkgInfo *out, int max) {
    if (max < 2) return 0;
    memset(out, 0, 2 * sizeof(FwPkgInfo));
    snprintf(out[0].name, sizeof(out[0].name), "top");      out[0].bytes = 6 * 1024;  out[0].in_use = 1;
    snprintf(out[1].name, sizeof(out[1].name), "novad1");   out[1].bytes = 61 * 1024; out[1].in_use = 0;
    return 2;
}
int fw_task_list(FwTaskInfo *out, int max) {
    static const struct { int pid; const char *name; char st; uint32_t cpu; } k[] = {
        {1, "idle", 'R', 0}, {2, "shell", 'S', 0}, {3, "usb", 'S', 0}, {7, "wifi-join", 'B', 0},
    };
    int n = 0;
    for (auto &t : k) {
        if (n >= max) break;
        memset(&out[n], 0, sizeof(out[n]));
        out[n].pid = t.pid;
        snprintf(out[n].name, sizeof(out[n].name), "%s", t.name);
        out[n].state = t.st;
        out[n].stack_size = 8192; out[n].stack_used = 2900;
        // The shell keeps using a quarter of the time, so it is the busiest.
        out[n].cpu_ms = t.pid == 2 ? g_ms / 4 : t.pid == 1 ? g_ms : 0;
        n++;
    }
    return n;
}
int fw_swap_stats(FwSwapStats *out, uint32_t size) {
    FwSwapStats s;
    memset(&s, 0, sizeof(s));
    s.used_kb = 12; s.size_kb = 256; s.hits = 40; s.page_ins = 2; s.page_outs = 3;
    if (size > sizeof(s)) size = sizeof(s);
    memcpy(out, &s, size);
    return (int)size;
}
int fw_storage_io(FwStorageIo *out, int max) {
    if (max < 1) return 0;
    memset(out, 0, sizeof(*out));
    out[0].busy_permille = 25; out[0].read_bps = 1536; out[0].write_bps = 512;
    return 1;
}
int fw_storage_roots(FwStorageRoot *out, int max) {
    if (max < 1) return 0;
    memset(out, 0, sizeof(*out));
    snprintf(out[0].label, sizeof(out[0].label), "On-Board");
    snprintf(out[0].path, sizeof(out[0].path), "/");
    out[0].present = 1; out[0].total_kb = 1792; out[0].free_kb = 1200;
    return 1;
}
int fw_reg_get(const char *k, char *out, uint32_t cap) {
    for (auto &r : g_reg) if (r.k == k) { snprintf(out, cap, "%s", r.v.c_str()); return 1; }
    return 0;
}
int fw_reg_set(const char *k, const char *v) {
    if (g_reg_refuse) return 0;
    for (auto &r : g_reg) if (r.k == k) { r.v = v; return 1; }
    g_reg.push_back({k, v});
    return 1;
}
void fw_reg_save(void) { g_reg_saves++; }
int rpc_register_command(const char *name, const char *help, RpcCommandFn) {
    g_cmds.push_back({name, help ? help : ""});
    return 1;
}

// The screen: a grid, and a script of keys.
static int  W = 80, H = 24, g_tui_on, g_tui_begun;
static char cell[24][81];
static void put(int x, int y, char c) { if (x >= 0 && y >= 0 && x < W && y < H) cell[y][x] = c; }
void fw_tui_begin(void) { g_tui_on = 1; g_tui_begun++; }
void fw_tui_end(void) { g_tui_on = 0; }
void fw_tui_size(int *w, int *h) { *w = g_tui_on ? W : 0; *h = g_tui_on ? H : 0; }
void fw_tui_clear(void) { for (int y = 0; y < 24; y++) { memset(cell[y], ' ', 80); cell[y][80] = 0; } }
void fw_tui_text(int x, int y, const char *s, unsigned char, unsigned char) { for (int i = 0; s[i]; i++) put(x + i, y, s[i]); }
void fw_tui_fill(int x, int y, int w, int h, char ch, unsigned char, unsigned char) {
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) put(x + i, y + j, ch);
}
void fw_tui_box(int x, int y, int w, int h, const char *title, unsigned char, unsigned char) {
    for (int i = 0; i < w; i++) { put(x + i, y, '-'); put(x + i, y + h - 1, '-'); }
    if (title) fw_tui_text(x + 2, y, title, 0, 0);
}
void fw_tui_present(void) {}
int fw_tui_refresh(void) { return 1; }
static std::vector<FwTuiEvent> g_script;
static size_t g_at;
int fw_tui_poll(FwTuiEvent *out) {
    if (g_at < g_script.size()) { *out = g_script[g_at++]; return 1; }
    // The script has run out: Escape, which leaves an edit and then the panel. A
    // panel still waiting after a few of those is a bug: stop rather than spin.
    if (++g_at > g_script.size() + 16) {
        printf("  FAIL: settings kept waiting after the script ended\n");
        exit(1);
    }
    if ((g_at - g_script.size()) % 2) return 0;          // nothing waiting, then Escape
    FwTuiEvent e{}; e.kind = 1; e.key = FW_KEY_ESC;
    *out = e;
    return 1;
}
}

static void keys(std::initializer_list<int> ks) {
    g_script.clear(); g_at = 0;
    for (int k : ks) { FwTuiEvent e{}; e.kind = 1; e.key = k; g_script.push_back(e); }
}
static std::string screen_row(int y) { return std::string(cell[y], 80); }
static bool on_screen(const char *s) {
    for (int y = 0; y < H; y++) if (screen_row(y).find(s) != std::string::npos) return true;
    return false;
}

// --- the packages ----------------------------------------------------------------------

namespace pkg_top {
#define app_main top_app_main
#include "../apps/top/top.cpp"
#undef app_main
}
namespace pkg_fetch {
#define app_main fetch_app_main
#include "../apps/fetch/fetch.cpp"
#undef app_main
}
namespace pkg_settings {
#define app_main settings_app_main
#include "../apps/settings/settings.cpp"
#undef app_main
}

struct Pkg { const char *dir; const RpcAppHeader *hdr; int (*main_fn)(int); };
static const Pkg kPkgs[] = {
    {"top",      &pkg_top::rpc_app_header,      pkg_top::top_app_main},
    {"fetch",    &pkg_fetch::rpc_app_header,    pkg_fetch::fetch_app_main},
    {"settings", &pkg_settings::rpc_app_header, pkg_settings::settings_app_main},
};

// --- the table ---------------------------------------------------------------------------

static void table(void) {
    uint32_t n = 0;
    const SysCmd *t = sysapps_table(&n);
    ck(n >= 3, "the table has the system commands");
    ck(sysapps_cmd("top") && !strcmp(sysapps_cmd("top")->pkg, "top"), "top is in the top package");
    ck(sysapps_cmd("settings") && sysapps_cmd("settings")->level == LEVEL_ADMIN,
       "settings needs an admin, as it did built in");
    ck(sysapps_cmd("fetch") && sysapps_cmd("fetch")->level == LEVEL_USER, "fetch is anyone's");
    ck(!sysapps_cmd("ls") && !sysapps_cmd(nullptr) && !sysapps_cmd(""), "ls is not a system command");
    ck(sysapps_is_pkg("fetch") && !sysapps_is_pkg("novad1") && !sysapps_is_pkg(nullptr), "is_pkg");
    // Every package once, in order.
    std::string pk;
    for (uint32_t i = 0; const char *p = sysapps_pkg_at(i); i++) pk += std::string(p) + " ";
    ck(pk == "top fetch settings ", "the packages, each once: " + pk);
    for (uint32_t i = 0; i < n; i++)
        ck(t[i].level == LEVEL_USER || t[i].level == LEVEL_ADMIN || t[i].level == LEVEL_SYSTEM,
           std::string("a real level for ") + t[i].cmd);

    // The removed list.
    ck(sysapps_list_has("top,fetch", "fetch") && sysapps_list_has("top,fetch", "top"), "list_has");
    ck(!sysapps_list_has("top,fetch", "fet") && !sysapps_list_has("topper", "top") &&
       !sysapps_list_has("", "top") && !sysapps_list_has(nullptr, "top"), "list_has is by whole names");
    char out[64];
    ck(sysapps_list_set("", "top", true, out, sizeof(out)) && !strcmp(out, "top"), "add to nothing");
    ck(sysapps_list_set("top", "fetch", true, out, sizeof(out)) && !strcmp(out, "top,fetch"), "add one");
    ck(sysapps_list_set("top,fetch", "fetch", true, out, sizeof(out)) && !strcmp(out, "top,fetch"),
       "adding one there already does not repeat it");
    ck(sysapps_list_set("top,fetch,settings", "fetch", false, out, sizeof(out)) && !strcmp(out, "top,settings"),
       "take one out of the middle");
    ck(sysapps_list_set("top", "top", false, out, sizeof(out)) && !strcmp(out, ""), "take the last one out");
    ck(sysapps_list_set(",top,,fetch,", "x", false, out, sizeof(out)) && !strcmp(out, "top,fetch"),
       "empty items go");
    ck(!sysapps_list_set("top,fetch", "settings", true, out, 10), "one that would not fit is refused");

    // What to do.
    ck(sysapps_decide(nullptr, "2.0.950", false, false) == SYS_INSTALL, "missing: install");
    ck(sysapps_decide("2.0.940", "2.0.950", false, false) == SYS_INSTALL, "another build's: install");
    ck(sysapps_decide("2.0.950", "2.0.950", false, false) == SYS_CURRENT, "this build's: nothing");
    ck(sysapps_decide(nullptr, "2.0.950", true, false) == SYS_REMOVED, "removed: left alone");
    ck(sysapps_decide("2.0.940", "2.0.950", true, false) == SYS_REMOVED, "removed, even when old");
    ck(sysapps_decide(nullptr, "2.0.950", true, true) == SYS_INSTALL, "removed but asked for by name: install");

    // Where a build's list is.
    char url[200];
    ck(sysapps_list_url("https://raw.githubusercontent.com/dash1101/RPCortex/main/releases/latest.json",
                        "2.0.950", "armv8m", url, sizeof(url)) &&
       !strcmp(url, "https://raw.githubusercontent.com/dash1101/RPCortex/main/releases/sys/2.0.950/armv8m.json"),
       std::string("the list's URL: ") + url);
    ck(sysapps_list_url("http://10.0.0.2:8000/stable.json", "2.0.1", "armv6m", url, sizeof(url)) &&
       !strcmp(url, "http://10.0.0.2:8000/sys/2.0.1/armv6m.json"), "beside a test image's list");
    ck(!sysapps_list_url("latest.json", "2.0.950", "armv8m", url, sizeof(url)) && !url[0], "no directory: refused");
    ck(!sysapps_list_url("https://x/latest.json", "", "armv8m", url, sizeof(url)), "no build: refused");
    ck(!sysapps_list_url("https://x/latest.json", "2.0.950", "armv8m", url, 20) && !url[0], "too long: refused");
}

// --- each package: what it registers -------------------------------------------------------

static void registrations(void) {
    uint32_t n = 0;
    const SysCmd *t = sysapps_table(&n);
    for (const Pkg &p : kPkgs) {
        g_cmds.clear();
        p.main_fn(0);
        ck(!strcmp(p.hdr->name, p.dir), std::string(p.dir) + "'s header names it " + p.hdr->name);
        ck((p.hdr->flags & RPC_APP_F_ON_DEMAND) != 0, std::string(p.dir) + " loads only while it runs");
        ck(sysapps_is_pkg(p.hdr->name), std::string(p.dir) + " is a system package in the table");
        // What it registers is what the table says, both ways.
        for (auto &c : g_cmds) {
            const SysCmd *s = sysapps_cmd(c.name.c_str());
            ck(s && !strcmp(s->pkg, p.hdr->name), p.hdr->name + std::string(" registers '") + c.name +
               "', which the table gives to it");
            ck(s && c.help == s->help, "the help line of '" + c.name + "' matches the table");
        }
        for (uint32_t i = 0; i < n; i++) {
            if (strcmp(t[i].pkg, p.hdr->name)) continue;
            bool found = false;
            for (auto &c : g_cmds) if (c.name == t[i].cmd) found = true;
            ck(found, std::string("the table's '") + t[i].cmd + "' is registered by " + p.hdr->name);
        }
    }
}

// --- what they print ------------------------------------------------------------------------

static void top_output(void) {
    g_out.clear(); g_ms = 1000;
    char a0[] = "top", a1[] = "-n", a2[] = "1";
    char *argv[] = {a0, a1, a2};
    int rc = pkg_top::cmd_top(3, argv);
    ck(rc == 0, "top -n 1 returns 0");
    ck(g_out.find("Mem") != std::string::npos && g_out.find("100 KB of 300 KB used") != std::string::npos,
       "top: the memory line");
    ck(g_out.find("cached 20 KB") != std::string::npos, "top: what idle packages hold");
    ck(g_out.find("12 KB of 256 KB") != std::string::npos && g_out.find("paged out 3, back in 2") != std::string::npos,
       "top: the swap line");
    ck(g_out.find("flash 2.5% busy") != std::string::npos && g_out.find("read 1.5 KB/s") != std::string::npos &&
       g_out.find("CPU 7%") != std::string::npos, "top: the disk line");
    ck(g_out.find("novad1 61 KB (idle)") != std::string::npos && g_out.find("top 6 KB") != std::string::npos &&
       g_out.find("novad1") < g_out.find("top 6 KB"), "top: the packages, biggest first");
    ck(g_out.find("shell") != std::string::npos && g_out.find("2.8K/8.0K") != std::string::npos,
       "top: the tasks with their stacks");
    // The shell had a quarter of the window: the busiest, first after the header.
    size_t hdr = g_out.find("PID"), shell = g_out.find(" shell "), usb = g_out.find(" usb ");
    ck(hdr != std::string::npos && shell != std::string::npos && usb != std::string::npos && shell < usb,
       "top: busiest first");
    ck(g_out.find("\033[J") == std::string::npos, "top: one frame draws no clear-to-end");

    g_out.clear();
    char b1[] = "-x";
    char *bad[] = {a0, b1};
    ck(pkg_top::cmd_top(2, bad) == 1 && g_out.find("top -n 1") != std::string::npos, "top: bad option, usage");
}

static void fetch_output(void) {
    g_out.clear(); g_ms = 0; g_reg.clear();
    g_reg.push_back({"System.Device_ID", "bench"});
    char a0[] = "fetch";
    char *argv[] = {a0};
    ck(pkg_fetch::cmd_fetch(1, argv) == 0, "fetch returns 0");
    ck(g_out.find("dash") != std::string::npos && g_out.find("bench") != std::string::npos, "fetch: user@host");
    ck(g_out.find("RPCortex v2.0.950-beta Vela II") != std::string::npos, "fetch: the OS line");
    ck(g_out.find("pico2_w (RP2350)") != std::string::npos, "fetch: the board and chip");
    ck(g_out.find("1h 2m") != std::string::npos, "fetch: uptime");
    ck(g_out.find("141 commands") != std::string::npos, "fetch: the command count");
    ck(g_out.find("2x Cortex-M33 @ 150 MHz  (2 cores in use)  7% busy") != std::string::npos, "fetch: the CPU line");
    ck(g_out.find("4 running") != std::string::npos, "fetch: tasks");
    ck(g_out.find("100 / 300 KB") != std::string::npos, "fetch: memory");
    ck(g_out.find("12 KB of 256 KB, 42 hits") != std::string::npos, "fetch: swap");
    ck(g_out.find("592 / 1792 KB") != std::string::npos, "fetch: disk");
    ck(g_out.find("dash_") != std::string::npos && g_out.find("USB") != std::string::npos, "fetch: network and power");
    ck(g_out.find("2 accounts") != std::string::npos, "fetch: users");
    ck(g_out.find(":::::::") != std::string::npos, "fetch: the logo");

    g_out.clear();
    char c1[] = "green";
    char *green[] = {a0, c1};
    ck(pkg_fetch::cmd_fetch(2, green) == 0 && g_out.find("\033[92m") != std::string::npos, "fetch green: the accent");
    g_out.clear();
    char c2[] = "purple";
    char *bad[] = {a0, c2};
    ck(pkg_fetch::cmd_fetch(2, bad) == 1 && g_out.find("not an option or a colour") != std::string::npos,
       "fetch: an unknown colour");
    // Watch: redrawn until a key.
    g_out.clear(); g_keys = 0;
    char w1[] = "-w", w2[] = "1";
    char *watch[] = {a0, w1, w2};
    g_stop = 1;                          // Ctrl+C at the first check
    ck(pkg_fetch::cmd_fetch(3, watch) == 0 && g_out.find("every 1s") != std::string::npos, "fetch -w: one frame, then Ctrl+C");
    g_stop = 0;
    g_out.clear();
    g_keys = 3;                          // past the drain at the start, then a key
    ck(pkg_fetch::cmd_fetch(3, watch) == 0 && g_out.find("Any key stops it") != std::string::npos,
       "fetch -w: one frame, then a key");
}

static void settings_panel(void) {
    g_reg.clear(); g_reg_saves = 0; g_reg_refuse = 0; g_out.clear(); g_tui_begun = 0;
    // Down from "Device name" to "Owner", "Verbose boot": toggle it, quit.
    keys({FW_KEY_DOWN, FW_KEY_DOWN, '\r', 'q'});
    char a0[] = "settings";
    char *argv[] = {a0};
    ck(pkg_settings::cmd_settings(1, argv) == 0, "settings returns 0");
    char v[32] = "";
    ck(fw_reg_get("System.Verbose_Boot", v, sizeof(v)) && !strcmp(v, "true"), "settings: Enter toggled Verbose boot");
    ck(g_reg_saves == 1 && g_out.find("Settings saved.") != std::string::npos, "settings: saved once, and said so");
    ck(on_screen("Settings") && on_screen("Device name") && on_screen("1 recommended action"),
       "settings: the panel, with the recommended actions");

    // Typing a value: Device name is the first row it starts on.
    g_reg.clear(); g_reg_saves = 0; g_out.clear();
    keys({'\r', 8, 8, 8, 8, 'b', 'o', 'x', '\r', 'q'});
    pkg_settings::cmd_settings(1, argv);
    ck(fw_reg_get("System.Device_ID", v, sizeof(v)) && !strcmp(v, "box"), std::string("settings: edited to ") + v);

    // Up at the first row stays there; Escape leaves an edit unchanged.
    g_reg.clear(); g_out.clear();
    keys({FW_KEY_UP, FW_KEY_UP, ' ', FW_KEY_ESC, 'q'});
    pkg_settings::cmd_settings(1, argv);
    ck(g_reg.empty() && g_out.find("No changes.") != std::string::npos, "settings: Escape on an edit changes nothing");

    // Down past the TIME heading: Owner, Verbose boot, then UTC offset (not TIME).
    g_reg.clear();
    keys({FW_KEY_HOME, FW_KEY_DOWN, FW_KEY_DOWN, FW_KEY_DOWN, ' ', '7', '\r', 'q'});
    pkg_settings::cmd_settings(1, argv);
    ck(fw_reg_get("System.TZ_Offset", v, sizeof(v)) && !strcmp(v, "07"), "settings: the TIME heading is skipped");

    // End is the last row, Tabs.Scrollback; Up from Device name goes nowhere.
    g_reg.clear();
    keys({FW_KEY_END, ' ', 8, 8, '8', '\r', 'q'});
    pkg_settings::cmd_settings(1, argv);
    ck(fw_reg_get("Tabs.Scrollback", v, sizeof(v)) && !strcmp(v, "8"), std::string("settings: End, then edited: ") + v);

    // The board's own default for the scrollback (core/scrollback.h).
    char sb[16];
    snprintf(sb, sizeof(sb), "%s", pkg_settings::scrollback_default());
    ck(!strcmp(sb, "16"), "settings: 16 KB of scrollback is a Pico 2 W's default");

    // A refused write says so and saves nothing.
    g_reg.clear(); g_reg_saves = 0; g_reg_refuse = 1; g_out.clear();
    keys({FW_KEY_DOWN, FW_KEY_DOWN, '\r', 'q'});
    pkg_settings::cmd_settings(1, argv);
    ck(g_reg_saves == 0 && g_out.find("No changes.") != std::string::npos, "settings: a refused write is not a change");
    g_reg_refuse = 0;

    // No screen: said, and nothing else happens.
    W = 0;
    g_out.clear();
    keys({'q'});
    int rc = pkg_settings::cmd_settings(1, argv);
    W = 80;
    ck(rc == 1 && g_out.find("Could not start") != std::string::npos, "settings: no screen, said");
}

int main(void) {
    table();
    registrations();
    top_output();
    fetch_output();
    settings_panel();
    printf("sysapps_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
