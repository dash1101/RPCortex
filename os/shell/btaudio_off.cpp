// No Bluetooth audio in this image: the stand-in for btaudio.cpp.
//
// Compiled when the image has Bluetooth but not its audio (tools/features.py,
// btaudio): the Pico W's standard image, which leaves Classic and audio out to
// make room for SSH. Bluetooth LE, and the link to RPC Studio over it, are
// unaffected.
// `btaudio` still exists and says why it cannot run.

#include "command.h"
#include "imagefeatures.h"
#include "btaudio.h"

static int no_classic(int, char **) { return feature_missing(FEAT_BT_AUDIO); }

void btaudio_register(void) {
    static const Command c{"btaudio", "play audio to a Bluetooth speaker", no_classic,
                           nullptr, LEVEL_ADMIN};
    cmd_register(&c);
}

// The calls a package makes (fw_bta_*): the same answer to every one.
int bta_scan(BtClassicFound *, unsigned, unsigned) { return BTA_E_UNAVAILABLE; }
int bta_connect(const uint8_t *) { return BTA_E_UNAVAILABLE; }
int bta_disconnect(void) { return BTA_E_UNAVAILABLE; }
int bta_play(const char *) { return BTA_E_UNAVAILABLE; }
int bta_pause(void) { return BTA_E_UNAVAILABLE; }
int bta_volume(int) { return BTA_E_UNAVAILABLE; }
int bta_status(BtaStatus *out) { if (out) *out = BtaStatus{}; return BTA_E_UNAVAILABLE; }
