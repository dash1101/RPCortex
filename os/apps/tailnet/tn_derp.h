// A DERP relay client (tailscale.com/derp/derp_client.go, derphttp_client.go).
//
// HTTP upgrade on a TLS connection (plain HTTP for a test relay), then frames of
// <type:1><length:4 BE><payload>. The client proves its node key with a NaCl box
// sealed to the server's key; packets then travel as SendPacket(dst key, bytes)
// and RecvPacket(src key, bytes). Pings are answered; keep-alives arrive every
// minute and their absence for two means the connection is dead.
#ifndef TN_DERP_H
#define TN_DERP_H

#include <stdint.h>

#define TN_DERP_FRAME 1700        // the largest frame kept: a WireGuard packet and a key

// p points into the connection's own buffer and may be changed in place (a
// WireGuard packet is decrypted where it lies); it is gone after the call.
typedef void (*TnDerpRecv)(void *ctx, int slot, const uint8_t src[32], uint8_t *p, uint32_t n);

struct TnDerp {
    int      fd;
    uint16_t region;
    uint8_t  state;               // 0 idle, 1 HTTP answer, 2 server key, 3 server info, 4 ready
    bool     home;
    uint8_t  server_key[32];
    const uint8_t *node_priv, *node_pub;
    uint8_t  buf[TN_DERP_FRAME + 5];
    uint32_t len;
    uint32_t skip;                // bytes of an oversized frame still to read past
    uint32_t last_rx, last_tx, opened;
    uint32_t rx_packets, tx_packets;
    TnDerpRecv on_recv;
    void    *ctx;
    int      slot;
    char     err[64];
};

// Connect and start the handshake; it finishes as tnd_poll reads. 0 or -1.
int  tnd_open(TnDerp *d, const char *host, unsigned port, bool tls, uint16_t region, bool home);
// Read and act on what has arrived. 0, or -1 when the connection is gone.
int  tnd_poll(TnDerp *d, uint32_t timeout_ms);
// Send a packet to dst. `p` must have TND_HEADROOM writable bytes before it: the
// frame's header and the destination key are written there, so the frame goes
// out in one write without a copy (and without a buffer here to copy into).
#define TND_HEADROOM 40
int  tnd_send(TnDerp *d, const uint8_t dst[32], uint8_t *p, uint32_t n);
bool tnd_ready(const TnDerp *d);
void tnd_close(TnDerp *d);

#endif
