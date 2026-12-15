// Desc: tunes' screens. See tunes_ui.h.
//
// Three screens on a 128x64 panel, eight text rows of 21 characters:
//   library   "Speakers" then the tracks; turn to move, push to play
//   playing   the track, its progress and the volume; turn for volume
//   speakers  "Scan again", then a scan's results; push to connect (and remember it)
// Button 2 plays and stops on every screen; button 1 goes back, and held, quits.
#include "tunes_ui.h"

#include <string.h>
#include <stdio.h>

#define ROW_H    8
#define LIST_ROWS 6              // rows 1 to 6; row 0 is the title, row 7 the note

static void copy(char *dst, unsigned cap, const char *src) {
    unsigned n = 0;
    while (src[n] && n + 1 < cap) { dst[n] = src[n]; n++; }
    dst[n] = 0;
}

void tunes_ui_init(TunesUi *u) {
    memset(u, 0, sizeof(*u));
    u->playing = -1;
    u->screen = TS_LIB;
}

bool tunes_ui_add(TunesUi *u, const char *path) {
    if (u->ntracks >= TUNES_MAX_TRACKS || strlen(path) >= TUNES_PATH_MAX) return false;
    copy(u->tracks[u->ntracks++], TUNES_PATH_MAX, path);
    return true;
}

void tunes_ui_note(TunesUi *u, const char *text, uint32_t now_ms) {
    copy(u->note, sizeof(u->note), text);
    u->note_until = now_ms + 3000;
}

bool tunes_is_wav(const char *name) {
    unsigned n = (unsigned)strlen(name);
    if (n < 5) return false;
    const char *e = name + n - 4;
    return e[0] == '.' && (e[1] | 32) == 'w' && (e[2] | 32) == 'a' && (e[3] | 32) == 'v';
}

void tunes_title(const char *path, char *out, unsigned cap) {
    // The last '/', by hand: a package has strchr but not strrchr.
    const char *b = path;
    for (const char *c = path; *c; c++) if (*c == '/') b = c + 1;
    unsigned n = (unsigned)strlen(b);
    if (tunes_is_wav(b)) n -= 4;
    if (n >= cap) n = cap - 1;
    memcpy(out, b, n);
    out[n] = 0;
}

void tunes_clock(uint32_t ms, char *out, unsigned cap) {
    uint32_t s = ms / 1000;
    if (s >= 3600) snprintf(out, cap, "%u:%02u:%02u", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
    else           snprintf(out, cap, "%u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
}

static TunesAct act(int kind, int arg) { TunesAct a; a.kind = kind; a.arg = arg; return a; }

static bool is_playing(const FwBtaStatus *st) { return st && st->state == 3; }

// Play/stop, the same on every screen. Stop when something plays; otherwise play the
// library's selection, or the track last played.
static TunesAct play_toggle(TunesUi *u, const FwBtaStatus *st) {
    if (is_playing(st)) { u->stopped_by_hand = true; return act(TA_STOP, 0); }
    int t = (u->screen == TS_LIB && u->sel >= 1) ? u->sel - 1 : u->playing;
    if (t < 0 && u->ntracks) t = 0;
    if (t < 0) return act(TA_NONE, 0);
    return act(TA_PLAY, t);
}

static void keep_visible(TunesUi *u) {
    if (u->sel < u->top) u->top = u->sel;
    if (u->sel >= u->top + LIST_ROWS) u->top = u->sel - LIST_ROWS + 1;
}

TunesAct tunes_ui_event(TunesUi *u, int ev, const FwBtaStatus *st) {
    if (ev == TE_QUIT) return act(TA_QUIT, 0);
    // On the speakers screen, play is the natural button to press on a speaker: it
    // does what the push does there (with nothing playing).
    if (ev == TE_PLAY && u->screen == TS_SPK && !is_playing(st)) ev = TE_PUSH;
    if (ev == TE_PLAY) return play_toggle(u, st);
    if (ev == TE_PUSH_HOLD) {
        // Held on the speakers screen it scans again; elsewhere it opens that screen.
        bool again = u->screen == TS_SPK;
        u->screen = TS_SPK;
        return (u->busy || (u->nspk && !again)) ? act(TA_NONE, 0) : act(TA_SCAN, 0);
    }
    switch (u->screen) {
    case TS_LIB:
        if (ev == TE_CW && u->sel < u->ntracks) { u->sel++; keep_visible(u); }
        else if (ev == TE_CCW && u->sel > 0)     { u->sel--; keep_visible(u); }
        else if (ev == TE_PUSH) {
            if (u->sel == 0) {
                u->screen = TS_SPK;
                return (u->nspk || u->busy) ? act(TA_NONE, 0) : act(TA_SCAN, 0);
            }
            u->screen = TS_NOW;
            return act(TA_PLAY, u->sel - 1);
        } else if (ev == TE_BACK && u->playing >= 0) u->screen = TS_NOW;
        break;
    case TS_NOW:
        if (ev == TE_CW)  return act(TA_VOLUME, 5);
        if (ev == TE_CCW) return act(TA_VOLUME, -5);
        if (ev == TE_PUSH || ev == TE_BACK) {
            u->screen = TS_LIB;
            if (u->playing >= 0) { u->sel = u->playing + 1; keep_visible(u); }
        }
        break;
    case TS_SPK:
        // Row 0 is "Scan again", then the speakers found. Back always leaves, even while
        // a scan or a connect runs; it finishes in the background.
        if (ev == TE_BACK) { u->screen = TS_LIB; break; }
        if (u->busy) break;
        if (ev == TE_CW && u->spk_sel < u->nspk) u->spk_sel++;
        else if (ev == TE_CCW && u->spk_sel > 0) u->spk_sel--;
        else if (ev == TE_PUSH) {
            if (u->spk_sel == 0 || !u->nspk) return act(TA_SCAN, 0);
            return act(TA_CONNECT, u->spk_sel - 1);
        }
        break;
    }
    return act(TA_NONE, 0);
}

TunesAct tunes_ui_tick(TunesUi *u, const FwBtaStatus *st, uint32_t now_ms) {
    (void)now_ms;
    if (!st) return act(TA_NONE, 0);
    uint8_t was = u->last_state;
    u->last_state = st->state;
    if (st->state == 3) u->stopped_by_hand = false;
    // Playing, then connected and not playing, and nobody pressed stop: the track ended.
    if (was == 3 && st->state == 2 && !u->stopped_by_hand && u->playing >= 0) {
        if (u->playing + 1 < u->ntracks) return act(TA_PLAY, u->playing + 1);
    }
    return act(TA_NONE, 0);
}

void tunes_ui_begin(TunesUi *u, int busy, int spk, uint32_t now_ms) {
    u->busy = busy;
    u->busy_since = now_ms;
    u->busy_name[0] = 0;
    if (busy == TB_CONNECT && spk >= 0 && spk < u->nspk) {
        const FwBtaDevice *d = &u->spk[spk];
        if (d->name[0]) copy(u->busy_name, sizeof(u->busy_name), d->name);
        else snprintf(u->busy_name, sizeof(u->busy_name), "%02X:%02X:%02X:%02X:%02X:%02X",
                      d->addr[0], d->addr[1], d->addr[2], d->addr[3], d->addr[4], d->addr[5]);
    }
}

void tunes_ui_scan_done(TunesUi *u, const FwBtaDevice *found, int n, const char *why, uint32_t now_ms) {
    u->busy = TB_NONE;
    if (n < 0) { tunes_ui_note(u, why ? why : "Scan failed", now_ms); return; }
    if (n > TUNES_MAX_SPK) n = TUNES_MAX_SPK;
    if (n) memcpy(u->spk, found, (unsigned)n * sizeof(FwBtaDevice));
    u->nspk = n;
    u->spk_sel = n ? 1 : 0;                     // the first speaker, not "Scan again"
    tunes_ui_note(u, n ? "Push to connect" : "Nothing found", now_ms);
}

void tunes_ui_connect_done(TunesUi *u, bool ok, uint32_t now_ms) {
    u->busy = TB_NONE;
    if (!ok) { tunes_ui_note(u, "Could not connect", now_ms); return; }
    tunes_ui_note(u, "Connected, saved", now_ms);
    if (u->screen == TS_SPK) u->screen = TS_LIB;
}

// --- drawing -------------------------------------------------------------------

static void title_bar(FwFrameBuf *fb, const char *left, const char *right) {
    fw_fb_rect(fb, 0, 0, fb->w, ROW_H, 1, 1);
    fw_fb_text(fb, left, 1, 0, 0);
    if (right && *right) fw_fb_text(fb, right, fb->w - fw_fb_text_width(right) - 1, 0, 0);
}

// One list row, inverted when selected. Text is cut to the width.
static void row(FwFrameBuf *fb, int r, const char *text, bool selected) {
    char buf[24];
    copy(buf, sizeof(buf), text);
    int y = r * ROW_H;
    if (selected) fw_fb_rect(fb, 0, y, fb->w, ROW_H, 1, 1);
    fw_fb_text(fb, buf, 2, y, selected ? 0 : 1);
}

static const char *spk_state(const FwBtaStatus *st) {
    if (!st) return "no audio";
    switch (st->state) {
    case 2: return "spk";
    case 3: return "> spk";
    default: return "no spk";
    }
}

static void bar(FwFrameBuf *fb, int x, int y, int w, int h, uint32_t num, uint32_t den) {
    fw_fb_rect(fb, x, y, w, h, 1, 0);
    if (!den) return;
    if (num > den) num = den;
    int fill = (int)((uint64_t)(w - 2) * num / den);
    if (fill > 0) fw_fb_rect(fb, x + 1, y + 1, fill, h - 2, 1, 1);
}

static void draw_lib(const TunesUi *u, FwFrameBuf *fb, const FwBtaStatus *st) {
    title_bar(fb, "Tunes", spk_state(st));
    for (int i = 0; i < LIST_ROWS; i++) {
        int r = u->top + i;
        if (r > u->ntracks) break;
        char t[24];
        if (r == 0) copy(t, sizeof(t), "[Speakers]");
        else {
            char name[22];
            tunes_title(u->tracks[r - 1], name, sizeof(name) - 2);
            snprintf(t, sizeof(t), "%s%s", (r - 1 == u->playing && is_playing(st)) ? ">" : " ", name);
        }
        row(fb, 1 + i, t, r == u->sel);
    }
    if (!u->ntracks) fw_fb_text(fb, "No .wav in /music", 2, 2 * ROW_H, 1);
}

static void draw_now(const TunesUi *u, FwFrameBuf *fb, const FwBtaStatus *st) {
    title_bar(fb, is_playing(st) ? "Playing" : "Stopped", spk_state(st));
    char name[44];
    if (u->playing >= 0) tunes_title(u->tracks[u->playing], name, sizeof(name));
    else copy(name, sizeof(name), "-");
    // Two lines of the title.
    char l1[22], l2[22];
    copy(l1, sizeof(l1), name);
    copy(l2, sizeof(l2), strlen(name) > 21 ? name + 21 : "");
    fw_fb_text(fb, l1, 1, 11, 1);
    fw_fb_text(fb, l2, 1, 20, 1);

    uint32_t pos = st ? st->position_ms : 0, len = st ? st->length_ms : 0;
    bar(fb, 1, 31, fb->w - 2, 6, pos, len);
    char a[12], b[12], t[26];
    tunes_clock(pos, a, sizeof(a));
    tunes_clock(len, b, sizeof(b));
    snprintf(t, sizeof(t), "%s / %s", a, b);
    fw_fb_text(fb, t, 1, 39, 1);

    unsigned vol = st ? st->volume : 0;
    fw_fb_text(fb, "Vol", 1, 48, 1);
    bar(fb, 22, 49, fb->w - 46, 6, vol, 100);
    char v[8];
    snprintf(v, sizeof(v), "%u", vol);
    fw_fb_text(fb, v, fb->w - fw_fb_text_width(v) - 1, 48, 1);
}

static void draw_spk(const TunesUi *u, FwFrameBuf *fb, const FwBtaStatus *st, uint32_t now_ms) {
    title_bar(fb, "Speakers", spk_state(st));
    if (u->busy) {
        char t[24];
        unsigned secs = (unsigned)((now_ms - u->busy_since) / 1000);
        if (u->busy == TB_SCAN) {
            snprintf(t, sizeof(t), "Scanning... %us", secs);
            fw_fb_text(fb, t, 2, 2 * ROW_H, 1);
            fw_fb_text(fb, "Speaker on, and in", 2, 4 * ROW_H, 1);
            fw_fb_text(fb, "pairing mode.", 2, 5 * ROW_H, 1);
        } else {
            fw_fb_text(fb, "Connecting to", 2, 2 * ROW_H, 1);
            copy(t, sizeof(t), u->busy_name);
            fw_fb_text(fb, t, 2, 3 * ROW_H, 1);
            snprintf(t, sizeof(t), "%us", secs);
            fw_fb_text(fb, t, 2, 4 * ROW_H, 1);
        }
        fw_fb_text(fb, "Back: leave it", 2, 6 * ROW_H, 1);
        return;
    }
    if (!u->nspk) {
        fw_fb_text(fb, "None found yet.", 2, 2 * ROW_H, 1);
        fw_fb_text(fb, "Push to scan.", 2, 3 * ROW_H, 1);
        return;
    }
    // Row 0 "Scan again", then the speakers.
    int rows = u->nspk + 1;
    int top = u->spk_sel >= LIST_ROWS ? u->spk_sel - LIST_ROWS + 1 : 0;
    for (int i = 0; i < LIST_ROWS && top + i < rows; i++) {
        int r = top + i;
        char t[24];
        if (r == 0) copy(t, sizeof(t), "[Scan again]");
        else {
            const FwBtaDevice *d = &u->spk[r - 1];
            if (d->name[0]) copy(t, sizeof(t), d->name);
            else snprintf(t, sizeof(t), "%02X:%02X:%02X:%02X:%02X:%02X",
                          d->addr[0], d->addr[1], d->addr[2], d->addr[3], d->addr[4], d->addr[5]);
        }
        row(fb, 1 + i, t, r == u->spk_sel);
    }
}

void tunes_ui_draw(const TunesUi *u, FwFrameBuf *fb, const FwBtaStatus *st, uint32_t now_ms) {
    fw_fb_fill(fb, 0);
    if (u->screen == TS_NOW) draw_now(u, fb, st);
    else if (u->screen == TS_SPK) draw_spk(u, fb, st, now_ms);
    else draw_lib(u, fb, st);
    if (u->note[0] && (int32_t)(u->note_until - now_ms) > 0) {
        fw_fb_rect(fb, 0, 7 * ROW_H, fb->w, ROW_H, 0, 1);
        char n[22];
        copy(n, sizeof(n), u->note);
        fw_fb_text(fb, n, 1, 7 * ROW_H, 1);
    }
}
