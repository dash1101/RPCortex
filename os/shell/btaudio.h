// Bluetooth audio as functions: what the `btaudio` command does, and what a package
// reaches through fw_bta_* (api.cpp). One implementation behind both, so a media
// player and the shell cannot disagree about whether a speaker is connected.
//
// The plain-C++ half; the radio is shell/btaudio.cpp. An image without Bluetooth
// audio links btaudio_off.cpp (or bt_off.cpp, without Bluetooth at all) instead,
// and every call answers BTA_E_UNAVAILABLE.
#ifndef RPC_BTAUDIO_H
#define RPC_BTAUDIO_H

#include <stdint.h>

enum {
    BTA_OK            = 0,
    BTA_E_UNAVAILABLE = -1,   // this image has no Bluetooth audio
    BTA_E_ARG         = -2,   // a bad address, path or value
    BTA_E_STATE       = -3,   // not connected, nothing playing, or already playing
    BTA_E_FAIL        = -4,   // the radio or the speaker refused, or there was no memory
};

// A device an inquiry found. `name` is blank for one that did not give it.
struct BtClassicFound {
    uint8_t addr[6];
    int8_t  rssi;
    char    name[32];
};

enum { BTA_IDLE = 1, BTA_CONNECTED = 2, BTA_PLAYING = 3 };      // 0 is "not available"

struct BtaStatus {
    uint8_t  state;           // BTA_*
    uint8_t  volume;          // 0 to 100
    uint8_t  addr[6];         // the speaker, when connected
    uint8_t  pad;
    char     peer[24];        // its address as text, blank when not connected
    char     track[64];       // the file playing, blank when nothing is
    uint32_t position_ms;
    uint32_t length_ms;
    uint32_t underruns;       // times the radio wanted audio and the file was too slow
};

// An inquiry of `seconds` (at least 1, at most 30): up to `max` devices, the count, or
// a negative BTA_E_*. Takes that long.
int bta_scan(BtClassicFound *out, unsigned max, unsigned seconds);
// Pair with and connect to a speaker. Waits up to ten seconds.
int bta_connect(const uint8_t addr[6]);
int bta_disconnect(void);
// Start a 16-bit WAV. Returns once it is playing; the file is read by a task.
int bta_play(const char *path);
// Stop playing; the speaker stays connected.
int bta_pause(void);
// 0 to 100; a negative `percent` only reads. The volume, or a negative BTA_E_*.
int bta_volume(int percent);
// What is going on, from state kept as events happen: reading it never touches the
// radio, so a screen can draw it every frame.
int bta_status(BtaStatus *out);

// bt.cpp: the Classic devices in range (the scan the `bt scan classic` command runs),
// quietly. -1 when it cannot run.
int bt_classic_collect(BtClassicFound *out, unsigned max, unsigned seconds);

#endif
