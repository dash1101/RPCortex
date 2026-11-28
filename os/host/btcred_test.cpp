// core/btcred.cpp: the Bluetooth link's credential file, read and written; who may
// revoke what; an account's credentials going with it; and lines that are not
// credentials never becoming one.
#include "../core/btcred.h"
#include <stdio.h>
#include <string.h>

static int checks, fails;
static void ck(bool c, const char *what) { checks++; if (!c) { fails++; printf("  FAIL: %s\n", what); } }

int main(void) {
    BtCreds t{};
    uint8_t id[16], sec[32];
    for (int i = 0; i < 16; i++) id[i] = (uint8_t)(0xa0 + i);
    for (int i = 0; i < 32; i++) sec[i] = (uint8_t)i;
    ck(btcred_add(&t, "dash", "Chrome on laptop", id, sec) == 0 && t.n == 1, "added");
    ck(!strcmp(t.c[0].name, "Chrome_on_laptop"), "spaces in the name become _");
    id[15] = 0x01;
    ck(btcred_add(&t, "guest", "phone\x01\n", id, sec) == 0 && !strcmp(t.c[1].name, "phone__"), "control characters too");
    ck(btcred_add(&t, "bad user", "x", id, sec) == -2, "an account name with a space is refused");
    ck(btcred_add(&t, "../../x", "x", id, sec) == -2, "and one with slashes");

    char buf[2048];
    uint32_t n = btcred_serialize(&t, buf, sizeof(buf));
    ck(n > 0 && strstr(buf, "a0a1a2a3a4a5a6a7a8a9aaabacadaeaf dash 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f Chrome_on_laptop\n"),
       "the file's line, exactly");
    BtCreds u{};
    btcred_parse(&u, buf, n);
    ck(u.n == 2 && !memcmp(u.c[0].secret, sec, 32) && !strcmp(u.c[1].user, "guest"), "read back as written");
    ck(btcred_serialize(&t, buf, 50) == 0, "a buffer too small says so");

    const char *junk =
        "nothex dash 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f x\n"
        "a0a1a2a3a4a5a6a7a8a9aaabacadaeaf dash 0001 x\n"
        "a0a1a2a3a4a5a6a7a8a9aaabacadae dash 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f x\n"
        "a0a1a2a3a4a5a6a7a8a9aaabacadaeaf da/sh 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f x\n"
        "a0a1a2a3a4a5a6a7a8a9aaabacadaeaf dash 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\n"
        "\n"
        "b0a1a2a3a4a5a6a7a8a9aaabacadaeaf dash 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f ok\n"
        "b0a1a2a3a4a5a6a7a8a9aaabacadaeaf eve 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f dup";
    btcred_parse(&u, junk, (uint32_t)strlen(junk));
    ck(u.n == 1 && !strcmp(u.c[0].name, "ok"), "only the one good line, and a repeated id does not take it over");

    // Revoking.
    ck(btcred_revoke(&t, "a0a", "dash", false) == -3, "a prefix under 4 digits is refused");
    ck(btcred_revoke(&t, "a0a1", "dash", false) == -1, "a prefix that fits two is refused");
    ck(btcred_revoke(&t, "A0A1A2A3A4A5A6A7A8A9AAABACADAE01", "dash", false) == -2, "dash cannot revoke guest's");
    ck(btcred_revoke(&t, "a0a1a2a3a4a5a6a7a8a9aaabacadae01", "root", true) == 1 && t.n == 1, "an admin can (and case does not matter)");
    ck(btcred_revoke(&t, "ffff", "dash", false) == 0, "no such id");
    ck(btcred_revoke(&t, "a0a1a2a3", "dash", false) == 1 && t.n == 0, "dash revokes their own");

    // Full, and an account's credentials going with it.
    for (int i = 0; i < BTCRED_MAX; i++) { id[0] = (uint8_t)i; btcred_add(&t, i & 1 ? "guest" : "dash", "h", id, sec); }
    ck(t.n == BTCRED_MAX && btcred_add(&t, "dash", "h", id, sec) == -1, "the ninth is refused");
    ck(btcred_remove_user(&t, "guest") == BTCRED_MAX / 2 && t.n == BTCRED_MAX / 2, "removing guest removes theirs");
    bool only = true;
    for (int i = 0; i < t.n; i++) if (strcmp(t.c[i].user, "dash")) only = false;
    ck(only, "and only theirs");
    const BtCred *f = btcred_find(&t, t.c[1].id);
    ck(f == &t.c[1], "found by id");
    btcred_wipe(&t);
    bool zero = true;
    for (size_t i = 0; i < sizeof(t); i++) if (((uint8_t *)&t)[i]) zero = false;
    ck(zero, "wiped");

    printf("  btcred: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
