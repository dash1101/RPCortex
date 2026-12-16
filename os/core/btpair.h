// Desc: which Bluetooth Classic pairing requests the audio source answers.
//
// A pairing request can come from any device in range, at any time. Accepting
// every one (as btstack's A2DP source example does) would let anything nearby
// pair with the board once the audio source is set up. So a request is accepted
// only while this side is connecting, and only from the address it is connecting
// to; everything else is refused. Kept apart from btaudio.cpp so it runs on a
// computer (host/btpair_test.cpp).
#ifndef BTPAIR_H
#define BTPAIR_H

#include <stdint.h>
#include <string.h>

struct BtPairGate {
    volatile bool connecting;      // a bta_connect is waiting
    uint8_t target[6];             // the address it asked for
};

static inline void btpair_open(BtPairGate *g, const uint8_t addr[6]) {
    memcpy(g->target, addr, 6);
    g->connecting = true;
}

static inline void btpair_close(BtPairGate *g) { g->connecting = false; }

static inline bool btpair_allowed(const BtPairGate *g, const uint8_t peer[6]) {
    return g->connecting && peer && memcmp(g->target, peer, 6) == 0;
}

#endif
