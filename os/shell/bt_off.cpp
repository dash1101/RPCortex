// No Bluetooth in this image: the stand-in for bt.cpp and btaudio.cpp.
//
// Compiled when the image is built without Bluetooth, which on the plain boards
// is always. `bt` and `btaudio` still exist, with the help lines and levels they
// always had, and say why they cannot work.

#include "command.h"
#include "imagefeatures.h"
#include "blelink.h"
#include "btaudio.h"

static int no_bt(int, char **) { return feature_missing(FEAT_BLUETOOTH); }

void bt_register(void) {
    static const Command c{"bt", "Bluetooth status, scanning and advertising", no_bt,
                           nullptr, LEVEL_ADMIN};
    cmd_register(&c);
}

void btaudio_register(void) {
    static const Command c{"btaudio", "play audio to a Bluetooth speaker", no_bt,
                           nullptr, LEVEL_ADMIN};
    cmd_register(&c);
}

// The Bluetooth link (LINK.md "Over Bluetooth") is not in this image: link's
// HELLO says ble=0, and BTPAIR answers ERR unsupported.
bool blelink_available(void) { return false; }
bool blelink_on(void) { return false; }
bool blelink_is_current(void) { return false; }
int  blelink_pair(const char *, const char *, char *, char *, char *, uint32_t, bool *) { return -1; }
void blelink_forget_user(const char *) {}
int  blelink_cmd(int, char **) { return feature_missing(FEAT_BLUETOOTH); }
void blelink_boot(void) {}

// Bluetooth audio for packages (fw_bta_*): there is none here.
int bt_classic_collect(BtClassicFound *, unsigned, unsigned) { return -1; }
int bta_scan(BtClassicFound *, unsigned, unsigned) { return BTA_E_UNAVAILABLE; }
int bta_connect(const uint8_t *) { return BTA_E_UNAVAILABLE; }
int bta_disconnect(void) { return BTA_E_UNAVAILABLE; }
int bta_play(const char *) { return BTA_E_UNAVAILABLE; }
int bta_pause(void) { return BTA_E_UNAVAILABLE; }
int bta_volume(int) { return BTA_E_UNAVAILABLE; }
int bta_status(BtaStatus *out) { if (out) *out = BtaStatus{}; return BTA_E_UNAVAILABLE; }
