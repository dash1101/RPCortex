// No Bluetooth link in this image: the stand-in for blelink.cpp.
//
// Compiled when the image is built without Bluetooth, or with Bluetooth but without
// the blelink feature (tools/features.py). The Bluetooth link (LINK.md "Over
// Bluetooth") is then not there: link's HELLO says ble=0, BTPAIR answers ERR
// unsupported, and `bt link` says why.

#include "blelink.h"
#include "imagefeatures.h"

bool blelink_available(void) { return false; }
bool blelink_on(void) { return false; }
bool blelink_is_current(void) { return false; }
int  blelink_pair(const char *, const char *, char *, char *, char *, uint32_t, bool *) { return -1; }
void blelink_forget_user(const char *) {}
int  blelink_cmd(int, char **) { return feature_missing(FEAT_BLELINK); }
void blelink_boot(void) {}
