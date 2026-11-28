// The Bluetooth link (LINK.md "Over Bluetooth"): link mode over BLE, inside the
// secure channel of core/blechan, for a browser or program nearby. In images with
// Bluetooth; bt_off.cpp has the stand-ins for those without.
#ifndef RPC_BLELINK_H
#define RPC_BLELINK_H

#include <stdint.h>

// Whether this image has the Bluetooth link at all (HELLO's ble=1).
bool blelink_available(void);
// Is it switched on (BT.Link), and advertising?
bool blelink_on(void);
// Is the calling task a Bluetooth link session? Pairing is refused on one.
bool blelink_is_current(void);
// BTPAIR: a new credential for `user`, called `name`. Fills the id (32 hex digits),
// the secret (64), the advertised name and whether the link is on. 0 on success;
// -1 not in this image, -2 full, -3 the file could not be written, -4 no randomness.
int  blelink_pair(const char *user, const char *name, char id_hex[33], char secret_hex[65],
                  char *adv_name, uint32_t adv_cap, bool *on);
// An account is being removed: its credentials go too (and its session, if any).
void blelink_forget_user(const char *user);
// `bt link ...`
int  blelink_cmd(int argc, char **argv);
// At boot: start it if BT.Link says on.
void blelink_boot(void);

#endif
