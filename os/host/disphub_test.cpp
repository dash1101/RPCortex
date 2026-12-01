// core/disphub.cpp, the display hub behind fw_display_* (PACKAGES.md "The display"):
// drivers attaching and dying, programs claiming and losing the display, frames and
// controls in the order a driver sees them, and the console mirror's text and pixels.
#include "../core/disphub.h"
#include "../core/framebuf.h"
#include <stdio.h>
#include <string.h>

static int checks, fails;
static void ck(bool c, const char *what) { checks++; if (!c) { fails++; printf("  FAIL: %s\n", what); } }

static bool g_alive[64];
static bool alive(int pid) { return pid > 0 && pid < 64 && g_alive[pid]; }

int main(void) {
    static DispHub d;
    dh_init(&d);
    for (int i = 0; i < 64; i++) g_alive[i] = true;
    uint8_t a[1024], b[1024], out[1024];
    memset(a, 0xaa, sizeof a); memset(b, 0x55, sizeof b);
    int what = 0, value = 0;

    // --- no driver
    ck(dh_show(&d, 10, a, 128, 64, alive) == 0, "no driver: show says none");
    ck(dh_control(&d, 1, 1, alive) == 0, "no driver: control says none");
    ck(!dh_has_driver(&d, alive), "none attached");

    // --- attaching
    ck(dh_attach(&d, 5, 256, 64, DH_MONO_VLSB, "big", alive) == -1, "wider than 128: refused");
    ck(dh_attach(&d, 5, 128, 64, 7, "colour", alive) == -1, "an unknown format: refused");
    ck(dh_attach(&d, 5, 128, 64, DH_MONO_VLSB, "oled ssd1309", alive) == 1, "a 128x64 driver attaches");
    ck(!strcmp(d.name, "oled ssd1309"), "its name");
    ck(dh_attach(&d, 6, 128, 64, DH_MONO_VLSB, "other", alive) == 0, "a second driver is refused while the first lives");
    ck(dh_take(&d, 6, out, &what, &value) == -1, "a task that is not the driver cannot take frames");

    // --- programs
    ck(dh_show(&d, 10, a, 128, 32, alive) == -1, "the wrong size: refused");
    ck(dh_show(&d, 10, a, 128, 64, alive) == 1, "program 10 shows a frame, and has the display");
    ck(dh_show(&d, 11, b, 128, 64, alive) == -2, "program 11 is refused while 10 holds it");
    ck(dh_show(&d, 10, b, 128, 64, alive) == 1, "10 shows again");
    ck(dh_take(&d, 5, out, &what, &value) == 1 && out[0] == 0x55 && out[1023] == 0x55, "the driver gets the newest frame only");
    ck(dh_take(&d, 5, out, &what, &value) == 0, "and then nothing");
    g_alive[10] = false;
    ck(dh_show(&d, 11, a, 128, 64, alive) == 1, "10's task ended: 11 may show");
    dh_release(&d, 11);
    ck(d.holder == 0, "released");

    // --- controls before frames, and a full queue
    ck(dh_show(&d, 12, a, 128, 64, alive) == 1, "a frame waits");
    dh_control(&d, 1, 0, alive);
    ck(dh_take(&d, 5, out, &what, &value) == 2 && what == 1 && value == 0, "the control goes first");
    ck(dh_take(&d, 5, out, &what, &value) == 1, "then the frame");
    for (int i = 0; i < DH_CTL_MAX + 3; i++) dh_control(&d, 2, i, alive);
    int first = -1, n = 0;
    while (dh_take(&d, 5, out, &what, &value) == 2) { if (first < 0) first = value; n++; }
    ck(n == DH_CTL_MAX && first == 3, "a full control queue keeps the newest eight");
    dh_release(&d, 12);

    // --- the driver dying
    g_alive[5] = false;
    ck(!dh_has_driver(&d, alive), "the driver's task ended: no display");
    ck(dh_show(&d, 13, a, 128, 64, alive) == 0, "show says none");
    ck(dh_attach(&d, 6, 128, 64, DH_MONO_VLSB, "oled sh1106", alive) == 1, "another driver may attach now");
    dh_detach(&d, 99);
    ck(d.driver == 6, "only the driver detaches itself");
    dh_detach(&d, 6);
    ck(d.driver == 0, "detached");

    // --- the console's text
    dh_init(&d);
    dh_console_put(&d, "\x1b[1;32mok\x1b[0m done\n", 20);
    ck(!strcmp(d.lines[0], "ok done") && d.row == 1, "colours dropped, the line kept");
    dh_console_put(&d, "progress 10%\rprogress 99%\n", 26);
    ck(!strcmp(d.lines[1], "progress 99%"), "a carriage return overwrites");
    dh_console_put(&d, "abc\b\bX\n", 7);
    ck(!strcmp(d.lines[2], "aX"), "backspace");
    dh_console_put(&d, "0123456789012345678901234\n", 26);
    ck(!strcmp(d.lines[3], "012345678901234567890") && !strcmp(d.lines[4], "1234"), "a long line wraps at 21");
    for (int i = 0; i < 12; i++) { char l[16]; int k = snprintf(l, sizeof l, "line %d\n", i); dh_console_put(&d, l, (uint32_t)k); }
    ck(!strcmp(d.lines[DH_ROWS - 2], "line 11") && !strcmp(d.lines[0], "line 5"), "scrolls, the newest at the bottom");
    dh_console_put(&d, "caf\xc3\xa9", 5);
    ck(!strcmp(d.lines[d.row], "caf??"), "non-ASCII shows as ?");

    // --- the mirror on the panel
    dh_init(&d);
    for (int i = 0; i < 64; i++) g_alive[i] = true;
    dh_attach(&d, 5, 128, 64, DH_MONO_VLSB, "oled", alive);
    dh_console_put(&d, "hello\nworld\n", 12);
    ck(!dh_mirror_tick(&d, alive), "mirror off: nothing drawn");
    d.mirror = true;
    ck(dh_mirror_tick(&d, alive), "mirror on: a frame");
    ck(dh_take(&d, 5, out, &what, &value) == 1, "the driver gets it");
    static uint8_t want[1024];
    FrameBuf fb = { want, 128, 64 };
    fb_fill(&fb, 0);
    fb_text(&fb, "hello", 0, 40, 1); fb_text(&fb, "world", 0, 48, 1); fb_text(&fb, "", 0, 56, 1);
    ck(!memcmp(out, want, sizeof want), "the last lines, at the bottom of the panel, pixel for pixel");
    ck(!dh_mirror_tick(&d, alive), "nothing new: no frame");
    dh_show(&d, 20, a, 128, 64, alive);
    dh_console_put(&d, "more\n", 5);
    ck(!dh_mirror_tick(&d, alive), "a program holds the display: the mirror waits");
    g_alive[20] = false;
    ck(dh_mirror_tick(&d, alive), "its task ended: the mirror comes back");

    printf("  disphub: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
