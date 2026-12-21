// Desc: tunes, a Bluetooth music player for a board with a small screen, an encoder
// and two buttons.
//
// WAV files from /music (flash) or /sd/music, /sd and / (the card), played to a
// Bluetooth speaker or headphones through the firmware's audio calls (fw_bta_*). The
// screen is whatever display driver is attached (`driver use display oled ...`); the
// input is an EC11 encoder with its push switch and two buttons, polled by a task of
// its own. Everything also works from the terminal, with keys or subcommands, so a
// board with nothing wired to it can still play.
//
//   tunes                 the player (screen + encoder + buttons, and keys)
//   tunes list            the tracks it finds
//   tunes play <n|file>   play a track (connects the saved speaker first)
//   tunes stop
//   tunes vol [0-100]
//   tunes speaker [scan | <address> | forget]
//   tunes pins [<A> <B> <push> <back> <play>]
//   tunes status
//
// The music keeps playing after the player is closed: the firmware plays it, and the
// player is only a remote. `tunes stop` stops it.
//
// DEVICE-UNCONFIRMED (2026-12-14): the player's screens and inputs are tested on a
// computer (host/tunes_test.cpp) and against the display hub's stand-in driver on a
// board; no real panel, encoder or speaker has run it yet.
#include "rpc_app.h"
#include "tunes_ui.h"

#include <stdio.h>
#include <string.h>

RPC_APP_VER_FLAGS("tunes", "1.2", RPC_APP_F_ON_DEMAND);

#define KEY_PINS    "Apps.tunes.Pins"
#define KEY_SPEAKER "Apps.tunes.Speaker"
#define KEY_VOLUME  "Apps.tunes.Volume"
// Encoder A, B and push, then the back and play buttons. Clear of the OLED's I2C
// (GP4, GP5) and of the SD card's defaults (CS GP9, SPI0 on GP16, GP18, GP19), so
// the display, the card and the player all work without changing any pins.
#define DEF_PINS    "6 7 8 10 11"

static TunesUi g_ui;                       // 2.6 KB: the track list is most of it

// --- numbers, by hand ---------------------------------------------------------------
//
// A package can call only what the firmware exports, and the number parsers of the C
// library are not among them.

// A decimal number at *s, moving *s past it. False when there is none.
static bool take_int(const char **s, int *out) {
    const char *p = *s;
    while (*p == ' ') p++;
    bool neg = *p == '-';
    if (neg) p++;
    if (*p < '0' || *p > '9') return false;
    long v = 0;
    while (*p >= '0' && *p <= '9' && v < 100000) v = v * 10 + (*p++ - '0');
    *out = neg ? (int)-v : (int)v;
    *s = p;
    return true;
}

// The whole string as one number, or false.
static bool whole_int(const char *s, int *out) {
    return take_int(&s, out) && *s == 0;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = (char)(c | 32);
    return (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
}

// --- the library ------------------------------------------------------------------

static const char *const kDirs[] = { "/music", "/sd/music", "/sd", "/" };

static void scan_library(TunesUi *u) {
    u->ntracks = 0;
    for (unsigned d = 0; d < sizeof(kDirs) / sizeof(kDirs[0]); d++) {
        int n = fw_dir_count(kDirs[d]);
        for (int i = 0; i < n; i++) {
            FwDirEntry e;
            if (fw_dir_entry(kDirs[d], (unsigned)i, &e) != 1 || e.is_dir || !tunes_is_wav(e.name)) continue;
            char path[TUNES_PATH_MAX];
            int w = snprintf(path, sizeof(path), "%s/%s", strcmp(kDirs[d], "/") ? kDirs[d] : "", e.name);
            if (w <= 0 || w >= (int)sizeof(path)) continue;
            if (!tunes_ui_add(u, path)) return;
        }
    }
}

// --- the speaker --------------------------------------------------------------------

static bool parse_addr(const char *s, uint8_t out[6]) {
    for (int i = 0; i < 6; i++) {
        int hi = hex_digit(s[0]), lo = hi >= 0 ? hex_digit(s[1]) : -1;
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)(hi * 16 + lo);
        s += 2;
        if (i < 5) { if (*s != ':' && *s != '-') return false; s++; }
    }
    return *s == 0;
}

static void fmt_addr(const uint8_t a[6], char *out, unsigned cap) {
    snprintf(out, cap, "%02X:%02X:%02X:%02X:%02X:%02X", a[0], a[1], a[2], a[3], a[4], a[5]);
}

static const char *bta_err(int r) {
    switch (r) {
    case FW_BTA_UNAVAILABLE: return "this image has no Bluetooth audio (see 'features')";
    case -2: return "not a playable WAV (16-bit PCM at 44.1 kHz; 'btaudio play' says why)";
    case -3: return "wrong state (no speaker connected?)";
    case -4: return "the radio or the speaker refused";
    default: return "failed";
    }
}

static bool status(FwBtaStatus *st) {
    memset(st, 0, sizeof(*st));
    return fw_bta_status(st, sizeof(*st)) >= 0;
}

// Connected, or connect the saved speaker. A message for the terminal on failure.
static int ensure_speaker(char *why, unsigned cap) {
    FwBtaStatus st;
    if (!status(&st)) { snprintf(why, cap, "%s", bta_err(FW_BTA_UNAVAILABLE)); return FW_BTA_UNAVAILABLE; }
    if (st.state >= 2) return 0;
    char saved[24];
    uint8_t a[6];
    if (!fw_reg_get(KEY_SPEAKER, saved, sizeof(saved)) || !parse_addr(saved, a)) {
        snprintf(why, cap, "no speaker yet: 'tunes speaker scan', then 'tunes speaker <address>'");
        return -3;
    }
    int r = fw_bta_connect(a);
    if (r < 0) { snprintf(why, cap, "could not connect %s: %s", saved, bta_err(r)); return r; }
    int vol = fw_reg_get_int(KEY_VOLUME, -1);
    if (vol >= 0) fw_bta_volume(vol);
    return 0;
}

static int play_track(int t, char *why, unsigned cap) {
    if (t < 0 || t >= g_ui.ntracks) { snprintf(why, cap, "no track %d", t + 1); return -2; }
    int r = ensure_speaker(why, cap);
    if (r < 0) return r;
    FwBtaStatus st;
    if (status(&st) && st.state == 3) fw_bta_pause();
    r = fw_bta_play(g_ui.tracks[t]);
    if (r < 0) { snprintf(why, cap, "%s", bta_err(r)); return r; }
    g_ui.playing = t;
    return 0;
}

static void set_volume_delta(int delta) {
    int v = fw_bta_volume(-1);
    if (v < 0) return;
    v += delta;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    fw_bta_volume(v);
    char s[8];
    snprintf(s, sizeof(s), "%d", v);
    fw_reg_set(KEY_VOLUME, s);
}

// --- the encoder and the buttons ------------------------------------------------------
//
// Polled every 2 ms by a task of its own (the same decoder as Phylax D1's, Buxton's
// full-step table): quadrature is decoded from consecutive samples, so it cannot live
// in a screen loop that sleeps. Buttons are active low with pull-ups, debounced by
// requiring a level to hold for 10 ms.

static const uint8_t kTable[7 * 4] = {
    0x0, 0x2, 0x4, 0x0,
    0x3, 0x0, 0x1, 0x10,
    0x3, 0x2, 0x0, 0x0,
    0x3, 0x2, 0x1, 0x0,
    0x6, 0x0, 0x4, 0x0,
    0x6, 0x5, 0x0, 0x20,
    0x6, 0x5, 0x4, 0x0,
};

#define BTN_PUSH 0
#define BTN_BACK 1
#define BTN_PLAY 2
#define DEBOUNCE_MS 10
#define HOLD_MS     900

struct Input {
    int pin_a, pin_b, pin_btn[3];
    uint8_t state;
    bool down[3], hold_sent[3];
    int raw[3];
    uint32_t raw_since[3], down_at[3];
    volatile bool run;
    volatile unsigned head, tail;
    volatile uint8_t queue[32];
};
static Input g_in;

static void push_ev(int e) {
    unsigned next = (g_in.head + 1) % 32;
    if (next == g_in.tail) return;                 // full: drop the newest
    g_in.queue[g_in.head] = (uint8_t)e;
    g_in.head = next;
}

static int next_ev(void) {
    if (g_in.head == g_in.tail) return TE_NONE;
    int e = g_in.queue[g_in.tail];
    g_in.tail = (g_in.tail + 1) % 32;
    return e;
}

static void poll_button(int i, uint32_t now) {
    int lv = fw_gpio_get((unsigned)g_in.pin_btn[i]);
    if (lv < 0) return;
    if (lv != g_in.raw[i]) { g_in.raw[i] = lv; g_in.raw_since[i] = now; return; }
    if (now - g_in.raw_since[i] < DEBOUNCE_MS) return;
    bool is_down = lv == 0;
    if (is_down && !g_in.down[i]) {
        g_in.down[i] = true; g_in.hold_sent[i] = false; g_in.down_at[i] = now;
        if (i == BTN_PLAY) push_ev(TE_PLAY);      // no hold gesture: act at once
    } else if (!is_down && g_in.down[i]) {
        g_in.down[i] = false;
        if (!g_in.hold_sent[i]) {
            if (i == BTN_PUSH) push_ev(TE_PUSH);
            else if (i == BTN_BACK) push_ev(TE_BACK);
        }
    } else if (is_down && !g_in.hold_sent[i] && now - g_in.down_at[i] >= HOLD_MS) {
        g_in.hold_sent[i] = true;
        if (i == BTN_PUSH) push_ev(TE_PUSH_HOLD);
        else if (i == BTN_BACK) push_ev(TE_QUIT);
    }
}

static int input_task(void *) {
    while (g_in.run && !fw_task_should_stop()) {
        int a = fw_gpio_get((unsigned)g_in.pin_a), b = fw_gpio_get((unsigned)g_in.pin_b);
        if (a >= 0 && b >= 0) {
            uint8_t st = kTable[(g_in.state & 7) * 4 + ((a << 1) | b)];
            g_in.state = st;
            if (st & 0x10) push_ev(TE_CW);
            else if (st & 0x20) push_ev(TE_CCW);
        }
        uint32_t now = fw_millis();
        for (int i = 0; i < 3; i++) poll_button(i, now);
        fw_task_sleep_ms(2);
    }
    return 0;
}

static bool read_pins(int p[5]) {
    char s[40];
    if (!fw_reg_get(KEY_PINS, s, sizeof(s))) snprintf(s, sizeof(s), "%s", DEF_PINS);
    const char *c = s;
    for (int i = 0; i < 5; i++) if (!take_int(&c, &p[i])) return false;
    return true;
}

// Starts the input task; false (and why) when the pins cannot be used.
static bool input_start(char *why, unsigned cap) {
    int p[5];
    if (!read_pins(p)) { snprintf(why, cap, "the pins setting is unreadable: 'tunes pins' resets it"); return false; }
    for (int i = 0; i < 5; i++) {
        if (p[i] < 0 || !fw_gpio_usable((unsigned)p[i])) {
            snprintf(why, cap, "GP%d is not free on this board: 'tunes pins' picks others", p[i]);
            return false;
        }
    }
    memset(&g_in, 0, sizeof(g_in));
    g_in.pin_a = p[0]; g_in.pin_b = p[1];
    for (int i = 0; i < 3; i++) g_in.pin_btn[i] = p[2 + i];
    for (int i = 0; i < 5; i++) { fw_gpio_init((unsigned)p[i], FW_PIN_IN); fw_gpio_pull((unsigned)p[i], FW_PULL_UP); }
    for (int i = 0; i < 3; i++) { g_in.raw[i] = 1; g_in.raw_since[i] = fw_millis(); }
    g_in.run = true;
    if (fw_task_spawn("tunesin", input_task, nullptr, 1536) < 0) {
        g_in.run = false;
        snprintf(why, cap, "could not start the input task");
        return false;
    }
    return true;
}

static void input_stop(void) {
    g_in.run = false;
    fw_task_sleep_ms(10);                          // one more poll, then it ends
}

// Keys at the terminal: the same gestures, for a board with nothing wired.
static int key_event(int k) {
    switch (k) {
    case FW_KEY_RIGHT: case FW_KEY_DOWN: case 'd': case 'j': case '+': return TE_CW;
    case FW_KEY_LEFT:  case FW_KEY_UP:   case 'a': case 'k': case '-': return TE_CCW;
    case '\r': case '\n':                return TE_PUSH;
    case 's':                            return TE_PUSH_HOLD;
    case 'b': case 127: case 8: case FW_KEY_ESC: return TE_BACK;
    case ' ': case 'p':                  return TE_PLAY;
    case 'q':                            return TE_QUIT;
    default:                             return TE_NONE;
    }
}

// --- the player -------------------------------------------------------------------------

static uint8_t g_fbmem[128 * 64 / 8];

// Scanning takes 6 s and connecting up to 10 s, so they run in a task of their own and
// the controls keep working. One job at a time; the loop picks up the result.
struct BtJob {
    volatile int kind;                 // TB_SCAN, TB_CONNECT; 0 when idle
    volatile bool done;
    int rc;
    uint8_t addr[6];
    FwBtaDevice found[TUNES_MAX_SPK];
};
static BtJob g_job;

static void job_body(void) {
    if (g_job.kind == TB_SCAN) g_job.rc = fw_bta_scan(g_job.found, TUNES_MAX_SPK, 6);
    else g_job.rc = fw_bta_connect(g_job.addr);
    g_job.done = true;
}

static int job_task(void *) { job_body(); return 0; }

static void start_job(int kind, int spk) {
    if (g_job.kind) return;
    g_job.kind = kind;
    g_job.done = false;
    if (kind == TB_CONNECT) memcpy(g_job.addr, g_ui.spk[spk].addr, 6);
    tunes_ui_begin(&g_ui, kind, spk, fw_millis());
    // The firmware's Bluetooth calls run on this stack, so it is not a small one.
    if (fw_task_spawn("tunesbt", job_task, nullptr, 4096) < 0) job_body();   // inline, the old way
}

// Applies a finished job. True when there was one.
static bool finish_job(void) {
    if (!g_job.kind || !g_job.done) return false;
    uint32_t now = fw_millis();
    if (g_job.kind == TB_SCAN) {
        tunes_ui_scan_done(&g_ui, g_job.found, g_job.rc,
                           g_job.rc == FW_BTA_UNAVAILABLE ? "No BT audio here" : "Scan failed", now);
    } else {
        bool ok = g_job.rc >= 0;
        if (ok) { char s[24]; fmt_addr(g_job.addr, s, sizeof(s)); fw_reg_set(KEY_SPEAKER, s); }
        tunes_ui_connect_done(&g_ui, ok, now);
    }
    g_job.kind = 0;
    return true;
}

// The player's panel, so a slow step can put a note up before it starts.
static FwFrameBuf *g_fb;

static void show_note_now(const char *text) {
    uint32_t now = fw_millis();
    tunes_ui_note(&g_ui, text, now);
    if (!g_fb) return;
    FwBtaStatus st;
    bool have = status(&st);
    tunes_ui_draw(&g_ui, g_fb, have ? &st : nullptr, now);
    fw_display_show(g_fb);
}

static void run_action(TunesAct a) {
    char why[96];
    uint32_t now = fw_millis();
    switch (a.kind) {
    case TA_PLAY: {
        if (g_job.kind) { tunes_ui_note(&g_ui, "Bluetooth busy", now); break; }
        FwBtaStatus st;
        // Not connected: play connects the saved speaker first, which takes a while.
        if (status(&st) && st.state < 2) show_note_now("Connecting...");
        int r = play_track(a.arg, why, sizeof(why));
        if (r < 0) {
            fw_printf("%s\n", why);
            tunes_ui_note(&g_ui, r == -3 ? "No speaker: pick one" : why, fw_millis());
            if (r == -3) { g_ui.screen = TS_SPK; if (!g_ui.nspk) start_job(TB_SCAN, -1); }
        }
        break;
    }
    case TA_STOP:   fw_bta_pause(); break;
    case TA_VOLUME: set_volume_delta(a.arg); break;
    case TA_SCAN:    start_job(TB_SCAN, -1); break;
    case TA_CONNECT: start_job(TB_CONNECT, a.arg); break;
    default: break;
    }
}

static int player(void) {
    FwDisplayInfo di;
    memset(&di, 0, sizeof(di));
    di.size = sizeof(di);
    bool screen = fw_display_info(&di) == 1 && di.width == 128 && di.height == 64;
    FwFrameBuf fb = { g_fbmem, 128, 64 };

    g_fb = screen ? &fb : nullptr;
    char why[96];
    bool knobs = input_start(why, sizeof(why));
    fw_printf("tunes: %d track%s. %s\n", g_ui.ntracks, g_ui.ntracks == 1 ? "" : "s",
              screen ? "Drawing on the display." : "No 128x64 display attached ('driver use display ...').");
    if (!knobs) fw_printf("No encoder: %s.\n", why);
    fw_printf("Keys: left/right turn, Enter push, s speakers, space play/stop, b back, q quit.\n");

    FwBtaStatus st;
    bool have = status(&st);
    g_ui.last_state = have ? st.state : 0;
    uint32_t last_draw = 0;
    bool dirty = true;
    int shown = -2;
    while (!fw_task_should_stop()) {
        int ev;
        bool quit = false;
        while ((ev = knobs ? next_ev() : TE_NONE) != TE_NONE || (ev = key_event(fw_key_get())) != TE_NONE) {
            TunesAct a = tunes_ui_event(&g_ui, ev, have ? &st : nullptr);
            if (a.kind == TA_QUIT) { quit = true; break; }
            run_action(a);
            have = status(&st);
            dirty = true;
        }
        if (quit) break;
        if (finish_job()) dirty = true;
        have = status(&st);
        run_action(tunes_ui_tick(&g_ui, have ? &st : nullptr, fw_millis()));
        uint32_t now = fw_millis();
        // Redrawn on input at once, and twice a second for the clock.
        if (screen && (dirty || now - last_draw >= 500)) {
            tunes_ui_draw(&g_ui, &fb, have ? &st : nullptr, now);
            if (fw_display_show(&fb) == -2) { screen = false; g_fb = nullptr; fw_printf("Another program has the display.\n"); }
            last_draw = now;
            dirty = false;
        }
        // Without a screen, a line at the terminal when the track changes.
        int now_track = have && st.state == 3 ? g_ui.playing : -1;
        if (!screen && now_track != shown) {
            if (now_track >= 0) { char t[44]; tunes_title(g_ui.tracks[now_track], t, sizeof(t)); fw_printf("> %s\n", t); }
            else if (shown >= 0) fw_printf("stopped\n");
            shown = now_track;
        }
        fw_task_sleep_ms(20);
    }
    // The job's task runs this package's code: it has to end before the command does.
    if (g_job.kind) {
        if (screen) {
            fw_fb_fill(&fb, 0);
            fw_fb_text(&fb, "Finishing...", 2, 3 * 8, 1);
            fw_display_show(&fb);
        }
        while (!g_job.done) fw_task_sleep_ms(50);
        finish_job();
    }
    if (knobs) input_stop();
    if (screen) fw_display_release();
    g_fb = nullptr;
    return 0;
}

// --- the command ------------------------------------------------------------------------

static void usage(void) {
    fw_printf("tunes                    the player (display, encoder and buttons, or keys)\n"
              "tunes list               the tracks (.wav in /music, /sd/music, /sd, /)\n"
              "tunes play <n|file>      play one\n"
              "tunes stop\n"
              "tunes vol [0-100]\n"
              "tunes speaker [scan | <address> | forget]\n"
              "tunes pins [<A> <B> <push> <back> <play>]   (now: encoder A B push, button 1, 2)\n"
              "tunes status\n");
}

static int print_status(void) {
    FwBtaStatus st;
    if (!status(&st)) { fw_printf("%s.\n", bta_err(FW_BTA_UNAVAILABLE)); return 1; }
    char saved[24] = "none", a[12], b[12];
    fw_reg_get(KEY_SPEAKER, saved, sizeof(saved));
    tunes_clock(st.position_ms, a, sizeof(a));
    tunes_clock(st.length_ms, b, sizeof(b));
    fw_printf("State    %s\nSpeaker  %s (saved: %s)\nTrack    %s  %s / %s\nVolume   %u\n",
              st.state == 3 ? "playing" : st.state == 2 ? "connected" : "no speaker",
              st.state >= 2 ? st.peer : "-", saved, st.track[0] ? st.track : "-", a, b,
              (unsigned)st.volume);
    if (st.underruns) fw_printf("Gaps     %u (the file was read too slowly)\n", (unsigned)st.underruns);
    return 0;
}

static int speaker_cmd(int argc, char **argv) {
    if (argc < 3) return print_status();
    if (!strcmp(argv[2], "forget")) { fw_reg_set(KEY_SPEAKER, ""); fw_bta_disconnect(); fw_printf("Forgotten.\n"); return 0; }
    if (!strcmp(argv[2], "scan")) {
        fw_printf("Scanning for 6 seconds...\n");
        FwBtaDevice d[TUNES_MAX_SPK];
        int n = fw_bta_scan(d, TUNES_MAX_SPK, 6);
        if (n < 0) { fw_printf("%s.\n", bta_err(n)); return 1; }
        for (int i = 0; i < n; i++) {
            char s[24];
            fmt_addr(d[i].addr, s, sizeof(s));
            fw_printf("  %s  %4d dBm  %s\n", s, (int)d[i].rssi, d[i].name);
        }
        fw_printf(n ? "Connect one with 'tunes speaker <address>'.\n" : "Nothing found. Is the speaker in pairing mode?\n");
        return 0;
    }
    uint8_t a[6];
    if (!parse_addr(argv[2], a)) { fw_printf("Not an address: %s (AA:BB:CC:DD:EE:FF).\n", argv[2]); return 1; }
    fw_printf("Connecting...\n");
    int r = fw_bta_connect(a);
    if (r < 0) { fw_printf("Could not connect: %s.\n", bta_err(r)); return 1; }
    char s[24];
    fmt_addr(a, s, sizeof(s));
    fw_reg_set(KEY_SPEAKER, s);
    fw_printf("Connected to %s; tunes will use it from now on.\n", s);
    return 0;
}

static int tunes_cmd(int argc, char **argv) {
    tunes_ui_init(&g_ui);
    const char *sub = argc > 1 ? argv[1] : "";
    if (!strcmp(sub, "-h") || !strcmp(sub, "help") || !strcmp(sub, "--help")) { usage(); return 0; }
    if (!strcmp(sub, "pins")) {
        if (argc == 2) {
            int p[5];
            if (!read_pins(p)) { fw_reg_set(KEY_PINS, DEF_PINS); read_pins(p); }
            fw_printf("Encoder A GP%d, B GP%d, push GP%d; button 1 (back) GP%d, button 2 (play) GP%d.\n",
                      p[0], p[1], p[2], p[3], p[4]);
            return 0;
        }
        if (argc != 7) { usage(); return 1; }
        char s[40];
        snprintf(s, sizeof(s), "%s %s %s %s %s", argv[2], argv[3], argv[4], argv[5], argv[6]);
        int p[5];
        for (int i = 0; i < 5; i++) if (!whole_int(argv[2 + i], &p[i])) { usage(); return 1; }
        for (int i = 0; i < 5; i++)
            if (p[i] < 0 || !fw_gpio_usable((unsigned)p[i])) { fw_printf("GP%d is not free on this board.\n", p[i]); return 1; }
        fw_reg_set(KEY_PINS, s);
        fw_printf("Saved.\n");
        return 0;
    }
    if (!strcmp(sub, "status")) return print_status();
    if (!strcmp(sub, "speaker")) return speaker_cmd(argc, argv);
    if (!strcmp(sub, "stop") || !strcmp(sub, "pause")) {
        int r = fw_bta_pause();
        if (r < 0 && r != -3) { fw_printf("%s.\n", bta_err(r)); return 1; }
        return 0;
    }
    if (!strcmp(sub, "vol") || !strcmp(sub, "volume")) {
        if (argc < 3) { int v = fw_bta_volume(-1); if (v < 0) { fw_printf("%s.\n", bta_err(v)); return 1; } fw_printf("%d\n", v); return 0; }
        int v = -1;
        if (!whole_int(argv[2], &v) || v < 0 || v > 100) { usage(); return 1; }
        int r = fw_bta_volume(v);
        if (r < 0) { fw_printf("%s.\n", bta_err(r)); return 1; }
        fw_reg_set(KEY_VOLUME, argv[2]);
        return 0;
    }

    scan_library(&g_ui);
    if (!strcmp(sub, "list")) {
        for (int i = 0; i < g_ui.ntracks; i++) fw_printf("%3d  %s\n", i + 1, g_ui.tracks[i]);
        if (!g_ui.ntracks) fw_printf("No .wav files in /music, /sd/music, /sd or /. 16-bit PCM WAV only.\n");
        return 0;
    }
    if (!strcmp(sub, "play")) {
        if (argc < 3) { usage(); return 1; }
        int t = -1, n = 0;
        if (whole_int(argv[2], &n)) t = n - 1;
        else {
            for (int i = 0; i < g_ui.ntracks; i++) if (!strcmp(g_ui.tracks[i], argv[2])) t = i;
            if (t < 0 && tunes_ui_add(&g_ui, argv[2])) t = g_ui.ntracks - 1;   // any path
        }
        char why[96];
        if (play_track(t, why, sizeof(why)) < 0) { fw_printf("%s.\n", why); return 1; }
        char title[44];
        tunes_title(g_ui.tracks[t], title, sizeof(title));
        fw_printf("Playing %s.\n", title);
        return 0;
    }
    if (*sub) { usage(); return 1; }
    return player();
}

extern "C" int app_main(int arg) {
    (void)arg;
    rpc_register_command("tunes", "music to a Bluetooth speaker, with a screen and a knob", tunes_cmd);
    return 0;
}
