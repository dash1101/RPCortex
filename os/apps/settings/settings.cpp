// settings: v1's panel, on the TUI.
//
// A SYSTEM PACKAGE since build 946 (PACKAGES.md, "System packages"): part of the
// OS, published with every firmware release and installed with it, but out of
// the firmware's slot (3.5 KB of it) and loaded only while the panel is open.
// Its version is the firmware build it came with. Who may open it is the
// firmware's to say (admin, from its table of system commands), as it was when
// this was built in.
//
// Rows are declarative on purpose. Adding a setting means adding a line to the
// table, not writing another screen.
#include "rpc_app.h"
#include "rpc_tui.h"

#include <stdio.h>
#include <string.h>

#ifndef RPC_SYS_VER
#define RPC_SYS_VER "0"
#endif
RPC_APP_VER_FLAGS("settings", RPC_SYS_VER, RPC_APP_F_ON_DEMAND);

#define FG_YELLOW 3
#define FG_CYAN   6
#define VAL_MAX   97          // a registry value is at most 96 characters

enum RowKind { ROW_BOOL, ROW_TEXT, ROW_INT, ROW_HEAD };

struct Row {
    RowKind     kind;
    const char *label;
    const char *key;      // registry key, or null for a heading
    const char *def;      // null: the board's own default (scrollback_default)
    const char *help;
};

// The order here is the order on screen. Headings are rows too, which keeps the
// list arithmetic to one kind of thing.
static const Row kRows[] = {
    {ROW_HEAD, "SYSTEM",        nullptr,               nullptr,  nullptr},
    {ROW_TEXT, "Device name",   "System.Device_ID",    "vela",   "Shown in the prompt"},
    {ROW_TEXT, "Owner",         "System.Owner",        "",       "Shown in sysinfo"},
    {ROW_BOOL, "Verbose boot",  "System.Verbose_Boot", "false",  "Print each step at boot"},

    {ROW_HEAD, "TIME",          nullptr,               nullptr,  nullptr},
    {ROW_INT,  "UTC offset",    "System.TZ_Offset",    "0",      "Whole hours, -12 to 14"},
    {ROW_BOOL, "NTP at boot",   "System.NTP_Boot",     "false",  "Set the clock over the network"},

    {ROW_HEAD, "NETWORK",       nullptr,               nullptr,  nullptr},
    {ROW_BOOL, "WiFi autoconnect", "WiFi.Auto",        "false",  "Rejoin a saved network at boot"},

    {ROW_HEAD, "UPDATES",       nullptr,               nullptr,  nullptr},
    {ROW_BOOL, "Keep rollback", "Update.Keep_Rollback", "false", "Save the old firmware on update (uses flash; RP2350 keeps it anyway)"},

    {ROW_HEAD, "MEMORY",        nullptr,               nullptr,  nullptr},
    {ROW_BOOL, "Auto paging",   "Swap.Auto",           "true",   "Page idle memory to flash"},

    {ROW_HEAD, "SHELL",         nullptr,               nullptr,  nullptr},
    {ROW_BOOL, "Colour",        "Shell.Color",         "true",   "ANSI colour in output"},
    {ROW_INT,  "History size",  "Shell.History",       "50",     "Lines of command history"},
    {ROW_INT,  "Idle logout",   "Shell.Idle_Logout",   "0",      "Minutes without typing; 0 is off"},

    {ROW_HEAD, "TABS",          nullptr,               nullptr,  nullptr},
    {ROW_TEXT, "Bar widgets",   "Tabs.Widgets", "clock,cpu,mem,free,io", "Right of the tabs, in order; the last go first"},
    {ROW_TEXT, "Prefix key",    "Tabs.Prefix",         "b",      "Ctrl+this letter, then a command"},
    {ROW_BOOL, "Mouse",         "Tabs.Mouse",          "true",   "Clicks pick tabs; Shift+drag selects text"},
    {ROW_INT,  "Scrollback",    "Tabs.Scrollback",     nullptr,  "KB of history each tab keeps, up to 64; 0 is off"},
};
#define N_ROWS ((int)(sizeof(kRows) / sizeof(kRows[0])))

// Tabs.Scrollback's default is per board (core/scrollback.h): none on a Pico W,
// whose heap is 100 KB, 4 KB on a Pico, 16 on the RP2350 boards.
static const char *scrollback_default(void) {
    char b[16] = "";
    fw_board(b, sizeof(b));
    if (!strcmp(b, "pico_w")) return "0";
    if (!strcmp(b, "pico")) return "4";
    return "16";
}

static bool row_selectable(int i) { return kRows[i].kind != ROW_HEAD; }

static void row_value(int i, char *out, unsigned cap) {
    const Row &r = kRows[i];
    out[0] = 0;
    if (!r.key) return;
    if (!fw_reg_get(r.key, out, cap)) snprintf(out, cap, "%s", r.def ? r.def : scrollback_default());
}

static void label_cb(void *, int i, char *out, unsigned cap) {
    const Row &r = kRows[i];
    if (r.kind == ROW_HEAD) { snprintf(out, cap, "%s", r.label); return; }
    char val[VAL_MAX];
    row_value(i, val, sizeof(val));
    if (r.kind == ROW_BOOL) snprintf(out, cap, " %-18s [%s]", r.label, strcmp(val, "true") == 0 ? "x" : " ");
    else                    snprintf(out, cap, " %-18s %s", r.label, val[0] ? val : "(not set)");
}

// Editing a value happens on the bottom line rather than in a popup: one line
// of screen, no second layout to get right, and the panel stays visible.
static bool edit_value(const Row &r, int ri, char *buf, unsigned cap) {
    row_value(ri, buf, cap);
    unsigned n = (unsigned)strlen(buf);
    for (;;) {
        int w = 0, h = 0;
        fw_tui_size(&w, &h);
        char line[200];
        snprintf(line, sizeof(line), " %s: %s", r.label, buf);
        fw_tui_fill(0, h - 1, w, 1, ' ', FW_ATTR_REVERSE, 0);
        fw_tui_text(0, h - 1, line, FW_ATTR_REVERSE, 0);
        rt_text(w - 24, h - 1, 24, "enter saves  esc cancels", FW_ATTR_REVERSE, 0);
        fw_tui_present();

        FwTuiEvent e;
        if (!fw_tui_poll(&e)) { fw_task_sleep_ms(5); continue; }
        if (e.kind != RT_EV_KEY) continue;
        if (e.key == '\r' || e.key == '\n') return true;
        if (e.key == FW_KEY_ESC || e.key == 3) return false;
        if ((e.key == 8 || e.key == 0x7f) && n) { buf[--n] = 0; continue; }
        if (e.key >= 32 && e.key < 127 && n + 1 < cap) { buf[n++] = (char)e.key; buf[n] = 0; }
    }
}

// DEVICE-UNCONFIRMED as a panel on a board: driven by keys on the host
// (os/host/sysapps_test.cpp); on a Pico W only the refusal for a guest has run.
static int cmd_settings(int, char **) {
    fw_tui_begin();
    int w = 0, h = 0;
    fw_tui_size(&w, &h);
    if (!w || !h) {
        fw_tui_end();
        fw_printf("Could not start the settings panel.\n");
        return 1;
    }

    RtList list;
    rt_list_init(&list, N_ROWS);
    // Never start on a heading, which cannot be actioned.
    while (list.sel < N_ROWS && !row_selectable(list.sel)) list.sel++;

    // Recommended actions (`tips`), counted once: shown on the line above the
    // list, which the box leaves empty.
    FwSysInfo si;
    memset(&si, 0, sizeof(si));
    si.size = sizeof(si);
    fw_sys_info(&si, sizeof(si));
    char tips_line[64] = "";
    if (si.tips) snprintf(tips_line, sizeof(tips_line), "%u recommended action%s: 'tips' after quitting",
                          (unsigned)si.tips, si.tips == 1 ? "" : "s");

    bool dirty = true, running = true, changed = false, refused = false;
    while (running) {
        fw_tui_size(&w, &h);
        RtRect body{1, 2, w - 2, h - 5};
        if (dirty) {
            dirty = false;
            fw_tui_clear();
            fw_tui_box(0, 0, w, h - 1, "Settings", FW_ATTR_NORMAL, FG_CYAN);
            rt_list_draw(&list, body, label_cb, nullptr);
            if (tips_line[0]) rt_text(2, 1, w - 4, tips_line, FW_ATTR_BOLD, FG_YELLOW);
            // The help for whatever is selected, so the panel explains itself
            // rather than needing documentation beside it.
            const Row &sel = kRows[list.sel];
            fw_tui_fill(0, h - 1, w, 1, ' ', FW_ATTR_REVERSE, 0);
            if (refused) rt_text(1, h - 1, w - 32, "That setting needs sudo; nothing was changed.", FW_ATTR_REVERSE, 0);
            else if (sel.help) rt_text(1, h - 1, w - 32, sel.help, FW_ATTR_REVERSE, 0);
            rt_text(w - 30, h - 1, 30, "enter changes   q saves and quits", FW_ATTR_REVERSE, 0);
            fw_tui_present();
        }

        FwTuiEvent e;
        bool busy = false;
        while (fw_tui_poll(&e)) {
            busy = true;
            dirty = true;
            int page = body.h > 1 ? body.h - 1 : 1;
            int target = list.sel, dir = 0;
            if (e.kind == FW_EV_RESIZE) continue;        // drawn again at the new size
            if (e.kind == RT_EV_KEY) {
                refused = false;
                switch (e.key) {
                    case FW_KEY_UP:   target = list.sel - 1;    dir = -1; break;
                    case FW_KEY_DOWN: target = list.sel + 1;    dir =  1; break;
                    case FW_KEY_PGUP: target = list.sel - page; dir = -1; break;
                    case FW_KEY_PGDN: target = list.sel + page; dir =  1; break;
                    case FW_KEY_HOME: target = 0;               dir =  1; break;
                    case FW_KEY_END:  target = N_ROWS - 1;      dir = -1; break;
                    case 'q': case 3: case FW_KEY_ESC: running = false; break;
                    case 12: fw_tui_refresh(); break;      // Ctrl+L: re-measure and repaint
                    case '\r': case '\n': case ' ': {
                        const Row &r = kRows[list.sel];
                        if (r.kind == ROW_BOOL) {
                            char v[VAL_MAX];
                            row_value(list.sel, v, sizeof(v));
                            if (fw_reg_set(r.key, strcmp(v, "true") == 0 ? "false" : "true")) changed = true;
                            else refused = true;
                        } else if (r.key) {
                            char buf[VAL_MAX];
                            if (edit_value(r, list.sel, buf, sizeof(buf))) {
                                if (fw_reg_set(r.key, buf)) changed = true;
                                else refused = true;
                            }
                        }
                        break;
                    }
                    default: break;
                }
            } else if (e.kind == RT_EV_MOUSE) {
                if (e.mouse == 3)      { target = list.sel - 2; dir = -1; }
                else if (e.mouse == 4) { target = list.sel + 2; dir =  1; }
                else if (e.mouse == 0 && rt_inside(body, e.x, e.y)) {
                    int idx = list.top + (e.y - body.y);
                    if (idx < N_ROWS && row_selectable(idx)) list.sel = idx;
                }
            }
            // Onto the nearest row that can be changed, the way the move was going,
            // so arrow keys never land on a heading; from the far end of the list,
            // back the other way.
            if (dir) {
                if (target < 0) target = 0;
                if (target >= N_ROWS) target = N_ROWS - 1;
                int n = target;
                while (n >= 0 && n < N_ROWS && !row_selectable(n)) n += dir;
                if (n < 0 || n >= N_ROWS) { n = target; while (n >= 0 && n < N_ROWS && !row_selectable(n)) n -= dir; }
                if (n >= 0 && n < N_ROWS) list.sel = n;
            }
            rt_list_clamp(&list, body.h);
        }
        if (!busy) fw_task_sleep_ms(5);
    }

    fw_tui_end();
    if (changed) {
        fw_reg_save();
        fw_printf("\033[96m[\033[97m@\033[96m]\033[0m Settings saved.\n");
    } else {
        fw_printf("\033[95m[\033[97m:\033[95m]\033[0m No changes.\n");
    }
    return 0;
}

extern "C" int app_main(int arg) {
    (void)arg;
    rpc_register_command("settings", "change system settings in a panel", cmd_settings);
    return 0;
}
