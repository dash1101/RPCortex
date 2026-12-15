// Desc: tunes' screens: what each input does on each screen, and how each screen is drawn.
//
// Kept apart from the package glue (tunes.cpp) so it runs on a computer: a test feeds it
// inputs and Bluetooth states and reads back the actions and the frame, with no board,
// no speaker and no panel.
#ifndef TUNES_UI_H
#define TUNES_UI_H

#include <stdint.h>
#include "rpc_app.h"

#define TUNES_MAX_TRACKS 40
#define TUNES_PATH_MAX   64
#define TUNES_MAX_SPK    8

// The inputs: the encoder, its push, two buttons. The terminal maps keys onto the same.
enum TunesEvent {
    TE_NONE = 0,
    TE_CW,          // a detent clockwise
    TE_CCW,
    TE_PUSH,        // the encoder's own switch, tapped
    TE_PUSH_HOLD,   // held: the speakers screen from anywhere
    TE_BACK,        // button 1
    TE_PLAY,        // button 2: play or stop
    TE_QUIT,        // button 1 held, q at the terminal
};

enum TunesScreen { TS_LIB = 0, TS_NOW, TS_SPK };

enum TunesActKind {
    TA_NONE = 0,
    TA_PLAY,        // arg: track index
    TA_STOP,
    TA_VOLUME,      // arg: the change, in percent
    TA_SCAN,
    TA_CONNECT,     // arg: speaker index
    TA_QUIT,
};

struct TunesAct { int kind; int arg; };

struct TunesUi {
    int  screen;
    int  sel;                    // library row: 0 is "Speakers", 1.. the tracks
    int  top;                    // first library row shown
    int  ntracks;
    char tracks[TUNES_MAX_TRACKS][TUNES_PATH_MAX];
    int  playing;                // the track last started, or -1
    bool stopped_by_hand;        // the last stop was asked for, so the end of a track is not
    int  nspk;
    FwBtaDevice spk[TUNES_MAX_SPK];
    int  spk_sel;
    char note[40];               // one line at the bottom, for a while
    uint32_t note_until;
    uint8_t last_state;          // FwBtaStatus.state at the last tick
    int  busy;                   // a Bluetooth job running in the background: TB_*
    uint32_t busy_since;
    char busy_name[24];          // the speaker being connected to
};

// A scan or a connect runs in the background so the controls keep working.
enum TunesBusy { TB_NONE = 0, TB_SCAN, TB_CONNECT };

void tunes_ui_init(TunesUi *u);
// Adds a track (a full path); false when the list is full or the path too long.
bool tunes_ui_add(TunesUi *u, const char *path);
void tunes_ui_note(TunesUi *u, const char *text, uint32_t now_ms);

// What an input does here. `st` may be null (no Bluetooth audio in this image).
TunesAct tunes_ui_event(TunesUi *u, int ev, const FwBtaStatus *st);
// Called every loop with the current state: the end of a track starts the next one.
TunesAct tunes_ui_tick(TunesUi *u, const FwBtaStatus *st, uint32_t now_ms);

// The glue started the job an event asked for (TA_SCAN, or TA_CONNECT with its speaker).
void tunes_ui_begin(TunesUi *u, int busy, int spk, uint32_t now_ms);
// A scan ended: `n` speakers (negative: the scan failed, `why` says how).
void tunes_ui_scan_done(TunesUi *u, const FwBtaDevice *found, int n, const char *why, uint32_t now_ms);
// A connect ended.
void tunes_ui_connect_done(TunesUi *u, bool ok, uint32_t now_ms);

void tunes_ui_draw(const TunesUi *u, FwFrameBuf *fb, const FwBtaStatus *st, uint32_t now_ms);

// "/sd/music/Blue Sky.wav" -> "Blue Sky", at most `cap` - 1 characters.
void tunes_title(const char *path, char *out, unsigned cap);
// True for a name ending in .wav, any case.
bool tunes_is_wav(const char *name);
// "1:05"; hours as "1:02:03".
void tunes_clock(uint32_t ms, char *out, unsigned cap);

#endif
