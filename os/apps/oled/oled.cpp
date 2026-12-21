// oled: the display driver for the small I2C OLED panels (SSD1306, SSD1309, SH1106).
//
// The first display driver (PACKAGES.md, "The display"). It attaches to the
// firmware as the display, and from then on whatever a program shows with
// fw_display_show, and the console's last lines with `display console on`, goes on
// this panel. A program never needs to know which panel it is.
//
//   oled start [ssd1309|ssd1306|sh1106] [sda scl]   attach and run in the background
//   oled stop
//   oled test                                       each controller in turn, with a pattern
//   oled                                            what is running
//
// The kind and the pins are remembered (Apps.Oled.Kind, Apps.Oled.Pins), so after the
// first `oled start` a plain one is enough; `sudo service add oled "oled start"`
// starts it at every boot. The pins default to GP4 and GP5, I2C0 on a bare Pico.
//
// These panels cannot be told apart in software: they share an address and answer
// nothing that names them. The default is the SSD1309; `oled test` shows a pattern
// on each in turn, which is the honest way to find out.
//
// DEVICE-UNCONFIRMED: the bytes are host-tested against Phylax D1's driver, which is
// proven on glass (oled_test); this package has not yet lit a panel itself.
#include "rpc_app.h"
#include "oledpanel.h"

#include <stdio.h>
#include <string.h>

// A display driver (rpc_app.h, RPC_APP_F_DRIVER): `driver list` shows it under
// "display", and `driver use display oled [kind=...] [sda=.. scl=..]` runs
// `oled start` with those words at once and at every boot.
RPC_APP_VER_FLAGS("oled", "1.1", RPC_APP_F_DRIVER | RPC_APP_DRIVER_CLASS(RPC_DRIVER_DISPLAY));

#define I2C_HZ     1000000
#define W          128
#define H          64
#define PAGES      8

struct State {
    oledp::Panel panel;
    unsigned bus, addr;
    int sda, scl;
    int kind;
    uint8_t frame[W * PAGES];
    char name[24];
};

static State g;
static volatile bool g_running, g_stop;
static volatile int  g_pid;

static int bus_write(void *, const uint8_t *b, unsigned n) { return fw_i2c_write(g.bus, g.addr, b, n, 0); }

static bool s_eq(const char *a, const char *b) { return strcmp(a, b) == 0; }

static int to_int(const char *s, int def) {
    if (!s || !*s) return def;
    int v = 0;
    for (; *s; s++) { if (*s < '0' || *s > '9') return def; v = v * 10 + (*s - '0'); }
    return v;
}

static void settings(int *kind, int *sda, int *scl) {
    char b[24];
    *kind = oledp::KIND_SSD1309;
    if (fw_reg_get("Apps.Oled.Kind", b, sizeof(b)) > 0 && oledp::kind_from_name(b) >= 0) *kind = oledp::kind_from_name(b);
    *sda = 4; *scl = 5;
    if (fw_reg_get("Apps.Oled.Pins", b, sizeof(b)) > 0) {
        char *sp = strchr(b, ' ');
        if (sp) { *sp = 0; *sda = to_int(b, 4); *scl = to_int(sp + 1, 5); }
    }
}

// Is Phylax D1's GUI running? It drives the same panel with its own copy of this code;
// two drivers on one bus write over each other.
static bool d1_running(void) {
    FwTaskInfo t[24];
    int n = fw_task_list(t, 24);
    for (int i = 0; i < n; i++)
        if (!strcmp(t[i].name, "novagui")) return true;            // its screen task
    return false;
}

// Bring the bus and the panel up. 0, or a message.
static const char *bring_up(int kind) {
    // The bus follows from the pin on RP2: SDA on GP0/1, 4/5, 8/9... is I2C0, on 2/3, 6/7... I2C1.
    g.bus = (unsigned)(((g.sda / 2) % 2) ? 1 : 0);
    if (fw_i2c_init(g.bus, (unsigned)g.sda, (unsigned)g.scl, I2C_HZ) != 0) return "those pins cannot be an I2C bus";
    uint8_t nop[2] = { OLEDP_CMD, 0xe3 };
    if      (fw_i2c_write(g.bus, 0x3c, nop, 2, 0) >= 0) g.addr = 0x3c;
    else if (fw_i2c_write(g.bus, 0x3d, nop, 2, 0) >= 0) g.addr = 0x3d;
    else return "nothing answered at 0x3c or 0x3d: check the wiring and the pins";
    g.panel.wr = bus_write;
    g.panel.ctx = nullptr;
    if (!oledp::begin(&g.panel, (oledp::Kind)kind)) return "the panel stopped answering";
    g.kind = kind;
    snprintf(g.name, sizeof(g.name), "oled %s", oledp::kind_name((oledp::Kind)kind));
    return nullptr;
}

static int driver_task(void *) {
    FwDisplayInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    info.width = W; info.height = H; info.format = FW_DISPLAY_MONO_VLSB;
    snprintf(info.name, sizeof(info.name), "%s", g.name);
    int a = fw_display_attach(&info);
    if (a != 1) {
        fw_log(1, a == -2 ? "oled: this image has no display support (add the drivers feature)"
                          : a == 0 ? "oled: another display driver is attached"
                                   : "oled: this firmware does not take a 128x64 mono panel");
        g_running = false;
        return 1;
    }
    // A blank panel to start with, rather than whatever it held before.
    memset(g.frame, 0, sizeof(g.frame));
    oledp::push(&g.panel, g.frame, W, PAGES);

    FwFrameBuf fb = { g.frame, W, H };
    FwDisplayEvent ev;
    while (!g_stop && !fw_task_should_stop()) {
        memset(&ev, 0, sizeof(ev));
        ev.size = sizeof(ev);
        int r = fw_display_wait(&fb, &ev, 500);
        if (r < 0) break;
        if (r == 0) continue;
        if (ev.kind == FW_DISPLAY_EV_FRAME) {
            if (oledp::push(&g.panel, g.frame, W, PAGES) < 0 && g.panel.fails >= 30) {
                // About a second of a panel not answering: it has gone.
                fw_log(1, "oled: the panel stopped answering");
                break;
            }
        } else if (ev.kind == FW_DISPLAY_EV_CONTROL) {
            if (ev.what == FW_DISPLAY_POWER)    oledp::power(&g.panel, ev.value != 0);
            if (ev.what == FW_DISPLAY_CONTRAST) oledp::contrast(&g.panel, (uint8_t)(ev.value < 0 ? 0 : ev.value > 255 ? 255 : ev.value));
            if (ev.what == FW_DISPLAY_INVERT)   oledp::invert(&g.panel, ev.value != 0);
        }
    }
    fw_display_detach();
    oledp::power(&g.panel, false);
    fw_i2c_deinit(g.bus);
    g_running = false;
    return 0;
}

static int start(int kind, int sda, int scl, bool quiet) {
    if (g_running) { fw_printf("oled is running already: 'oled stop' first.\n"); return 1; }
    if (d1_running()) { fw_printf("Phylax D1's GUI is driving the panel; close it first.\n"); return 1; }
    g.sda = sda; g.scl = scl;
    const char *err = bring_up(kind);
    if (err) { fw_printf("oled: %s.\n", err); return 1; }
    g_stop = false;
    g_running = true;
    g_pid = fw_task_spawn("oled", driver_task, nullptr, 3072);
    if (g_pid < 0) { g_running = false; fw_i2c_deinit(g.bus); fw_printf("Could not start the driver's task.\n"); return 1; }
    if (!quiet) {
        fw_printf("oled: %s at 0x%02x on GP%d/GP%d is the display now.\n", g.name, g.addr, sda, scl);
        fw_printf("  A blank panel is right: programs show on it, and 'display console on' shows\n"
                  "  the console. A black panel that stays black after that may be another\n"
                  "  controller: 'oled stop', then 'oled test'.\n");
    }
    return 0;
}

static void stop(void) {
    if (!g_running) return;
    g_stop = true;
    for (int i = 0; i < 100 && g_running; i++) fw_task_sleep_ms(20);
}

// A pattern a person can judge: a frame, a cross, and the controller's name.
static void pattern(int kind) {
    FwFrameBuf fb = { g.frame, W, H };
    fw_fb_fill(&fb, 0);
    fw_fb_rect(&fb, 0, 0, W, H, 1, 0);
    fw_fb_line(&fb, 0, 0, W - 1, H - 1, 1);
    fw_fb_line(&fb, 0, H - 1, W - 1, 0, 1);
    char t[24];
    snprintf(t, sizeof(t), " %s ", oledp::kind_name((oledp::Kind)kind));
    int tw = fw_fb_text_width(t);
    fw_fb_rect(&fb, (W - tw) / 2 - 2, 26, tw + 4, 11, 0, 1);
    fw_fb_text(&fb, t, (W - tw) / 2, 28, 1);
}

static int oled_cmd(int argc, char **argv) {
    int kind, sda, scl;
    settings(&kind, &sda, &scl);
    const char *sub = argc > 1 ? argv[1] : "status";

    if (s_eq(sub, "status")) {
        FwDisplayInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        if (g_running) fw_printf("oled: running, %s at 0x%02x on GP%d/GP%d.\n", g.name, g.addr, g.sda, g.scl);
        else fw_printf("oled: not running. 'oled start' (%s on GP%d/GP%d) makes it the display.\n",
                       oledp::kind_name((oledp::Kind)kind), sda, scl);
        if (!g_running && fw_display_info(&info) == 1) fw_printf("  The display is %s.\n", info.name);
        return 0;
    }
    if (s_eq(sub, "start")) {
        // Either order of words: `oled start sh1106 0 1`, or the key=value form
        // `driver use` passes on (`oled start kind=sh1106 sda=0 scl=1`).
        int a = 2, pos = 0;
        bool bad = false;
        for (; a < argc; a++) {
            const char *w = argv[a];
            const char *eq = strchr(w, '=');
            if (eq) {
                const char *v = eq + 1;
                size_t kl = (size_t)(eq - w);
                if (kl == 4 && !strncmp(w, "kind", 4) && oledp::kind_from_name(v) >= 0) kind = oledp::kind_from_name(v);
                else if (kl == 3 && !strncmp(w, "sda", 3)) sda = to_int(v, -1);
                else if (kl == 3 && !strncmp(w, "scl", 3)) scl = to_int(v, -1);
                else bad = true;
            } else if (pos == 0 && oledp::kind_from_name(w) >= 0) {
                kind = oledp::kind_from_name(w);
                pos = 1;
            } else if (a + 1 < argc && !strchr(argv[a + 1], '=')) {
                sda = to_int(w, -1); scl = to_int(argv[a + 1], -1);
                a++;
                pos = 2;
            } else {
                bad = true;
            }
        }
        if (bad || sda < 0 || scl < 0 || sda > 29 || scl > 29) {
            fw_printf("Usage: oled start [ssd1309|ssd1306|sh1106] [sda scl]\n"
                      "       oled start [kind=ssd1309] [sda=4 scl=5]\n");
            return 1;
        }
        char b[24];
        fw_reg_set("Apps.Oled.Kind", oledp::kind_name((oledp::Kind)kind));
        snprintf(b, sizeof(b), "%d %d", sda, scl);
        fw_reg_set("Apps.Oled.Pins", b);
        fw_reg_save();
        return start(kind, sda, scl, false);
    }
    if (s_eq(sub, "stop")) {
        if (!g_running) { fw_printf("oled is not running.\n"); return 0; }
        stop();
        fw_printf("oled stopped; the panel is off.\n");
        return 0;
    }
    if (s_eq(sub, "test")) {
        if (g_running) { fw_printf("oled is running: 'oled stop' first, so the test has the panel.\n"); return 1; }
        if (d1_running()) { fw_printf("Phylax D1's GUI is driving the panel; close it first.\n"); return 1; }
        g.sda = sda; g.scl = scl;
        const int order[3] = { oledp::KIND_SSD1309, oledp::KIND_SH1106, oledp::KIND_SSD1306 };
        for (int i = 0; i < 3; i++) {
            const char *err = bring_up(order[i]);
            if (err) { fw_printf("oled: %s.\n", err); return 1; }
            pattern(order[i]);
            oledp::push(&g.panel, g.frame, W, PAGES);
            fw_printf("  %d/3  %s: a box with a cross and its name, edge to edge? ", i + 1, oledp::kind_name((oledp::Kind)order[i]));
            fw_printf("(4 seconds)\n");
            for (int t = 0; t < 40 && !fw_task_should_stop(); t++) fw_task_sleep_ms(100);
            oledp::power(&g.panel, false);
            fw_i2c_deinit(g.bus);
        }
        fw_printf("The one that looked right is the panel: 'oled start <that one>'. Black on all three\n"
                  "is wiring, power or the pins (the address answered, so the bus is fine).\n");
        return 0;
    }
    fw_printf("Usage: oled [status] | start [ssd1309|ssd1306|sh1106] [sda scl] | stop | test\n");
    return 1;
}

extern "C" int app_main(int arg) {
    (void)arg;
    rpc_register_command("oled", "the OLED panel as the display (SSD1306, SSD1309, SH1106)", oled_cmd);
    return 0;
}
