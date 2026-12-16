// Which pairing requests the Bluetooth audio source accepts: only the speaker it is
// connecting to, only while it connects. Anything else in range is refused.
#include "../core/btpair.h"

#include <stdio.h>

static int checks, fails;
static void ck(bool cond, const char *what) {
    checks++;
    if (!cond) { printf("  FAIL: %s\n", what); fails++; }
}

int main(void) {
    printf("btpair_test - pairing only with the speaker being connected\n");
    const uint8_t spk[6]   = {0x04, 0xE4, 0xB6, 0x15, 0x7E, 0xEB};
    const uint8_t other[6] = {0x04, 0xE4, 0xB6, 0x15, 0x7E, 0xEC};
    BtPairGate g = {};

    ck(!btpair_allowed(&g, spk), "nothing connecting: refused");
    btpair_open(&g, spk);
    ck(btpair_allowed(&g, spk), "the speaker being connected: accepted");
    ck(!btpair_allowed(&g, other), "another device during the connect: refused");
    ck(!btpair_allowed(&g, nullptr), "no address: refused");
    btpair_close(&g);
    ck(!btpair_allowed(&g, spk), "after the connect ends, even the speaker: refused");
    btpair_open(&g, other);
    ck(btpair_allowed(&g, other) && !btpair_allowed(&g, spk), "a new connect moves the target");

    printf("  btpair: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
