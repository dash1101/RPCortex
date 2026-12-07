// The data plane (tn_engine.h).
//
// WireGuard follows the WireGuard paper (Donenfeld, "WireGuard: Next Generation
// Kernel Network Tunnel", section 5) as wireguard-go implements it; DISCO follows
// tailscale.com/disco/disco.go and wgengine/magicsock/endpoint.go; STUN follows
// tailscale.com/net/stun (a binding request with SOFTWARE "tailnode" and a
// FINGERPRINT, which Tailscale's STUN servers require).
#include "tn_engine.h"
#include "tn_crypto.h"
#include "rpc_app.h"

#include <stdio.h>
#include <string.h>

static uint32_t now() { return fw_millis(); }
static bool after(uint32_t t, uint32_t ref) { return (int32_t)(t - ref) > 0; }

static void put_le32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

uint32_t tn_crc32(const uint8_t *p, uint32_t n) {
    uint32_t c = 0xffffffffu;
    for (uint32_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

// --- WireGuard -----------------------------------------------------------------------

static uint8_t g_ci[32], g_hi0[32];        // HASH(CONSTRUCTION), HASH(Ci || IDENTIFIER)

static void hash2(uint8_t out[32], const uint8_t *a, uint32_t an, const uint8_t *b, uint32_t bn) {
    TnBlake2s s;
    tn_blake2s_init(&s, 32, nullptr, 0);
    tn_blake2s_update(&s, a, an);
    tn_blake2s_update(&s, b, bn);
    tn_blake2s_final(&s, out);
}

static void mac1(uint8_t out[16], const uint8_t key[32], const uint8_t *msg, uint32_t n) {
    tn_blake2s(out, 16, key, 32, msg, n);
}

static void mac1_key(uint8_t out[32], const uint8_t pub[32]) {
    hash2(out, (const uint8_t *)"mac1----", 8, pub, 32);
}

static const uint8_t kZero12[12] = {0};

uint64_t tne_tai_secs(TnEngine *e) {
    return e->tai_base + (now() - e->tai_ms0) / 1000;
}

static void tai64n(TnEngine *e, uint8_t out[12]) {
    uint32_t el = now() - e->tai_ms0;
    uint64_t s = e->tai_base + el / 1000;
    // Nanoseconds from the millisecond clock: always rising within a second, and
    // whole seconds rise across restarts (tailnet.cpp keeps the high-water mark).
    uint32_t ns = (el % 1000) * 1000000u;
    uint64_t label = 0x400000000000000aull + s;
    for (int i = 0; i < 8; i++) out[i] = (uint8_t)(label >> (56 - 8 * i));
    out[8] = (uint8_t)(ns >> 24); out[9] = (uint8_t)(ns >> 16); out[10] = (uint8_t)(ns >> 8); out[11] = (uint8_t)ns;
    e->tai_last_sec = (uint32_t)s;
}

static uint32_t new_index(TnEngine *e) {
    for (;;) {
        uint32_t v;
        fw_random_bytes(&v, 4);
        if (!v) continue;
        bool used = false;
        for (auto &s : e->sess)
            if (s.used && (s.cur.local == v || s.prev.local == v || s.next.local == v || s.hs.local == v)) used = true;
        if (!used) return v;
    }
}

static TnSess *sess_find(TnEngine *e, const uint8_t key[32]) {
    for (auto &s : e->sess) if (s.used && !memcmp(s.key, key, 32)) return &s;
    return nullptr;
}

static TnSess *sess_get(TnEngine *e, const uint8_t key[32]) {
    TnSess *s = sess_find(e, key);
    if (s) return s;
    TnSess *lru = nullptr;
    for (auto &x : e->sess) {
        if (!x.used) { lru = &x; break; }
        if (!lru || after(lru->last_used, x.last_used)) lru = &x;
    }
    memset(lru, 0, sizeof *lru);
    lru->used = true;
    memcpy(lru->key, key, 32);
    lru->last_used = now();
    return lru;
}

// X25519 is about 110 ms in a package built for the Cortex-M0+, and a handshake
// stops every packet while it runs. Two of the four a handshake needs are taken
// off that path: the static-static one is the same for every handshake with a
// peer and is kept with its session, and a fresh ephemeral key is made ahead of
// time, while nothing is happening (tne_tick).
static bool static_dh(TnEngine *e, TnSess *s, const uint8_t pub[32], uint8_t out[32]) {
    if (!s->ss_ok) {
        if (tn_x25519(s->ss, e->node_priv, pub) < 0) return false;
        s->ss_ok = true;
    }
    memcpy(out, s->ss, 32);
    return true;
}

static void take_ephemeral(TnEngine *e, uint8_t priv[32], uint8_t pub[32]) {
    if (e->spare_ok) {
        memcpy(priv, e->spare_e, 32);
        memcpy(pub, e->spare_pub, 32);
        tn_wipe(e->spare_e, 32);
        e->spare_ok = false;
        return;
    }
    tn_keygen(priv);
    tn_x25519_base(pub, priv);
}

int tne_wg_initiation(TnEngine *e, TnSess *s, const uint8_t peer_pub[32], uint8_t msg[148]) {
    TnHandshake &hs = s->hs;
    uint8_t k[32], epub[32], dh[32], ts[12];
    memcpy(hs.ck, g_ci, 32);
    hash2(hs.h, g_hi0, 32, peer_pub, 32);
    take_ephemeral(e, hs.e, epub);
    memset(msg, 0, 148);
    msg[0] = 1;
    hs.local = new_index(e);
    put_le32(msg + 4, hs.local);
    memcpy(msg + 8, epub, 32);
    tn_hkdf(hs.ck, nullptr, nullptr, hs.ck, epub, 32);
    hash2(hs.h, hs.h, 32, epub, 32);
    if (tn_x25519(dh, hs.e, peer_pub) < 0) return -1;
    tn_hkdf(hs.ck, k, nullptr, hs.ck, dh, 32);
    tn_aead_seal(msg + 40, k, kZero12, e->node_pub, 32, hs.h, 32);
    hash2(hs.h, hs.h, 32, msg + 40, 48);
    if (!static_dh(e, s, peer_pub, dh)) return -1;
    tn_hkdf(hs.ck, k, nullptr, hs.ck, dh, 32);
    tai64n(e, ts);
    tn_aead_seal(msg + 88, k, kZero12, ts, 12, hs.h, 32);
    hash2(hs.h, hs.h, 32, msg + 88, 28);
    uint8_t mk[32];
    mac1_key(mk, peer_pub);
    mac1(msg + 116, mk, msg, 116);
    hs.active = true;
    hs.sent = now();
    tn_wipe(k, 32); tn_wipe(dh, 32);
    return 0;
}

static void keypair_from(TnKeypair *kp, const uint8_t ck[32], bool initiator, uint32_t local, uint32_t remote) {
    memset(kp, 0, sizeof *kp);
    if (initiator) tn_hkdf(kp->send, kp->recv, nullptr, ck, nullptr, 0);
    else tn_hkdf(kp->recv, kp->send, nullptr, ck, nullptr, 0);
    kp->valid = true;
    kp->initiator = initiator;
    kp->confirmed = initiator;
    kp->local = local;
    kp->remote = remote;
    kp->created = now();
}

// The replay window (RFC 6479's idea, 128 counters wide): bit i set means
// counter top-i has been received.
static bool replay_check(const TnKeypair *kp, uint64_t n) {
    if (n >= (1ull << 60)) return false;
    if (!kp->any || n > kp->top) return true;
    uint64_t back = kp->top - n;
    if (back >= 128) return false;
    return back < 64 ? !((kp->wlo >> back) & 1) : !((kp->whi >> (back - 64)) & 1);
}

// Only after the packet decrypted, so a forged counter cannot move the window.
static void replay_mark(TnKeypair *kp, uint64_t n) {
    if (!kp->any) { kp->any = true; kp->top = n; kp->wlo = 1; kp->whi = 0; return; }
    if (n > kp->top) {
        uint64_t s = n - kp->top;
        if (s >= 128) { kp->wlo = kp->whi = 0; }
        else if (s >= 64) { kp->whi = kp->wlo << (s - 64); kp->wlo = 0; }
        else { kp->whi = (kp->whi << s) | (kp->wlo >> (64 - s)); kp->wlo <<= s; }
        kp->wlo |= 1;
        kp->top = n;
        return;
    }
    uint64_t back = kp->top - n;
    if (back < 64) kp->wlo |= 1ull << back;
    else if (back < 128) kp->whi |= 1ull << (back - 64);
}

// --- paths: which way a packet to a peer goes --------------------------------------

static int peer_index(TnEngine *e, const TnPeer *p) { return (int)(p - e->nm->peers); }

static TnPath *path_find(TnEngine *e, const TnPeer *p) {
    for (auto &t : e->paths) if (t.id && t.id == p->id) return &t;
    return nullptr;
}

static TnPath *path_of(TnEngine *e, const TnPeer *p) {
    TnPath *t = path_find(e, p);
    if (!t) {
        t = &e->paths[0];
        for (auto &x : e->paths) {
            if (!x.id) { t = &x; break; }
            if (after(t->last_use, x.last_use)) t = &x;
        }
        memset(t, 0, sizeof *t);
        t->id = p->id;
    }
    t->last_use = now();
    if (p->has_disco && (!t->kvalid || memcmp(t->disco_pub, p->disco, 32))) {
        memcpy(t->disco_pub, p->disco, 32);
        t->kvalid = tn_box_beforenm(t->disco_k, p->disco, e->disco_priv) == 0;
        t->best_until = 0;
    }
    return t;
}

static TnDerp *derp_for(TnEngine *e, uint16_t region, bool connect) {
    if (e->derp[0].fd > 0 && e->derp[0].region == region) return &e->derp[0];
    if (e->derp[1].fd > 0 && e->derp[1].region == region) return &e->derp[1];
    if (!connect || !region) return nullptr;
    // Another region: the second connection is (re)pointed at it.
    // DEVICE-UNCONFIRMED: on the board every peer either shared its home region
    // or went direct, so this connection has only run on the PC.
    if (!after(now(), e->derp_retry_at[1]) && e->derp[1].region == region) return nullptr;
    TnRegion *r = tnm_region(e->nm, region);
    if (!r) return nullptr;
    if (tnd_open(&e->derp[1], r->host, r->derp_port ? r->derp_port : (e->derp_tls ? 443 : 80),
                 e->derp_tls, region, false) < 0) {
        e->derp_retry_at[1] = now() + 10000;
        snprintf(e->last_err, sizeof e->last_err, "relay %u: %s", region, e->derp[1].err);
        return nullptr;
    }
    return &e->derp[1];
}

// Send bytes to a peer: directly when a path is confirmed, through its home relay otherwise.
// pkt has TND_HEADROOM writable bytes before it (the relay frame is built there).
static void send_to_peer(TnEngine *e, TnPeer *p, uint8_t *pkt, uint32_t n, bool via_derp_only = false) {
    TnPath *t = path_of(e, p);
    if (!via_derp_only && after(t->best_until, now())) {
        FwAddr a{t->best.ip, t->best.port, 0};
        if (fw_udp_send(e->udp, &a, pkt, n) >= 0) { e->tx_direct++; return; }
    }
    // No new relay connection from inside the service hook: opening one is a TLS
    // handshake of up to ten seconds.
    TnDerp *d = derp_for(e, p->derp, !e->servicing);
    if (d && tnd_ready(d) && tnd_send(d, p->key, pkt, n) == 0) { e->tx_derp++; return; }
    e->drop_nopath++;
}

// --- messages put off while an X25519 lets traffic through --------------------------------
//
// A handshake or disco message that arrives during the service hook is kept (one;
// a second is dropped and counted as busy) and handled as soon as the X25519 that
// was running has finished: dropping it made the peer wait five seconds to send
// it again, which with no keys yet (a start, keys past 180 s) was an outage.
static void defer(TnEngine *e, const uint8_t *m, uint32_t n, const TnEp *from, int slot,
                  const uint8_t *dsrc, bool disco) {
    TnDeferred &d = e->deferred;
    if (d.used || n > sizeof d.m) { e->drop_busy++; return; }
    d.used = true;
    d.disco = disco;
    d.n = (uint16_t)n;
    memcpy(d.m, m, n);
    d.has_from = from != nullptr;
    if (from) d.from = *from;
    d.slot = slot;
    if (dsrc) memcpy(d.dsrc, dsrc, 32);
}

static void disco_receive(TnEngine *e, const uint8_t *pkt, uint32_t n, const TnEp *from,
                          int derp_slot, const uint8_t *derp_src);
static void wg_receive(TnEngine *e, uint8_t *m, uint32_t n, const TnEp *from, int slot, const uint8_t *dsrc);

static void run_deferred(TnEngine *e) {
    for (int k = 0; k < 4 && e->deferred.used && !e->servicing; k++) {
        TnDeferred d = e->deferred;
        e->deferred.used = false;
        e->deferred_ran++;
        if (d.disco) disco_receive(e, d.m, d.n, d.has_from ? &d.from : nullptr, d.slot, d.dsrc);
        else wg_receive(e, d.m, d.n, d.has_from ? &d.from : nullptr, d.slot, d.dsrc);
    }
}

// --- DISCO -----------------------------------------------------------------------------

static const uint8_t kDiscoMagic[6] = { 'T', 'S', 0xf0, 0x9f, 0x92, 0xac };

static int disco_seal(TnEngine *e, TnPath *t, const uint8_t *msg, uint32_t n, uint8_t *out) {
    memcpy(out, kDiscoMagic, 6);
    memcpy(out + 6, e->disco_pub, 32);
    fw_random_bytes(out + 38, 24);
    tn_box_seal(out + 62, msg, n, out + 38, t->disco_k);
    return (int)(62 + 16 + n);
}

static void ep_to16(const TnEp &ep, uint8_t out[18]) {
    memset(out, 0, 10);
    out[10] = out[11] = 0xff;
    out[12] = (uint8_t)(ep.ip >> 24); out[13] = (uint8_t)(ep.ip >> 16); out[14] = (uint8_t)(ep.ip >> 8); out[15] = (uint8_t)ep.ip;
    out[16] = (uint8_t)(ep.port >> 8); out[17] = (uint8_t)ep.port;
}

static bool ep_from16(const uint8_t *p, TnEp *ep) {
    static const uint8_t v4[12] = { 0,0,0,0,0,0,0,0,0,0,0xff,0xff };
    if (memcmp(p, v4, 12)) return false;
    ep->ip = be32(p + 12);
    ep->port = be16(p + 16);
    return true;
}

// A ping to `ep`, or through the relay when ep is null.
static void disco_ping(TnEngine *e, TnPeer *p, TnPath *t, const TnEp *ep) {
    if (!t->kvalid) return;
    uint8_t msg[2 + 12 + 32], raw[TND_HEADROOM + 160];
    uint8_t *out = raw + TND_HEADROOM;
    msg[0] = 1; msg[1] = 0;
    fw_random_bytes(msg + 2, 12);
    memcpy(msg + 14, e->node_pub, 32);
    int n = disco_seal(e, t, msg, sizeof msg, out);
    TnPing *slot = &t->pings[0];
    for (auto &pg : t->pings) if (!pg.at || after(now(), pg.at + 5000)) { slot = &pg; break; }
    memcpy(slot->tx, msg + 2, 12);
    slot->at = now();
    slot->via_derp = ep == nullptr;
    if (ep) {
        slot->ep = *ep;
        FwAddr a{ep->ip, ep->port, 0};
        fw_udp_send(e->udp, &a, out, (unsigned)n);
    } else {
        TnDerp *d = derp_for(e, p->derp, true);
        if (d && tnd_ready(d)) tnd_send(d, p->key, out, (uint32_t)n);
    }
}

static void disco_call_me_maybe(TnEngine *e, TnPeer *p, TnPath *t) {
    char eps[4][24];
    int types[4];
    int n = tne_endpoints(e, eps, types, 4);
    uint8_t msg[2 + 18 * 4], raw[TND_HEADROOM + 200];
    uint8_t *out = raw + TND_HEADROOM;
    msg[0] = 3; msg[1] = 0;
    int k = 0;
    for (int i = 0; i < n; i++) {
        TnEp ep;
        if (tn_parse_ep(eps[i], &ep)) ep_to16(ep, msg + 2 + 18 * k++);
    }
    if (!k || !t->kvalid) return;
    int len = disco_seal(e, t, msg, (uint32_t)(2 + 18 * k), out);
    TnDerp *d = derp_for(e, p->derp, true);
    if (d && tnd_ready(d)) tnd_send(d, p->key, out, (uint32_t)len);
    t->last_cmm = now();
}

static void add_cand(TnPath *t, const TnEp &ep) {
    for (int i = 0; i < t->ncand; i++) if (t->cand[i].ip == ep.ip && t->cand[i].port == ep.port) return;
    if (t->ncand < TN_MAX_EPS + 2) t->cand[t->ncand++] = ep;
}

// Ping every endpoint the peer has (and any learned from CallMeMaybe or a ping).
static void discover(TnEngine *e, TnPeer *p, TnPath *t) {
    if (!t->kvalid || !after(now(), t->last_ping_round + 5000)) return;
    t->last_ping_round = now();
    for (int i = 0; i < p->neps; i++) add_cand(t, p->eps[i]);
    if (after(t->best_until, now())) { disco_ping(e, p, t, &t->best); return; }
    for (int i = 0; i < t->ncand; i++) disco_ping(e, p, t, &t->cand[i]);
    if (!t->last_cmm || after(now(), t->last_cmm + 30000)) disco_call_me_maybe(e, p, t);
}

static void disco_receive(TnEngine *e, const uint8_t *pkt, uint32_t n, const TnEp *from,
                          int derp_slot, const uint8_t *derp_src) {
    if (n < 62 + 16 + 2) return;
    if (e->servicing) { defer(e, pkt, n, from, derp_slot, derp_src, true); return; }   // may need an X25519
    TnPeer *p = tnm_peer_by_disco(e->nm, pkt + 6);
    if (!p) return;
    TnPath *t = path_of(e, p);
    if (!t->kvalid) return;
    uint8_t msg[160];
    uint32_t mn = n - 62 - 16;
    if (mn > sizeof msg) return;
    if (tn_box_open(msg, pkt + 62, n - 62, pkt + 38, t->disco_k) < 0) return;
    if (mn < 2) return;
    uint8_t type = msg[0];
    if (type == 1 && mn >= 14) {                          // Ping: answer with where it came from
        uint8_t pong[2 + 12 + 18], raw[TND_HEADROOM + 120];
        uint8_t *out = raw + TND_HEADROOM;
        pong[0] = 2; pong[1] = 0;
        memcpy(pong + 2, msg + 2, 12);
        TnEp src = from ? *from : TnEp{0x7f030328u, (uint16_t)(derp_slot >= 0 ? e->derp[derp_slot].region : 0)};  // 127.3.3.40:region
        ep_to16(src, pong + 14);
        int len = disco_seal(e, t, pong, sizeof pong, out);
        if (from) {
            FwAddr a{from->ip, from->port, 0};
            fw_udp_send(e->udp, &a, out, (unsigned)len);
            add_cand(t, *from);
            // A ping straight from the peer: try the same way back.
            if (!after(t->best_until, now())) disco_ping(e, p, t, from);
        } else if (derp_slot >= 0) {
            tnd_send(&e->derp[derp_slot], derp_src, out, (uint32_t)len);
        }
        t->active_until = now() + 45000;
    } else if (type == 2 && mn >= 2 + 12 + 18) {          // Pong: a path works
        for (auto &pg : t->pings) {
            if (!pg.at || memcmp(pg.tx, msg + 2, 12)) continue;
            if (!pg.via_derp && from) {
                t->best = pg.ep;
                t->best_until = now() + 6500;
                t->best_rtt_ms = now() - pg.at;
            }
            pg.at = 0;
        }
    } else if (type == 3) {                               // CallMeMaybe: its endpoints, ping them
        for (uint32_t off = 2; off + 18 <= mn; off += 18) {
            TnEp ep;
            if (ep_from16(msg + off, &ep)) add_cand(t, ep);
        }
        t->last_ping_round = 0;
        t->active_until = now() + 45000;
        discover(e, p, t);
    }
}

// --- WireGuard messages in ---------------------------------------------------------------

static void send_keepalive(TnEngine *e, TnPeer *p, TnSess *s);
static void flush_pending(TnEngine *e, TnPeer *p, TnSess *s);
static void wg_send_data(TnEngine *e, TnPeer *p, TnSess *s, const uint8_t *pt, uint32_t n);

static void handle_initiation(TnEngine *e, uint8_t *m, uint32_t n, const TnEp *from, int slot, const uint8_t *dsrc) {
    if (n != 148) return;
    uint8_t mc[16];
    mac1(mc, e->mac1_key, m, 116);
    if (!tn_ct_eq(mc, m + 116, 16)) { e->drop_hs++; return; }
    uint8_t ck[32], h[32], k[32], dh[32], spub[32], ts[12];
    memcpy(ck, g_ci, 32);
    hash2(h, g_hi0, 32, e->node_pub, 32);
    const uint8_t *ei = m + 8;
    tn_hkdf(ck, nullptr, nullptr, ck, ei, 32);
    hash2(h, h, 32, ei, 32);
    if (tn_x25519(dh, e->node_priv, ei) < 0) return;
    tn_hkdf(ck, k, nullptr, ck, dh, 32);
    if (tn_aead_open(spub, k, kZero12, m + 40, 48, h, 32) < 0) return;
    hash2(h, h, 32, m + 40, 48);
    TnPeer *p = tnm_peer_by_key(e->nm, spub);
    if (!p) { e->drop_hs++; return; }                     // not in the map: not ours to talk to
    TnSess *s = sess_get(e, spub);
    if (!static_dh(e, s, spub, dh)) return;
    tn_hkdf(ck, k, nullptr, ck, dh, 32);
    if (tn_aead_open(ts, k, kZero12, m + 88, 28, h, 32) < 0) return;
    hash2(h, h, 32, m + 88, 28);
    if (memcmp(ts, s->last_ts, 12) <= 0) { e->drop_hs++; return; }   // a replayed initiation
    memcpy(s->last_ts, ts, 12);

    // The response.
    uint8_t rraw[TND_HEADROOM + 92], er[32], erpub[32], t[32];
    uint8_t *r = rraw + TND_HEADROOM;
    memset(r, 0, 92);
    r[0] = 2;
    uint32_t local = new_index(e);
    put_le32(r + 4, local);
    memcpy(r + 8, m + 4, 4);
    take_ephemeral(e, er, erpub);
    memcpy(r + 12, erpub, 32);
    tn_hkdf(ck, nullptr, nullptr, ck, erpub, 32);
    hash2(h, h, 32, erpub, 32);
    if (tn_x25519(dh, er, ei) < 0) return;
    tn_hkdf(ck, nullptr, nullptr, ck, dh, 32);
    if (tn_x25519(dh, er, spub) < 0) return;
    tn_hkdf(ck, nullptr, nullptr, ck, dh, 32);
    static const uint8_t psk[32] = {0};
    tn_hkdf(ck, t, k, ck, psk, 32);
    hash2(h, h, 32, t, 32);
    tn_aead_seal(r + 44, k, kZero12, nullptr, 0, h, 32);
    uint8_t mk[32];
    mac1_key(mk, spub);
    mac1(r + 60, mk, r, 60);
    keypair_from(&s->next, ck, false, local, le32(m + 4));
    tn_wipe(er, 32); tn_wipe(dh, 32); tn_wipe(k, 32); tn_wipe(ck, 32);
    s->last_rx = now();
    s->handshakes++;
    e->hs_done++;
    if (from) {
        FwAddr a{from->ip, from->port, 0};
        fw_udp_send(e->udp, &a, r, 92);
    } else if (slot >= 0) {
        tnd_send(&e->derp[slot], dsrc, r, 92);
    }
}

static void handle_response(TnEngine *e, uint8_t *m, uint32_t n) {
    if (n != 92) return;
    uint32_t recv_idx = le32(m + 8);
    TnSess *s = nullptr;
    for (auto &x : e->sess) if (x.used && x.hs.active && x.hs.local == recv_idx) s = &x;
    if (!s) return;
    uint8_t mc[16];
    mac1(mc, e->mac1_key, m, 60);
    if (!tn_ct_eq(mc, m + 60, 16)) return;
    TnHandshake &hs = s->hs;
    uint8_t ck[32], h[32], k[32], t[32], dh[32];
    memcpy(ck, hs.ck, 32);
    memcpy(h, hs.h, 32);
    const uint8_t *er = m + 12;
    tn_hkdf(ck, nullptr, nullptr, ck, er, 32);
    hash2(h, h, 32, er, 32);
    if (tn_x25519(dh, hs.e, er) < 0) return;
    tn_hkdf(ck, nullptr, nullptr, ck, dh, 32);
    if (tn_x25519(dh, e->node_priv, er) < 0) return;
    tn_hkdf(ck, nullptr, nullptr, ck, dh, 32);
    static const uint8_t psk[32] = {0};
    tn_hkdf(ck, t, k, ck, psk, 32);
    hash2(h, h, 32, t, 32);
    uint8_t dummy[1];
    if (tn_aead_open(dummy, k, kZero12, m + 44, 16, h, 32) < 0) return;
    s->prev = s->cur;
    keypair_from(&s->cur, ck, true, hs.local, le32(m + 4));
    hs.active = false;
    tn_wipe(hs.e, 32); tn_wipe(ck, 32); tn_wipe(k, 32); tn_wipe(dh, 32);
    s->last_rx = now();
    s->handshakes++;
    e->hs_done++;
    TnPeer *p = tnm_peer_by_key(e->nm, s->key);
    if (!p) return;
    // Something must go first so the responder may send: queued data, or a keep-alive.
    bool had = false;
    for (auto &q : e->pending) if (q.used && q.peer == peer_index(e, p)) had = true;
    if (had) flush_pending(e, p, s);
    else send_keepalive(e, p, s);
}

// --- the filter, and what reaches the device --------------------------------------------

static bool flow_known(TnEngine *e, uint32_t ip, uint16_t lport, uint16_t rport) {
    for (auto &f : e->flows)
        if (f.until && after(f.until, now()) && f.ip == ip && f.lport == lport && f.rport == rport) return true;
    return false;
}

static void flow_note(TnEngine *e, uint32_t ip, uint16_t lport, uint16_t rport) {
    TnFlow *slot = &e->flows[0];
    for (auto &f : e->flows) {
        if (f.ip == ip && f.lport == lport && f.rport == rport) { slot = &f; break; }
        if (!f.until || after(now(), f.until)) slot = &f;
    }
    slot->ip = ip; slot->lport = lport; slot->rport = rport;
    slot->until = now() + 30000;
}

static void deliver(TnEngine *e, TnPeer *p, uint8_t *pkt, uint32_t n) {
    if (n < 20 || (pkt[0] >> 4) != 4) return;
    uint32_t ihl = (uint32_t)(pkt[0] & 15) * 4;
    uint32_t tot = be16(pkt + 2);
    if (ihl < 20 || tot < ihl || tot > n) return;
    uint32_t src = be32(pkt + 12), dst = be32(pkt + 16);
    // Cryptokey routing: a peer may only send from addresses it owns.
    bool owns = false;
    for (int i = 0; i < p->nallowed; i++) {
        uint32_t mask = p->allowed[i].len ? 0xffffffffu << (32 - p->allowed[i].len) : 0;
        if ((src & mask) == p->allowed[i].ip) owns = true;
    }
    if (!owns || dst != e->self_ip) { e->dropped_noroute++; return; }
    uint8_t proto = pkt[9];
    // TSMP (IP protocol 99) is Tailscale's own message protocol between nodes
    // (pings, disco-key advertisements around handshakes): nothing for the device's
    // IP stack, and not something the filter refused.
    if (proto == 99) return;
    const uint8_t *l4 = pkt + ihl;
    uint32_t l4n = tot - ihl;
    bool ok = false;
    if (proto == 1 && l4n >= 8) {
        if (l4[0] == 0) {                                  // an echo reply: ours?
            if (e->ping_ip == src && be16(l4 + 6) == e->ping_seq && e->ping_rtt < 0) {
                e->ping_rtt = (int32_t)(now() - e->ping_sent);
                TnPath *t = path_of(e, p);
                snprintf(e->ping_via, sizeof e->ping_via, "%s", after(t->best_until, now()) ? "direct" : "relay");
                return;
            }
            ok = true;
        } else {
            ok = tnm_allows(e->nm, src, dst, 1, 0) || l4[0] == 3 || l4[0] == 11;   // errors about our own traffic
        }
    } else if (proto == 6 && l4n >= 14) {
        bool syn_only = (l4[13] & 0x12) == 0x02;
        // A new connection needs the filter; anything else belongs to one already
        // open (the device's stack answers a stray one with a reset).
        ok = !syn_only || tnm_allows(e->nm, src, dst, 6, be16(l4 + 2));
    } else if (proto == 17 && l4n >= 8) {
        ok = tnm_allows(e->nm, src, dst, 17, be16(l4 + 2)) || flow_known(e, src, be16(l4 + 2), be16(l4));
    }
    if (!ok) {
        e->dropped_filter++;
        char a[16];
        tn_fmt_ip(src, a);
        snprintf(e->last_refused, sizeof e->last_refused, "proto %u from %s port %u", (unsigned)proto, a,
                 (proto == 6 || proto == 17) && l4n >= 4 ? (unsigned)be16(l4 + 2) : 0u);
        return;
    }
    fw_tun_write(pkt, tot);
}

static void handle_data(TnEngine *e, uint8_t *m, uint32_t n, const TnEp *from, int slot) {
    if (n < 32) return;
    uint32_t idx = le32(m + 4);
    TnSess *s = nullptr;
    TnKeypair *kp = nullptr;
    for (auto &x : e->sess) {
        if (!x.used) continue;
        if (x.cur.valid && x.cur.local == idx) { s = &x; kp = &x.cur; break; }
        if (x.next.valid && x.next.local == idx) { s = &x; kp = &x.next; break; }
        if (x.prev.valid && x.prev.local == idx) { s = &x; kp = &x.prev; break; }
    }
    if (!kp) { e->drop_nokey++; return; }
    if (after(now(), kp->created + 180000)) { e->drop_nokey++; return; }   // REJECT_AFTER_TIME
    uint64_t ctr = 0;
    for (int i = 7; i >= 0; i--) ctr = ctr << 8 | m[8 + i];
    if (!replay_check(kp, ctr)) { e->drop_replay++; return; }
    uint8_t nonce[12];
    tn_nonce_le(nonce, ctr);
    if (tn_aead_open(m + 16, kp->recv, nonce, m + 16, n - 16, nullptr, 0) < 0) { e->drop_decrypt++; return; }
    replay_mark(kp, ctr);
    if (kp == &s->next) {                                  // the initiator has the new keys: switch
        s->prev = s->cur;
        s->cur = s->next;
        s->cur.confirmed = true;
        memset(&s->next, 0, sizeof s->next);
        kp = &s->cur;
    }
    s->last_rx = now();
    s->last_used = now();
    e->rx_wg++;
    TnPeer *p = tnm_peer_by_key(e->nm, s->key);
    if (!p) return;
    TnPath *t = path_of(e, p);
    t->active_until = now() + 45000;
    if (from) {
        e->rx_direct++;
        // Authenticated traffic straight from the peer: that address works.
        t->best = *from;
        if (after(now() + 6500, t->best_until)) t->best_until = now() + 6500;
    } else {
        e->rx_derp++;
    }
    (void)slot;
    if (n - 32 > 0) deliver(e, p, m + 16, n - 32);
}

static void wg_receive(TnEngine *e, uint8_t *m, uint32_t n, const TnEp *from, int slot, const uint8_t *dsrc) {
    if (n < 4 || m[1] || m[2] || m[3]) return;
    // While a handshake's X25519 lets traffic through (service_hook), only data
    // is handled: another handshake would need an X25519 of its own. The peer
    // sends it again in five seconds.
    if (e->servicing && m[0] != 4) { defer(e, m, n, from, slot, dsrc, false); return; }
    uint32_t t0 = now();
    // A handshake message is copied off the receive buffer first: the traffic let
    // through during its X25519 is read into that same buffer.
    uint8_t hm[148];
    if ((m[0] == 1 && n == 148) || (m[0] == 2 && n == 92)) { memcpy(hm, m, n); m = hm; }
    switch (m[0]) {
    case 1: handle_initiation(e, m, n, from, slot, dsrc); break;
    case 2: handle_response(e, m, n); break;
    case 4: handle_data(e, m, n, from, slot); break;
    default: break;                                        // 3: a cookie reply, not answered
    }
    if (m[0] == 1 || m[0] == 2) {
        uint32_t took = now() - t0;
        if (took > e->hs_ms_max) e->hs_ms_max = took;
    }
}

// --- WireGuard messages out ---------------------------------------------------------------

static void start_handshake(TnEngine *e, TnPeer *p, TnSess *s) {
    if (s->hs.active && !after(now(), s->hs.sent + 5000)) return;    // REKEY_TIMEOUT
    if (s->hs.active && after(now(), s->hs.started + 90000)) {       // REKEY_ATTEMPT_TIME
        s->hs.active = false;
        e->hs_failed++;
        for (auto &q : e->pending) if (q.used && q.peer == peer_index(e, p)) q.used = false;
        return;
    }
    bool fresh = !s->hs.active;
    uint8_t mraw[TND_HEADROOM + 148];
    uint8_t *msg = mraw + TND_HEADROOM;
    if (tne_wg_initiation(e, s, p->key, msg) < 0) return;
    if (fresh) s->hs.started = now();
    send_to_peer(e, p, msg, 148);
    TnPath *t = path_of(e, p);
    t->active_until = now() + 45000;
    discover(e, p, t);
}

static void wg_send_data(TnEngine *e, TnPeer *p, TnSess *s, const uint8_t *pt, uint32_t n) {
    TnKeypair &kp = s->cur;
    static uint8_t raw[TND_HEADROOM + 16 + TN_MTU + 16 + 16];
    uint8_t *buf = raw + TND_HEADROOM;
    uint32_t padded = (n + 15) & ~15u;
    if (padded > TN_MTU) padded = n;
    buf[0] = 4; buf[1] = buf[2] = buf[3] = 0;
    put_le32(buf + 4, kp.remote);
    uint64_t c = kp.send_n++;
    for (int i = 0; i < 8; i++) buf[8 + i] = (uint8_t)(c >> (8 * i));
    if (n) memcpy(buf + 16, pt, n);
    memset(buf + 16 + n, 0, padded - n);
    uint8_t nonce[12];
    tn_nonce_le(nonce, c);
    tn_aead_seal(buf + 16, kp.send, nonce, buf + 16, padded, nullptr, 0);
    send_to_peer(e, p, buf, 16 + padded + 16);
    s->last_tx = now();
    s->last_used = now();
    e->tx_wg++;
}

static void send_keepalive(TnEngine *e, TnPeer *p, TnSess *s) {
    if (s->cur.valid && s->cur.confirmed) wg_send_data(e, p, s, nullptr, 0);
}

static bool keypair_usable(const TnKeypair &kp) {
    return kp.valid && kp.confirmed && !after(now(), kp.created + 180000) && kp.send_n < (1ull << 60);
}

static void flush_pending(TnEngine *e, TnPeer *p, TnSess *s) {
    for (auto &q : e->pending) {
        if (!q.used || q.peer != peer_index(e, p)) continue;
        wg_send_data(e, p, s, q.pkt, q.len);
        q.used = false;
    }
}

static void send_ip(TnEngine *e, uint8_t *pkt, uint32_t n) {
    if (n < 20 || (pkt[0] >> 4) != 4 || n > TN_MTU) return;
    uint32_t dst = be32(pkt + 16);
    TnPeer *p = tnm_peer_by_ip(e->nm, dst);
    if (!p) { e->dropped_noroute++; return; }
    uint32_t ihl = (uint32_t)(pkt[0] & 15) * 4;
    if (pkt[9] == 17 && n >= ihl + 8) flow_note(e, dst, be16(pkt + ihl), be16(pkt + ihl + 2));
    // During a handshake's X25519 (service_hook) nothing new is started: no session
    // made (that could reuse the one being shaken hands on), no handshake begun.
    TnSess *s = e->servicing ? sess_find(e, p->key) : sess_get(e, p->key);
    if (!s) { e->drop_busy++; return; }
    if (keypair_usable(s->cur)) {
        wg_send_data(e, p, s, pkt, n);
        // REKEY_AFTER_TIME: the initiator renews before the keys run out.
        if (s->cur.initiator && after(now(), s->cur.created + 120000) && !e->servicing) start_handshake(e, p, s);
        return;
    }
    // No keys yet: keep the packet (the newest two) and shake hands.
    TnPending *q = &e->pending[0];
    if (q->used) e->drop_pending++;                      // the older one waiting is given up
    for (auto &x : e->pending) if (!x.used) { q = &x; break; }
    q->used = true;
    q->peer = peer_index(e, p);
    q->len = (uint16_t)n;
    memcpy(q->pkt, pkt, n);
    if (!e->servicing) start_handshake(e, p, s);
}

// --- STUN -----------------------------------------------------------------------------------

static void stun_send(TnEngine *e, uint32_t ip, uint16_t port, uint8_t tx[12]) {
    uint8_t b[20 + 12 + 8];
    b[0] = 0x00; b[1] = 0x01;                       // binding request
    b[2] = 0; b[3] = 12 + 8;
    b[4] = 0x21; b[5] = 0x12; b[6] = 0xA4; b[7] = 0x42;
    fw_random_bytes(tx, 12);
    memcpy(b + 8, tx, 12);
    b[20] = 0x80; b[21] = 0x22; b[22] = 0; b[23] = 8;  // SOFTWARE "tailnode"
    memcpy(b + 24, "tailnode", 8);
    uint32_t fp = tn_crc32(b, 32) ^ 0x5354554eu;
    b[32] = 0x80; b[33] = 0x28; b[34] = 0; b[35] = 4;  // FINGERPRINT
    b[36] = (uint8_t)(fp >> 24); b[37] = (uint8_t)(fp >> 16); b[38] = (uint8_t)(fp >> 8); b[39] = (uint8_t)fp;
    FwAddr a{ip, port, 0};
    fw_udp_send(e->udp, &a, b, sizeof b);
}

// A binding response: the XOR-MAPPED-ADDRESS (or MAPPED-ADDRESS) for tx.
static bool stun_parse(const uint8_t *p, uint32_t n, const uint8_t tx[12], TnEp *out) {
    if (n < 20 || p[0] != 0x01 || p[1] != 0x01 || memcmp(p + 8, tx, 12)) return false;
    uint32_t len = be16(p + 2);
    if (20 + len > n) return false;
    for (uint32_t off = 20; off + 4 <= 20 + len;) {
        uint16_t type = be16(p + off), al = be16(p + off + 2);
        const uint8_t *a = p + off + 4;
        if (off + 4 + al > 20 + len) return false;
        if ((type == 0x0020 || type == 0x8020) && al >= 8 && a[1] == 1) {
            out->port = (uint16_t)(be16(a + 2) ^ 0x2112);
            out->ip = be32(a + 4) ^ 0x2112A442u;
            return true;
        }
        if (type == 0x0001 && al >= 8 && a[1] == 1) {
            out->port = be16(a + 2);
            out->ip = be32(a + 4);
            return true;
        }
        off += 4 + ((al + 3) & ~3u);
    }
    return false;
}

static uint32_t region_ip(TnRegion *r) {
    if (r->ipv4) return r->ipv4;
    char s[24];
    TnPrefix p;
    if (fw_net_resolve(r->host, s, sizeof s) > 0 && tn_parse_prefix(s, &p)) r->ipv4 = p.ip;
    return r->ipv4;
}

int tne_pick_home(TnEngine *e) {
    TnNetmap *m = e->nm;
    if (!m->nregions) return -1;
    // One STUN request to each region that relays, then the first answer wins.
    static uint8_t tx[TN_MAX_REGIONS][12];
    uint32_t start = now();
    int sent = 0;
    for (int i = 0; i < m->nregions; i++) {
        TnRegion *r = &m->regions[i];
        if (r->avoid || r->stun_port < 0 || !r->ipv4) continue;
        stun_send(e, r->ipv4, (uint16_t)(r->stun_port ? r->stun_port : 3478), tx[i]);
        sent++;
    }
    int best = -1;
    uint8_t buf[256];
    while (sent && best < 0 && !after(now(), start + 1500)) {
        FwAddr from;
        int n = fw_udp_recv(e->udp, buf, sizeof buf, &from, 50);
        if (n <= 0) continue;
        for (int i = 0; i < m->nregions && best < 0; i++) {
            TnEp ep;
            if (stun_parse(buf, (uint32_t)n, tx[i], &ep)) { best = i; e->stun_ep = ep; e->stun_ok_at = now(); }
        }
    }
    if (best < 0) {
        for (int i = 0; i < m->nregions; i++) if (!m->regions[i].avoid) { best = i; break; }
        if (best < 0) best = 0;
    }
    TnRegion *r = &m->regions[best];
    e->home = r->id;
    e->stun_ip = region_ip(r);
    e->stun_port = (uint16_t)(r->stun_port > 0 ? r->stun_port : 3478);
    if (r->stun_port < 0) e->stun_ip = 0;
    e->endpoints_dirty = true;
    if (tnd_open(&e->derp[0], r->host, r->derp_port ? r->derp_port : (e->derp_tls ? 443 : 80),
                 e->derp_tls, r->id, true) < 0) {
        snprintf(e->last_err, sizeof e->last_err, "home relay: %s", e->derp[0].err);
        e->derp_retry_at[0] = now() + 5000;
        return -1;
    }
    return 0;
}

int tne_endpoints(TnEngine *e, char eps[][24], int *types, int max) {
    int n = 0;
    char ip[16];
    if (e->stun_ep.ip && n < max) {
        tn_fmt_ip(e->stun_ep.ip, ip);
        snprintf(eps[n], 24, "%s:%u", ip, (unsigned)e->stun_ep.port);
        types[n++] = 2;                                   // EndpointSTUN
    }
    if (e->lan_ip && n < max && !(e->stun_ep.ip == e->lan_ip && e->stun_ep.port == e->udp_port)) {
        tn_fmt_ip(e->lan_ip, ip);
        snprintf(eps[n], 24, "%s:%u", ip, (unsigned)e->udp_port);
        types[n++] = 1;                                   // EndpointLocal
    }
    return n;
}

// --- the outside world calls these ----------------------------------------------------------

// The X25519 yield hook: serve data packets in the middle of a handshake's
// arithmetic (tn_crypto.h). Not re-entered, and the gap between two services is
// kept for `status -v`.
static void service_hook(void *ctx) {
    TnEngine *e = (TnEngine *)ctx;
    if (e->servicing || !e->service_cb) return;
    uint32_t t = fw_millis();
    if (e->last_service && t - e->last_service > e->gap_max) { e->gap_max = t - e->last_service; e->gap_at = t; }
    e->servicing = true;
    e->service_cb(e->service_ctx);
    e->servicing = false;
    e->last_service = fw_millis();
}

void tne_set_service(TnEngine *e, void (*cb)(void *), void *ctx) {
    e->service_cb = cb;
    e->service_ctx = ctx;
    tn_x25519_yield = cb ? service_hook : nullptr;
    tn_x25519_yield_ctx = cb ? e : nullptr;
}

void tne_init(TnEngine *e, TnNetmap *nm) {
    TnNetmap *keep = nm;
    // Everything but the keys and settings the caller filled in first.
    memset(e->sess, 0, sizeof e->sess);
    memset(e->paths, 0, sizeof e->paths);
    memset(e->pending, 0, sizeof e->pending);
    memset(e->flows, 0, sizeof e->flows);
    e->nm = keep;
    static const char cons[] = "Noise_IKpsk2_25519_ChaChaPoly_BLAKE2s";
    static const char ident[] = "WireGuard v1 zx2c4 Jason@zx2c4.com";
    tn_blake2s(g_ci, 32, nullptr, 0, cons, sizeof cons - 1);
    hash2(g_hi0, g_ci, 32, (const uint8_t *)ident, sizeof ident - 1);
    mac1_key(e->mac1_key, e->node_pub);
    e->ping_rtt = -1;
    for (int i = 0; i < 2; i++) { e->derp[i].node_priv = e->node_priv; e->derp[i].node_pub = e->node_pub; e->derp[i].slot = i; e->derp[i].ctx = e; }
    e->derp[0].on_recv = e->derp[1].on_recv = [](void *ctx, int slot, const uint8_t src[32], uint8_t *p, uint32_t n) {
        tne_derp_packet((TnEngine *)ctx, slot, src, p, n);
    };
}

void tne_netmap_changed(TnEngine *e, uint32_t what) {
    if (what & TN_CHG_PEERS) {
        // A session whose peer left the map is forgotten.
        for (auto &s : e->sess) if (s.used && !tnm_peer_by_key(e->nm, s.key)) s.used = false;
    }
    if (what & TN_CHG_SELF) e->self_ip = e->nm->self_addr;
}

void tne_tun_packet(TnEngine *e, uint8_t *pkt, uint32_t n) {
    e->last_packet = now();
    send_ip(e, pkt, n);
    run_deferred(e);
}

void tne_udp_packet(TnEngine *e, uint8_t *pkt, uint32_t n, const TnEp *from) {
    e->last_packet = now();
    if (n >= 20 && pkt[0] == 0x01 && pkt[1] == 0x01) {    // STUN answer
        TnEp ep;
        if (stun_parse(pkt, n, e->stun_tx, &ep)) {
            if (ep.ip != e->stun_ep.ip || ep.port != e->stun_ep.port) e->endpoints_dirty = true;
            e->stun_ep = ep;
            e->stun_ok_at = now();
        }
        return;
    }
    if (n >= 6 && !memcmp(pkt, kDiscoMagic, 6)) disco_receive(e, pkt, n, from, -1, nullptr);
    else wg_receive(e, pkt, n, from, -1, nullptr);
    run_deferred(e);
}

void tne_derp_packet(TnEngine *e, int slot, const uint8_t src[32], uint8_t *pkt, uint32_t n) {
    e->last_packet = now();
    if (n >= 6 && !memcmp(pkt, kDiscoMagic, 6)) disco_receive(e, pkt, n, nullptr, slot, src);
    else wg_receive(e, pkt, n, nullptr, slot, src);
    run_deferred(e);
}

int tne_ping(TnEngine *e, uint32_t ip) {
    if (!e->self_ip) return -1;
    uint8_t p[28 + 16];
    memset(p, 0, sizeof p);
    p[0] = 0x45; p[2] = 0; p[3] = sizeof p;
    p[8] = 64; p[9] = 1;
    p[12] = (uint8_t)(e->self_ip >> 24); p[13] = (uint8_t)(e->self_ip >> 16); p[14] = (uint8_t)(e->self_ip >> 8); p[15] = (uint8_t)e->self_ip;
    p[16] = (uint8_t)(ip >> 24); p[17] = (uint8_t)(ip >> 16); p[18] = (uint8_t)(ip >> 8); p[19] = (uint8_t)ip;
    uint32_t s = 0;
    for (int i = 0; i < 20; i += 2) s += (uint32_t)(p[i] << 8 | p[i + 1]);
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    p[10] = (uint8_t)(~s >> 8); p[11] = (uint8_t)~s;
    e->ping_seq++;
    p[20] = 8; p[24] = 0x52; p[25] = 0x50;              // id "RP"
    p[26] = (uint8_t)(e->ping_seq >> 8); p[27] = (uint8_t)e->ping_seq;
    memcpy(p + 28, "rpcortex tailnet", 16);
    s = 0;
    for (int i = 20; i < (int)sizeof p; i += 2) s += (uint32_t)(p[i] << 8 | p[i + 1]);
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    p[22] = (uint8_t)(~s >> 8); p[23] = (uint8_t)~s;
    e->ping_ip = ip;
    e->ping_sent = now();
    e->ping_rtt = -1;
    send_ip(e, p, sizeof p);
    return 0;
}

const char *tne_path_name(TnEngine *e, const TnPeer *p, char *buf, int cap) {
    TnPath *t = path_find(e, p);
    if (t && after(t->best_until, now())) {
        char ip[16];
        tn_fmt_ip(t->best.ip, ip);
        snprintf(buf, (size_t)cap, "direct %s:%u", ip, (unsigned)t->best.port);
    } else {
        snprintf(buf, (size_t)cap, "relay %u", (unsigned)p->derp);
    }
    return buf;
}

void tne_tick(TnEngine *e) {
    uint32_t t = now();
    // The next handshake's ephemeral key, made while the tunnel is quiet.
    if (!e->spare_ok && after(t, e->last_packet + 250)) {
        tn_keygen(e->spare_e);
        tn_x25519_base(e->spare_pub, e->spare_e);
        e->spare_ok = true;
        run_deferred(e);                 // a handshake that arrived during it
    }
    // Relays: the home one always, the other only while used.
    if (e->derp[0].fd <= 0 && e->home && after(t, e->derp_retry_at[0])) {
        TnRegion *r = tnm_region(e->nm, e->home);
        if (r && tnd_open(&e->derp[0], r->host, r->derp_port ? r->derp_port : (e->derp_tls ? 443 : 80),
                          e->derp_tls, r->id, true) < 0) {
            snprintf(e->last_err, sizeof e->last_err, "home relay: %s", e->derp[0].err);
            e->derp_retry_at[0] = t + 10000;
        }
    }
    if (e->derp[1].fd > 0 && after(t, e->derp[1].last_tx + 60000) && after(t, e->derp[1].last_rx + 60000))
        tnd_close(&e->derp[1]);
    // STUN every 25 seconds, for the endpoint the world sees.
    if (e->stun_ip && after(t, e->stun_sent + 25000)) {
        stun_send(e, e->stun_ip, e->stun_port, e->stun_tx);
        e->stun_sent = t;
    }
    for (auto &s : e->sess) {
        if (!s.used) continue;
        TnPeer *p = tnm_peer_by_key(e->nm, s.key);
        if (!p) { s.used = false; continue; }
        // A handshake that got no answer is sent again (and given up after 90 s).
        if (s.hs.active && after(t, s.hs.sent + 5000)) start_handshake(e, p, &s);
        // Passive keep-alive: data came in and nothing went out for 10 s.
        if (keypair_usable(s.cur) && after(s.last_rx, s.last_tx) && after(t, s.last_rx + 10000) &&
            !after(t, s.last_rx + 11000))
            send_keepalive(e, p, &s);
        TnPath *pt = path_of(e, p);
        // Heartbeat: while traffic flows, keep the direct path proven (every 3 s).
        if (after(pt->active_until, t) && pt->kvalid) {
            if (after(pt->best_until, t)) {
                if (after(t, pt->last_ping_round + 3000)) { pt->last_ping_round = t; disco_ping(e, p, pt, &pt->best); }
            } else {
                discover(e, p, pt);
            }
        }
    }
}
