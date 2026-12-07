// The data plane: WireGuard, DISCO, STUN, the relays, the packet filter, and the
// choice of path for each packet (what tailscale.com/wgengine/magicsock does).
//
// One task drives it (tailnet.cpp's loop): packets from the tunnel, the UDP
// socket and the relays come in through the tne_*_packet calls, and tne_tick runs
// the timers. Nothing here blocks except opening a relay connection.
#ifndef TN_ENGINE_H
#define TN_ENGINE_H

#include <stdint.h>
#include "tn_netmap.h"
#include "tn_derp.h"

#define TN_MAX_SESS 8
// Path state (disco key, pings, the direct address) for the peers actually being
// talked to, least recently used given up first: a tailnet lists many peers and
// the device talks to a few. An evicted peer falls back to its relay and finds
// its direct path again.
#define TN_MAX_PATHS 8
#define TN_MTU      1280

struct TnKeypair {
    bool     valid, initiator, confirmed;
    uint32_t local, remote;
    uint8_t  send[32], recv[32];
    uint64_t send_n;
    uint64_t top;              // highest counter received
    uint64_t wlo, whi;         // bit i (lo, then hi) set: counter top-i seen
    bool     any;              // anything received yet
    uint32_t created;
};

struct TnHandshake {
    bool     active;
    uint32_t local;
    uint8_t  e[32];            // ephemeral private key
    uint8_t  h[32], ck[32];
    uint32_t started, sent;
};

struct TnSess {
    bool        used;
    uint8_t     key[32];       // the peer's node key
    TnKeypair   cur, prev, next;
    TnHandshake hs;
    uint8_t     last_ts[12];   // newest TAI64N seen in an initiation from this peer
    uint32_t    last_rx, last_tx, last_used;
    uint32_t    handshakes;
    uint8_t     ss[32];        // X25519(this node, the peer): the same for every handshake
    bool        ss_ok;
};

// A handshake or disco message that arrived while an X25519 was letting data
// through, handled once it returns (tn_engine.cpp, defer).
struct TnDeferred {
    bool     used, disco, has_from;
    uint16_t n;
    TnEp     from;
    int      slot;
    uint8_t  dsrc[32];
    uint8_t  m[320];
};

struct TnPing { uint8_t tx[12]; TnEp ep; uint32_t at; bool via_derp; };

struct TnPath {
    uint64_t id;               // the netmap peer this belongs to; 0 for a free entry
    uint32_t last_use;
    uint8_t  disco_pub[32];
    uint8_t  disco_k[32];      // NaCl box key with that peer
    bool     kvalid;
    TnEp     best;             // the direct path, when best_until is in the future
    uint32_t best_until;
    uint32_t best_rtt_ms;
    TnPing   pings[4];
    uint32_t last_ping_round;
    uint32_t last_cmm;
    uint32_t active_until;     // traffic seen recently: keep the direct path warm
    TnEp     cand[TN_MAX_EPS + 2];
    uint8_t  ncand;
};

struct TnPending { bool used; int peer; uint16_t len; uint8_t pkt[TN_MTU]; };

struct TnFlow { uint32_t ip; uint16_t lport, rport; uint32_t until; };

struct TnEngine {
    TnNetmap *nm;
    uint8_t   node_priv[32], node_pub[32];
    uint8_t   disco_priv[32], disco_pub[32];
    uint8_t   mac1_key[32];            // HASH("mac1----" || node_pub): checks initiations to us
    uint32_t  self_ip;
    int       udp;
    uint16_t  udp_port;
    uint32_t  lan_ip;
    TnEp      stun_ep;                 // this node's address as the relay's STUN server sees it
    uint8_t   stun_tx[12];
    uint32_t  stun_sent, stun_ok_at;
    uint32_t  stun_ip;                 // the home region's STUN server
    uint16_t  stun_port;
    bool      endpoints_dirty;
    TnDerp    derp[2];                 // 0: home, 1: another region, on demand
    bool      derp_tls;
    uint16_t  home;
    uint32_t  derp_retry_at[2];
    TnSess    sess[TN_MAX_SESS];
    TnPath    paths[TN_MAX_PATHS];
    TnPending pending[1];      // the packet waiting for a handshake (the newest wins)
    TnFlow    flows[16];
    uint64_t  tai_base;                // TAI64 seconds at tai_ms0
    uint32_t  tai_ms0;
    uint32_t  tai_last_sec;
    // `tailnet ping`
    uint32_t  ping_ip;
    uint16_t  ping_seq;
    uint32_t  ping_sent;
    int32_t   ping_rtt;                // -1 waiting
    char      ping_via[24];
    // counters for `tailnet status`
    uint32_t  rx_wg, tx_wg, rx_direct, tx_direct, rx_derp, tx_derp, dropped_filter, dropped_noroute;
    uint32_t  hs_done, hs_failed;
    // What was dropped, and why: `tailnet status -v`.
    uint32_t  drop_nokey;              // data for no current keys (expired, or from before a restart)
    uint32_t  drop_replay, drop_decrypt;
    uint32_t  drop_hs;                 // handshakes refused: bad MAC, unknown peer, replayed
    uint32_t  drop_pending;            // waiting for a handshake, replaced by a newer packet
    uint32_t  drop_nopath;             // no direct path and no relay to send through
    uint32_t  hs_ms_max;               // the longest a handshake message took to handle
    uint8_t   spare_e[32], spare_pub[32];   // the next handshake's ephemeral key, made ahead
    bool      spare_ok;
    uint32_t  last_packet;
    // Traffic served during an X25519 (tne_set_service): the node's callback reads
    // what is waiting on the UDP socket and the tunnel and hands it back here.
    void    (*service_cb)(void *);
    void     *service_ctx;
    bool      servicing;
    TnDeferred deferred;
    uint32_t  deferred_ran;            // handled after the X25519 that was running
    uint32_t  drop_busy;               // a second one arriving meanwhile: dropped
    uint32_t  last_service, gap_max, gap_at;   // the longest the data path was not served
    char      last_err[80];
    char      last_refused[48];        // the last packet the filter dropped, for `status`
};

void tne_init(TnEngine *e, TnNetmap *nm);
// Called after a map message changed something (TN_CHG_*).
void tne_netmap_changed(TnEngine *e, uint32_t what);
void tne_tun_packet(TnEngine *e, uint8_t *pkt, uint32_t n);
void tne_udp_packet(TnEngine *e, uint8_t *pkt, uint32_t n, const TnEp *from);
void tne_derp_packet(TnEngine *e, int slot, const uint8_t src[32], uint8_t *pkt, uint32_t n);
void tne_tick(TnEngine *e);
// Let `cb` move data packets while a handshake's X25519 runs (null: off).
void tne_set_service(TnEngine *e, void (*cb)(void *), void *ctx);
// The loop calls this every turn, so a handshake's pause is measured from there.
inline void tne_served(TnEngine *e, uint32_t now_ms) { e->last_service = now_ms; }
// Choose the home relay (lowest STUN round trip) and connect. 0 or -1.
int  tne_pick_home(TnEngine *e);
// The endpoints to tell the control server about: "a.b.c.d:port" strings and types.
int  tne_endpoints(TnEngine *e, char eps[][24], int *types, int max);
// Send an ICMP echo to a tailnet address through the tunnel (tailnet ping).
int  tne_ping(TnEngine *e, uint32_t ip);
// Is a relay or direct path to this peer up right now? For `status`.
const char *tne_path_name(TnEngine *e, const TnPeer *p, char *buf, int cap);
uint64_t tne_tai_secs(TnEngine *e);

// Exposed for the tests.
int  tne_wg_initiation(TnEngine *e, TnSess *s, const uint8_t peer_pub[32], uint8_t msg[148]);
uint32_t tn_crc32(const uint8_t *p, uint32_t n);

#endif
