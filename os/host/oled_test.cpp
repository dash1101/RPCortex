// The oled display driver's panel code (apps/oled/oledpanel.h) against Phylax D1's
// display.cpp, the one proven on glass: both run over a bus that records every byte,
// and for each controller the start-up sequence, a full frame, a frame with one page
// changed, and the power, contrast and invert commands must be byte for byte the
// same. If either is edited and the other is not, this fails.
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include "../include/rpc_app.h"
#include "fakefw_d1.inc"
#include "../apps/phylaxd1/novacore.cpp"
#include "../apps/phylaxd1/novacanvas.cpp"
#include "../apps/phylaxd1/phylaxboard.cpp"
#include "../apps/phylaxd1/display.cpp"
#include "../apps/oled/oledpanel.h"

static int checks, fails;
static void ck(bool c, const char *what) { checks++; if (!c) { fails++; printf("  FAIL: %s\n", what); } }

static uint8_t g_mine[8192];
static unsigned g_mine_n;
static int rec(void *, const uint8_t *b, unsigned n) {
    for (unsigned i = 0; i < n && g_mine_n < sizeof(g_mine); i++) g_mine[g_mine_n++] = b[i];
    return (int)n;
}
static uint8_t g_d1[8192];

// D1's bytes for one action, without its address probe (0x00 0xe3), which the
// driver does on its own before it begins.
static unsigned d1_capture(void (*act)(void)) {
    g_i2c_log = g_d1; g_i2c_log_n = 0; g_i2c_log_cap = sizeof(g_d1);
    act();
    g_i2c_log = nullptr;
    unsigned n = g_i2c_log_n;
    if (n >= 2 && g_d1[0] == 0x00 && g_d1[1] == 0xe3) { memmove(g_d1, g_d1 + 2, n - 2); n -= 2; }
    return n;
}

static nova::PanelKind g_kind;
static uint8_t g_buf[1024];
static nova::Canvas g_canvas;
static void d1_begin(void) { nova::display().begin_as(g_kind); }
static void d1_show(void) { nova::display().show(g_canvas); }
static void d1_off(void) { nova::display().power(false); }
static void d1_contrast(void) { nova::display().contrast(0x42); }
static void d1_invert(void) { nova::display().invert(true); }

static bool same(unsigned d1n, const char *what) {
    bool ok = d1n == g_mine_n && memcmp(g_d1, g_mine, d1n) == 0;
    if (!ok) printf("    %s: D1 sent %u bytes, the driver %u\n", what, d1n, g_mine_n);
    ck(ok, what);
    return ok;
}

int main(void) {
    struct { nova::PanelKind d1; oledp::Kind mine; const char *name; } kinds[] = {
        { nova::PANEL_SSD1309, oledp::KIND_SSD1309, "ssd1309" },
        { nova::PANEL_SH1106,  oledp::KIND_SH1106,  "sh1106" },
        { nova::PANEL_SSD1306, oledp::KIND_SSD1306, "ssd1306" },
    };
    g_canvas.attach(g_buf, 128, 64);
    static oledp::Panel p;
    for (auto &k : kinds) {
        char what[64];
        g_kind = k.d1;
        p.wr = rec; p.ctx = nullptr;

        unsigned n = d1_capture(d1_begin);
        g_mine_n = 0; oledp::begin(&p, k.mine);
        snprintf(what, sizeof what, "%s: the start-up sequence", k.name); same(n, what);

        // A pattern on every page, then one pixel changed in page 5 only.
        for (int i = 0; i < 1024; i++) g_buf[i] = (uint8_t)(i * 37 + 11);
        n = d1_capture(d1_show);
        g_mine_n = 0; int w1 = oledp::push(&p, g_buf, 128, 8);
        snprintf(what, sizeof what, "%s: a whole frame (8 pages)", k.name); same(n, what);
        ck(w1 == 8, "all eight pages written");
        g_buf[5 * 128 + 70] ^= 0x10;
        n = d1_capture(d1_show);
        g_mine_n = 0; int w2 = oledp::push(&p, g_buf, 128, 8);
        snprintf(what, sizeof what, "%s: a frame with one page changed", k.name); same(n, what);
        ck(w2 == 1, "only the changed page is written");
        n = d1_capture(d1_show);
        g_mine_n = 0; int w3 = oledp::push(&p, g_buf, 128, 8);
        snprintf(what, sizeof what, "%s: the same frame again sends nothing", k.name); same(n, what);
        ck(w3 == 0, "nothing written");

        n = d1_capture(d1_off);       g_mine_n = 0; oledp::power(&p, false);
        snprintf(what, sizeof what, "%s: power off", k.name); same(n, what);
        n = d1_capture(d1_contrast);  g_mine_n = 0; oledp::contrast(&p, 0x42);
        snprintf(what, sizeof what, "%s: contrast", k.name); same(n, what);
        n = d1_capture(d1_invert);    g_mine_n = 0; oledp::invert(&p, true);
        snprintf(what, sizeof what, "%s: invert", k.name); same(n, what);
    }
    // After power off the diff is gone: the next frame repaints all of it.
    p.wr = rec;
    oledp::power(&p, false);
    g_mine_n = 0;
    ck(oledp::push(&p, g_buf, 128, 8) == 8, "after power, a full repaint");

    // A bus that fails: -1, and the next frame repaints everything.
    struct F { static int fail(void *, const uint8_t *, unsigned) { return -1; } };
    p.wr = F::fail;
    g_buf[0] ^= 0xff;                    // something to send
    ck(oledp::push(&p, g_buf, 128, 8) == -1 && !p.have_last, "a failed write: -1, and the diff dropped");
    ck(oledp::kind_from_name("SH1106") == oledp::KIND_SH1106 && oledp::kind_from_name("ssd1309x") == -1 &&
       oledp::kind_from_name("") == -1, "panel names");

    printf("  oled: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
