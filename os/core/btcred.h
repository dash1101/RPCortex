// The Bluetooth link's credentials (LINK.md "Over Bluetooth"): who has paired, as
// what account, with which secret. Kept in /os/btlink.cfg, which only sudo can
// read (core/protect.cpp). Text in and text out, no file system here, so the rules
// are tested on the host (btcred_test.cpp); shell/blelink.cpp reads and writes
// the file.
//
//   <id, 32 hex> <account> <secret, 64 hex> <name>
//
// one per line. The name is what the host called itself when it paired, shown by
// `bt link list`; spaces and anything unprintable in it become '_'.
#ifndef RPC_BTCRED_H
#define RPC_BTCRED_H

#include <stdint.h>
#include <stddef.h>

#define BTCRED_MAX      8
#define BTCRED_USER_MAX 25
#define BTCRED_NAME_MAX 33

struct BtCred {
    uint8_t id[16];
    uint8_t secret[32];
    char    user[BTCRED_USER_MAX];
    char    name[BTCRED_NAME_MAX];
};

struct BtCreds {
    BtCred c[BTCRED_MAX];
    int    n;
};

// Lines that do not parse are dropped; past BTCRED_MAX, the rest are too.
void     btcred_parse(BtCreds *t, const char *text, uint32_t len);
// The file's text; 0 if it does not fit in `cap`.
uint32_t btcred_serialize(const BtCreds *t, char *buf, uint32_t cap);
const BtCred *btcred_find(const BtCreds *t, const uint8_t id[16]);
// Add one. 0, or -1 when there are BTCRED_MAX already, or -2 for an account name
// that cannot be stored.
int      btcred_add(BtCreds *t, const char *user, const char *name,
                    const uint8_t id[16], const uint8_t secret[32]);
// Remove the credential whose id starts with `prefix` (hex, at least 4 digits).
// `by` may remove its own; an admin may remove anyone's. Returns 1 removed, 0 no
// such id, -1 the prefix fits more than one, -2 it is someone else's, -3 prefix
// too short.
int      btcred_revoke(BtCreds *t, const char *prefix, const char *by, bool admin);
// Every credential of an account that is being removed. Returns how many.
int      btcred_remove_user(BtCreds *t, const char *user);
// Zero the secrets before the table's memory is given back.
void     btcred_wipe(BtCreds *t);
void     btcred_hex(const uint8_t *in, size_t n, char *out);   // lower case, NUL-terminated

#endif
