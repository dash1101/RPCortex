// The DERP client (tn_derp.h).
#include "tn_derp.h"
#include "tn_crypto.h"
#include "rpc_app.h"

#include <stdio.h>
#include <string.h>

enum { F_SERVER_KEY = 1, F_CLIENT_INFO = 2, F_SERVER_INFO = 3, F_SEND = 4, F_RECV = 5,
       F_KEEPALIVE = 6, F_NOTE_PREFERRED = 7, F_PEER_GONE = 8, F_PING = 0x12, F_PONG = 0x13,
       F_HEALTH = 0x14, F_RESTARTING = 0x15 };

static const uint8_t kMagic[8] = { 0x44, 0x45, 0x52, 0x50, 0xf0, 0x9f, 0x94, 0x91 };   // "DERP🔑"

static int send_all(TnDerp *d, const uint8_t *p, uint32_t n) {
    while (n) {
        int w = fw_tcp_send(d->fd, p, n);
        if (w <= 0) return -1;
        p += w; n -= (uint32_t)w;
    }
    d->last_tx = fw_millis();
    return 0;
}

static int send_frame(TnDerp *d, uint8_t type, const uint8_t *a, uint32_t an,
                      const uint8_t *b, uint32_t bn) {
    uint8_t h[5] = { type, (uint8_t)((an + bn) >> 24), (uint8_t)((an + bn) >> 16),
                     (uint8_t)((an + bn) >> 8), (uint8_t)(an + bn) };
    // One write when it fits, so the frame is one TCP segment rather than three.
    // Only the handshake's small frames come here; packets go through tnd_send.
    uint8_t one[160];
    if (5 + an + bn <= sizeof one) {
        memcpy(one, h, 5);
        if (an) memcpy(one + 5, a, an);
        if (bn) memcpy(one + 5 + an, b, bn);
        return send_all(d, one, 5 + an + bn);
    }
    if (send_all(d, h, 5) < 0) return -1;
    if (an && send_all(d, a, an) < 0) return -1;
    if (bn && send_all(d, b, bn) < 0) return -1;
    return 0;
}

void tnd_close(TnDerp *d) {
    if (d->fd > 0) fw_tcp_close(d->fd);
    d->fd = 0;
    d->state = 0;
    d->len = 0;
    d->skip = 0;
}

bool tnd_ready(const TnDerp *d) { return d->fd > 0 && d->state == 4; }

int tnd_open(TnDerp *d, const char *host, unsigned port, bool tls, uint16_t region, bool home) {
    tnd_close(d);
    d->err[0] = 0;
    d->region = region;
    d->home = home;
    d->fd = fw_tcp_connect(host, port, tls ? FW_TCP_TLS : 0, 10000);
    if (d->fd <= 0) {
        d->fd = 0;
        snprintf(d->err, sizeof d->err, "could not connect to %s:%u", host, port);
        return -1;
    }
    char req[200];
    int n = snprintf(req, sizeof req, "GET /derp HTTP/1.1\r\nHost: %s\r\nConnection: Upgrade\r\n"
                                      "Upgrade: DERP\r\nUser-Agent: rpcortex-tailnet\r\n\r\n", host);
    if (send_all(d, (const uint8_t *)req, (uint32_t)n) < 0) { tnd_close(d); return -1; }
    d->state = 1;
    d->len = 0;
    d->opened = d->last_rx = fw_millis();
    return 0;
}

int tnd_send(TnDerp *d, const uint8_t dst[32], uint8_t *p, uint32_t n) {
    if (!tnd_ready(d)) return -1;
    uint8_t *f = p - 37;
    uint32_t len = 32 + n;
    f[0] = F_SEND;
    f[1] = (uint8_t)(len >> 24); f[2] = (uint8_t)(len >> 16); f[3] = (uint8_t)(len >> 8); f[4] = (uint8_t)len;
    memmove(f + 5, dst, 32);
    if (send_all(d, f, 5 + len) < 0) { tnd_close(d); return -1; }
    d->tx_packets++;
    return 0;
}

static int client_info(TnDerp *d) {
    static const char info[] = "{\"version\":2,\"CanAckPings\":true}";
    uint8_t msg[32 + 24 + 16 + sizeof info], k[32];
    memcpy(msg, d->node_pub, 32);
    fw_random_bytes(msg + 32, 24);
    if (tn_box_beforenm(k, d->server_key, d->node_priv) < 0) return -1;
    tn_box_seal(msg + 56, (const uint8_t *)info, sizeof info - 1, msg + 32, k);
    tn_wipe(k, 32);
    return send_frame(d, F_CLIENT_INFO, msg, 56 + 16 + sizeof info - 1, nullptr, 0);
}

static int frame(TnDerp *d, uint8_t type, uint8_t *p, uint32_t n) {
    switch (type) {
    case F_SERVER_KEY:
        if (d->state != 2 || n < 40 || memcmp(p, kMagic, 8)) { snprintf(d->err, sizeof d->err, "bad server greeting"); return -1; }
        memcpy(d->server_key, p + 8, 32);
        if (client_info(d) < 0) return -1;
        d->state = 3;
        return 0;
    case F_SERVER_INFO: {
        // Sealed to this node; nothing in it is needed (it carries rate limits).
        d->state = 4;
        uint8_t pref = d->home ? 1 : 0;
        return send_frame(d, F_NOTE_PREFERRED, &pref, 1, nullptr, 0);
    }
    case F_RECV:
        if (n < 32 || d->state != 4) return 0;
        d->rx_packets++;
        if (d->on_recv) d->on_recv(d->ctx, d->slot, p, p + 32, n - 32);
        return 0;
    case F_PING:
        if (n < 8) return 0;
        return send_frame(d, F_PONG, p, 8, nullptr, 0);
    case F_HEALTH:
        if (n) { snprintf(d->err, sizeof d->err, "relay: %.*s", (int)(n < 50 ? n : 50), (const char *)p); }
        return 0;
    case F_RESTARTING:
        snprintf(d->err, sizeof d->err, "the relay is restarting");
        return -1;
    default:
        return 0;                                  // keep-alive, peer gone, pong, unknown
    }
}

int tnd_poll(TnDerp *d, uint32_t timeout_ms) {
    if (d->fd <= 0) return -1;
    uint8_t in[1024];
    int r = fw_tcp_recv(d->fd, in, sizeof in, timeout_ms);
    if (r == -2) {
        // Two missed keep-alives (a minute apart) mean the path is dead.
        if (fw_millis() - d->last_rx > 130000) { snprintf(d->err, sizeof d->err, "no keep-alive from the relay"); tnd_close(d); return -1; }
        if (d->state != 4 && fw_millis() - d->opened > 15000) { snprintf(d->err, sizeof d->err, "the relay did not finish its handshake"); tnd_close(d); return -1; }
        return 0;
    }
    if (r <= 0) { snprintf(d->err, sizeof d->err, "the relay closed the connection"); tnd_close(d); return -1; }
    d->last_rx = fw_millis();
    const uint8_t *p = in;
    uint32_t n = (uint32_t)r;
    if (d->state == 1) {
        // The HTTP answer: "HTTP/1.1 101 ..." up to a blank line.
        uint32_t room = sizeof d->buf - d->len;
        uint32_t k = n < room ? n : room;
        memcpy(d->buf + d->len, p, k);
        d->len += k;
        int end = -1;
        for (uint32_t i = 3; i < d->len; i++)
            if (d->buf[i - 3] == '\r' && d->buf[i - 2] == '\n' && d->buf[i - 1] == '\r' && d->buf[i] == '\n') { end = (int)i + 1; break; }
        if (end < 0) {
            if (d->len == sizeof d->buf) { snprintf(d->err, sizeof d->err, "no upgrade from the relay"); tnd_close(d); return -1; }
            return 0;
        }
        if (d->len < 12 || memcmp(d->buf + 9, "101", 3)) {
            snprintf(d->err, sizeof d->err, "the relay refused: %.30s", (const char *)d->buf);
            tnd_close(d);
            return -1;
        }
        // Whatever followed the headers is the first of the frames.
        memmove(d->buf, d->buf + end, d->len - (uint32_t)end);
        d->len -= (uint32_t)end;
        d->state = 2;
        p += k;
        n -= k;
    }
    // Frames: the buffer holds the start of one; append, take whole ones, repeat
    // until the input is used up.
    for (;;) {
        if (d->skip) {
            uint32_t k = n < d->skip ? n : d->skip;
            d->skip -= k; p += k; n -= k;
            if (d->skip) return 0;
        }
        uint32_t room = sizeof d->buf - d->len;
        uint32_t k = n < room ? n : room;
        if (k) { memcpy(d->buf + d->len, p, k); d->len += k; p += k; n -= k; }
        while (d->len >= 5) {
            uint32_t fl = ((uint32_t)d->buf[1] << 24) | ((uint32_t)d->buf[2] << 16) |
                          ((uint32_t)d->buf[3] << 8) | d->buf[4];
            if (fl > TN_DERP_FRAME) {
                // Too big to keep (a packet over the tunnel's MTU): read past it.
                uint32_t have = d->len - 5;
                d->skip = fl - (have < fl ? have : fl);
                d->len = 0;
                break;
            }
            if (d->len < 5 + fl) break;
            if (frame(d, d->buf[0], d->buf + 5, fl) < 0) { tnd_close(d); return -1; }
            if (d->fd <= 0) return -1;
            memmove(d->buf, d->buf + 5 + fl, d->len - 5 - fl);
            d->len -= 5 + fl;
        }
        if (!n) return 0;
    }
}
