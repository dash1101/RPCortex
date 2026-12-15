// tunes' screens on the computer: every input on every screen, the end of a track
// starting the next, and the frames drawn for a 128x64 panel.
#include "../core/framebuf.h"
#include "../apps/tunes/tunes_ui.cpp"
#include <stdio.h>
#include <string.h>

// The package draws through the ABI; here the calls go straight to the firmware's code.
extern "C" {
void fw_fb_fill(FwFrameBuf *f, int c) { fb_fill((FrameBuf *)f, c); }
void fw_fb_rect(FwFrameBuf *f, int x, int y, int w, int h, int c, int fill) { fb_rect((FrameBuf *)f, x, y, w, h, c, fill); }
void fw_fb_text(FwFrameBuf *f, const char *s, int x, int y, int c) { fb_text((FrameBuf *)f, s, x, y, c); }
int  fw_fb_text_width(const char *s) { return fb_text_width(s); }
}

static int checks, fails;
static void ck(bool c, const char *what) { checks++; if (!c) { fails++; printf("  FAIL: %s\n", what); } }

static uint8_t mem[128 * 64 / 8];
static FwFrameBuf fb = { mem, 128, 64 };

static int lit(int x, int y, int w, int h) {
    int n = 0;
    for (int j = y; j < y + h; j++) for (int i = x; i < x + w; i++) n += fb_get((FrameBuf *)&fb, i, j);
    return n;
}

static FwBtaStatus state(uint8_t s, uint32_t pos = 0, uint32_t len = 0, uint8_t vol = 50) {
    FwBtaStatus st;
    memset(&st, 0, sizeof(st));
    st.state = s; st.position_ms = pos; st.length_ms = len; st.volume = vol;
    return st;
}

int main() {
    // --- the small helpers
    ck(tunes_is_wav("a.wav") && tunes_is_wav("B.WAV") && !tunes_is_wav("a.mp3") && !tunes_is_wav(".wav"),
       "a .wav is a .wav in any case, and a bare '.wav' is not a track");
    char t[40];
    tunes_title("/sd/music/Blue Sky.wav", t, sizeof(t));
    ck(!strcmp(t, "Blue Sky"), "the title is the name without its folder or .wav");
    tunes_title("/music/abcdefghij.wav", t, 5);
    ck(!strcmp(t, "abcd"), "and is cut to the room it has");
    tunes_clock(65000, t, sizeof(t));
    ck(!strcmp(t, "1:05"), "65 s reads 1:05");
    tunes_clock(3723000, t, sizeof(t));
    ck(!strcmp(t, "1:02:03"), "an hour and more has its hours");

    TunesUi u;
    tunes_ui_init(&u);
    ck(u.playing == -1 && u.screen == TS_LIB && u.sel == 0, "it starts on the library, nothing playing");
    char p[80];
    for (int i = 0; i < 10; i++) { snprintf(p, sizeof(p), "/music/track %d.wav", i + 1); ck(tunes_ui_add(&u, p), "a track goes in"); }
    memset(p, 'x', 70); p[70] = 0;
    ck(!tunes_ui_add(&u, p), "a path longer than the list keeps is refused, not cut");

    FwBtaStatus idle = state(2);
    // --- the library
    TunesAct a = tunes_ui_event(&u, TE_CCW, &idle);
    ck(a.kind == TA_NONE && u.sel == 0, "turning left at the top stays at the top");
    for (int i = 0; i < 8; i++) tunes_ui_event(&u, TE_CW, &idle);
    ck(u.sel == 8 && u.top == 3, "eight detents down: row 8, and the list scrolled to keep it shown");
    for (int i = 0; i < 20; i++) tunes_ui_event(&u, TE_CW, &idle);
    ck(u.sel == 10, "and it stops at the last track");
    a = tunes_ui_event(&u, TE_PUSH, &idle);
    ck(a.kind == TA_PLAY && a.arg == 9 && u.screen == TS_NOW, "push plays the selected track and shows it");
    u.playing = 9;                         // what the glue does when the play worked

    // --- the playing screen
    a = tunes_ui_event(&u, TE_CW, &idle);
    ck(a.kind == TA_VOLUME && a.arg == 5, "turning right there is volume up");
    a = tunes_ui_event(&u, TE_CCW, &idle);
    ck(a.kind == TA_VOLUME && a.arg == -5, "and left, down");
    FwBtaStatus playing = state(3, 61000, 200000, 70);
    a = tunes_ui_event(&u, TE_PLAY, &playing);
    ck(a.kind == TA_STOP && u.stopped_by_hand, "the play button stops what plays");
    a = tunes_ui_event(&u, TE_PLAY, &idle);
    ck(a.kind == TA_PLAY && a.arg == 9, "and starts the same track again");
    a = tunes_ui_event(&u, TE_BACK, &idle);
    ck(u.screen == TS_LIB && u.sel == 10, "back returns to the library, on the track playing");
    a = tunes_ui_event(&u, TE_BACK, &idle);
    ck(u.screen == TS_NOW, "back in the library goes to what is playing");
    tunes_ui_event(&u, TE_PUSH, &idle);

    // --- the end of a track
    u.playing = 3;
    u.last_state = 0;
    tunes_ui_tick(&u, &playing, 0);
    a = tunes_ui_tick(&u, &idle, 10);
    ck(a.kind == TA_PLAY && a.arg == 4, "a track that ends on its own starts the next");
    u.playing = 4;
    tunes_ui_tick(&u, &playing, 20);
    tunes_ui_event(&u, TE_PLAY, &playing);
    a = tunes_ui_tick(&u, &idle, 30);
    ck(a.kind == TA_NONE, "one stopped with the button does not");
    u.playing = 9;
    tunes_ui_tick(&u, &playing, 40);
    a = tunes_ui_tick(&u, &idle, 50);
    ck(a.kind == TA_NONE, "and the last track ending stops the music");
    a = tunes_ui_tick(&u, nullptr, 60);
    ck(a.kind == TA_NONE, "no Bluetooth audio at all: nothing to do");

    // --- speakers
    u.screen = TS_LIB; u.sel = 1;
    tunes_ui_event(&u, TE_CCW, &idle);
    a = tunes_ui_event(&u, TE_PUSH, &idle);
    ck(a.kind == TA_SCAN && u.screen == TS_SPK, "[Speakers] with none known scans");
    a = tunes_ui_event(&u, TE_PUSH, &idle);
    ck(a.kind == TA_SCAN, "push with nothing found scans again");
    FwBtaDevice two[2];
    memset(two, 0, sizeof(two));
    strcpy(two[0].name, "Kitchen");
    two[1].addr[0] = 0xAA;
    tunes_ui_begin(&u, TB_SCAN, -1, 0);
    ck(tunes_ui_event(&u, TE_PUSH, &idle).kind == TA_NONE, "push while scanning starts nothing more");
    ck(tunes_ui_event(&u, TE_PUSH_HOLD, &idle).kind == TA_NONE, "nor does holding it");
    tunes_ui_event(&u, TE_BACK, &idle);
    ck(u.screen == TS_LIB, "back leaves while a scan runs");
    ck(tunes_ui_event(&u, TE_CW, &idle).kind == TA_NONE && u.sel == 1, "and the library works meanwhile");
    tunes_ui_event(&u, TE_CCW, &idle);
    ck(tunes_ui_event(&u, TE_PUSH, &idle).kind == TA_NONE && u.screen == TS_SPK, "[Speakers] during a scan: no second scan");
    tunes_ui_scan_done(&u, two, 2, nullptr, 0);
    ck(u.busy == TB_NONE && u.nspk == 2 && u.spk_sel == 1, "a scan's results select the first speaker");
    tunes_ui_event(&u, TE_CW, &idle);
    tunes_ui_event(&u, TE_CW, &idle);
    ck(u.spk_sel == 2, "turning stops at the last speaker");
    a = tunes_ui_event(&u, TE_PUSH, &idle);
    ck(a.kind == TA_CONNECT && a.arg == 1, "push connects the one selected");
    a = tunes_ui_event(&u, TE_PLAY, &idle);
    ck(a.kind == TA_CONNECT && a.arg == 1, "so does play, on this screen");
    tunes_ui_begin(&u, TB_CONNECT, a.arg, 0);
    ck(!strcmp(u.busy_name, "AA:00:00:00:00:00"), "an unnamed speaker is shown by its address");
    tunes_ui_connect_done(&u, false, 0);
    ck(u.busy == TB_NONE && u.screen == TS_SPK && !strcmp(u.note, "Could not connect"), "a failed connect stays, and says so");
    tunes_ui_event(&u, TE_CCW, &idle);
    tunes_ui_event(&u, TE_CCW, &idle);
    tunes_ui_event(&u, TE_CCW, &idle);
    ck(u.spk_sel == 0, "turning back reaches \"Scan again\"");
    ck(tunes_ui_event(&u, TE_PUSH, &idle).kind == TA_SCAN, "and pushing it scans again");
    ck(tunes_ui_event(&u, TE_PUSH_HOLD, &idle).kind == TA_SCAN, "holding the push on this screen scans again too");
    tunes_ui_scan_done(&u, two, -1, "Scan failed", 0);
    ck(u.nspk == 2 && !strcmp(u.note, "Scan failed"), "a failed scan keeps the old list");
    tunes_ui_begin(&u, TB_CONNECT, 0, 0);
    ck(!strcmp(u.busy_name, "Kitchen"), "a named speaker is shown by name");
    tunes_ui_connect_done(&u, true, 0);
    ck(u.screen == TS_LIB && !strcmp(u.note, "Connected, saved"), "a connect goes back to the library");
    tunes_ui_event(&u, TE_PUSH_HOLD, &idle);
    tunes_ui_event(&u, TE_BACK, &idle);
    ck(u.screen == TS_LIB, "back leaves the speakers");
    a = tunes_ui_event(&u, TE_PUSH_HOLD, &idle);
    ck(u.screen == TS_SPK && a.kind == TA_NONE, "holding the push opens the speakers, no scan when some are known");
    ck(tunes_ui_event(&u, TE_QUIT, &idle).kind == TA_QUIT, "quit quits from anywhere");

    // --- drawing
    u.screen = TS_LIB; u.sel = 0; u.top = 0;
    tunes_ui_draw(&u, &fb, &idle, 0);
    ck(lit(0, 0, 128, 8) > 600, "the title bar is drawn inverted");
    ck(lit(0, 8, 128, 8) > 500, "the selected row is inverted");
    ck(lit(0, 16, 128, 8) > 10 && lit(0, 16, 128, 8) < 300, "the next row is text on black");
    u.sel = 3;
    tunes_ui_draw(&u, &fb, &idle, 0);
    ck(lit(0, 8, 128, 8) < 300 && lit(0, 32, 128, 8) > 500, "the highlight follows the selection");

    u.screen = TS_NOW; u.playing = 2;
    FwBtaStatus half = state(3, 100000, 200000, 0);
    tunes_ui_draw(&u, &fb, &half, 0);
    int left = lit(2, 32, 60, 4), right = lit(66, 32, 60, 4);
    ck(left > 200 && right == 0, "the progress bar is half full at half way");
    ck(lit(23, 50, 50, 4) == 0, "volume 0 leaves its bar empty");
    FwBtaStatus loud = state(3, 0, 0, 100);
    tunes_ui_draw(&u, &fb, &loud, 0);
    ck(lit(23, 50, 50, 4) > 150, "volume 100 fills it");
    ck(lit(2, 32, 120, 4) == 0, "a track of unknown length shows no progress, not a full bar");

    tunes_ui_note(&u, "Connected, saved", 1000);
    tunes_ui_draw(&u, &fb, &loud, 1500);
    int with_note = lit(0, 56, 128, 8);
    tunes_ui_draw(&u, &fb, &loud, 4500);
    ck(with_note > 0 && lit(0, 56, 128, 8) != with_note, "a note shows on the bottom row, then goes");

    u.screen = TS_SPK; u.nspk = 0;
    tunes_ui_draw(&u, &fb, nullptr, 0);
    ck(lit(0, 16, 128, 16) > 50, "no speakers: it says to push to scan");
    u.nspk = 2; u.spk_sel = 0;
    tunes_ui_draw(&u, &fb, nullptr, 0);
    ck(lit(0, 8, 128, 8) > 500 && lit(0, 16, 128, 8) < 300, "\"Scan again\" is the first row, selectable");
    tunes_ui_begin(&u, TB_SCAN, -1, 0);
    tunes_ui_draw(&u, &fb, nullptr, 2000);
    int scan2 = lit(0, 16, 128, 8);
    tunes_ui_draw(&u, &fb, nullptr, 5000);
    ck(lit(0, 8, 128, 8) == 0 && scan2 > 0 && lit(0, 16, 128, 8) != scan2, "scanning shows a counting line, no list");
    ck(lit(0, 48, 128, 8) > 20, "and how to leave");
    tunes_ui_scan_done(&u, two, 0, nullptr, 0);

    TunesUi empty;
    tunes_ui_init(&empty);
    tunes_ui_draw(&empty, &fb, nullptr, 0);
    ck(lit(0, 16, 128, 8) > 20, "an empty library says where it looks");
    a = tunes_ui_event(&empty, TE_PLAY, nullptr);
    ck(a.kind == TA_NONE, "play with no tracks does nothing");

    printf("  tunes: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
