// tailnet_wg_test — the data plane between two of its own engines, in one process.
//
// tailnet_interop proves WireGuard and DISCO against Tailscale's real client; this
// is the deterministic half: what must be REFUSED, which an interop run never
// shows. A replayed data packet, a replayed handshake, an initiation with a bad
// MAC, a packet from an address the peer does not own, a connection the packet
// filter does not allow. Each check counts what reached the other side's tunnel.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <deque>
#include <vector>

#include "../include/rpc_app.h"
#include "../apps/tailnet/tn_engine.h"
#include "../apps/tailnet/tn_crypto.h"

static int g_checks, g_fails;
static void ck(bool cond, const char *what) {
    g_checks++;
    if (!cond) { g_fails++; printf("  FAIL: %s\n", what); }
}

// --- the ABI the engine uses, routed between two engines ---------------------------

static uint32_t g_ms = 1000;
struct Wire { int to; std::vector<uint8_t> p; TnEp from; };
static std::deque<Wire> g_wire;
static std::vector<std::vector<uint8_t>> g_tun[2];   // what reached each side's device
static int g_sender;                                  // which engine is running now

static const uint32_t kAddr[2] = { 0x0a000001, 0x0a000002 };   // their UDP addresses

extern "C" {
uint32_t fw_millis(void) { return g_ms; }
void fw_random_bytes(void *b, unsigned n) { for (unsigned i = 0; i < n; i++) ((uint8_t *)b)[i] = (uint8_t)rand(); }
int fw_udp_send(int h, const FwAddr *to, const void *buf, unsigned len) {
    int dst = to->ip == kAddr[0] ? 0 : to->ip == kAddr[1] ? 1 : -1;
    if (dst < 0) return (int)len;                     // somewhere else: lost
    Wire w{dst, std::vector<uint8_t>((const uint8_t *)buf, (const uint8_t *)buf + len), {kAddr[h - 1], 41641}};
    g_wire.push_back(w);
    return (int)len;
}
int fw_udp_recv(int, void *, unsigned, FwAddr *, uint32_t) { return -2; }
int fw_tun_write(const void *p, unsigned n) {
    g_tun[g_sender].push_back(std::vector<uint8_t>((const uint8_t *)p, (const uint8_t *)p + n));
    return 0;
}
int fw_tcp_connect(const char *, unsigned, unsigned, uint32_t) { return -1; }
int fw_tcp_send(int, const void *, unsigned) { return -1; }
int fw_tcp_recv(int, void *, unsigned, uint32_t) { return -1; }
int fw_tcp_close(int) { return 0; }
int fw_net_resolve(const char *, char *, unsigned) { return -1; }
}

static TnNetmap g_nm[2];
static TnEngine g_e[2];

static void run(int max = 1000) {
    while (!g_wire.empty() && max--) {
        Wire w = g_wire.front();
        g_wire.pop_front();
        g_sender = w.to;
        tne_udp_packet(&g_e[w.to], w.p.data(), (uint32_t)w.p.size(), &w.from);
    }
}

// An IPv4 packet from `src` to `dst`: ICMP echo, or TCP with the given flags.
static std::vector<uint8_t> ip(uint32_t src, uint32_t dst, uint8_t proto, uint16_t dport, uint8_t tcpflags) {
    std::vector<uint8_t> p(40, 0);
    p[0] = 0x45; p[3] = 40; p[8] = 64; p[9] = proto;
    for (int i = 0; i < 4; i++) { p[12 + i] = (uint8_t)(src >> (24 - 8 * i)); p[16 + i] = (uint8_t)(dst >> (24 - 8 * i)); }
    if (proto == 1) p[20] = 8;
    if (proto == 6) { p[20] = 0x30; p[21] = 0x39; p[22] = (uint8_t)(dport >> 8); p[23] = (uint8_t)dport; p[32] = 0x50; p[33] = tcpflags; }
    return p;
}

int main() {
    uint8_t priv[2][32], pub[2][32];
    for (int i = 0; i < 2; i++) { tn_keygen(priv[i]); tn_x25519_base(pub[i], priv[i]); }
    const uint32_t tip[2] = { 0x64400001, 0x64400002 };
    for (int i = 0; i < 2; i++) {
        TnNetmap &m = g_nm[i];
        tnm_init(&m);
        m.self_addr = tip[i];
        TnPeer &p = m.peers[0];
        p.used = true; p.id = 10 + (uint64_t)(1 - i);
        memcpy(p.key, pub[1 - i], 32);
        p.addr = tip[1 - i];
        p.allowed[0] = { tip[1 - i], 32 }; p.nallowed = 1;
        p.eps[0] = { kAddr[1 - i], 41641 }; p.neps = 1;
        // B lets A in on TCP 22 only (and ICMP); A lets anything from B in.
        if (i == 1) {
            m.rules[0] = { { tip[0], 32 }, { tip[1], 32 }, 22, 22, TN_PROTO_TCP, 0 };
            m.rules[1] = { { tip[0], 32 }, { tip[1], 32 }, 0, 0, TN_PROTO_ICMP, 0 };
            m.nrules = 2;
        } else {
            m.rules[0] = { { 0, 0 }, { 0, 0 }, 0, 65535, TN_PROTO_TCP | TN_PROTO_UDP | TN_PROTO_ICMP, 0 };
            m.nrules = 1;
        }
        TnEngine &e = g_e[i];
        memset(&e, 0, sizeof e);
        memcpy(e.node_priv, priv[i], 32);
        memcpy(e.node_pub, pub[i], 32);
        tn_keygen(e.disco_priv);
        tn_x25519_base(e.disco_pub, e.disco_priv);
        tne_init(&e, &m);
        e.self_ip = tip[i];
        e.udp = i + 1;
        e.tai_base = 1000;
        e.tai_ms0 = g_ms;
        // No disco keys exchanged here: the direct path is given, as a pong would.
        e.paths[0].id = p.id;
        e.paths[0].best = p.eps[0];
        e.paths[0].best_until = 0x7fffffff;
    }

    // A pings B: A shakes hands, sends the packet; B's device gets it.
    auto echo = ip(tip[0], tip[1], 1, 0, 0);
    g_sender = 0;
    tne_tun_packet(&g_e[0], echo.data(), (uint32_t)echo.size());
    run();
    ck(g_e[0].hs_done == 1 && g_e[1].hs_done == 1, "a handshake completes, initiator and responder");
    ck(g_tun[1].size() == 1 && g_tun[1][0] == echo, "the queued packet arrives intact after the handshake");

    // B answers over the same keys.
    auto reply = ip(tip[1], tip[0], 1, 0, 0);
    reply[20] = 0;
    g_sender = 1;
    tne_tun_packet(&g_e[1], reply.data(), (uint32_t)reply.size());
    run();
    ck(g_tun[0].size() == 1, "the responder sends back on the session (after the first data confirmed it)");

    // A replayed data packet is refused.
    auto syn22 = ip(tip[0], tip[1], 6, 22, 0x02);
    g_sender = 0;
    tne_tun_packet(&g_e[0], syn22.data(), (uint32_t)syn22.size());
    ck(g_wire.size() == 1, "one data packet on the wire");
    Wire saved = g_wire.front();
    run();
    size_t before = g_tun[1].size();
    ck(before == 2, "a TCP SYN to port 22 is let in (the filter allows it)");
    g_wire.push_back(saved);
    run();
    ck(g_tun[1].size() == before, "the same packet again is a replay and is dropped");

    // The filter: a SYN to 23 is not.
    auto syn23 = ip(tip[0], tip[1], 6, 23, 0x02);
    g_sender = 0;
    tne_tun_packet(&g_e[0], syn23.data(), (uint32_t)syn23.size());
    run();
    ck(g_tun[1].size() == before && g_e[1].dropped_filter == 1, "a SYN to port 23 is refused by the filter");
    auto ack23 = ip(tip[0], tip[1], 6, 23, 0x10);
    tne_tun_packet(&g_e[0], ack23.data(), (uint32_t)ack23.size());
    run();
    ck(g_tun[1].size() == before + 1, "a packet of an existing connection (ACK) is let through to the stack");

    // A packet claiming a source the peer does not own.
    auto spoof = ip(0x64400063, tip[1], 1, 0, 0);
    g_e[0].nm->peers[0].allowed[0] = { 0x64400000, 24 };          // A routes 100.64.0.0/24 to B
    tne_tun_packet(&g_e[0], spoof.data(), (uint32_t)spoof.size());
    run();
    ck(g_tun[1].size() == before + 1 && g_e[1].dropped_noroute == 1, "a source address the peer does not own is dropped");

    // Handshake messages: a bad MAC, and a replayed initiation.
    TnSess *s = nullptr;
    for (auto &x : g_e[0].sess) if (x.used) s = &x;
    uint8_t init[148];
    g_ms += 1000;
    tne_wg_initiation(&g_e[0], s, pub[1], init);
    uint32_t hs = g_e[1].hs_done;
    uint8_t bad[148];
    memcpy(bad, init, 148);
    bad[120] ^= 1;
    g_wire.push_back({1, std::vector<uint8_t>(bad, bad + 148), {kAddr[0], 41641}});
    run();
    ck(g_e[1].hs_done == hs, "an initiation with a bad mac1 is ignored");
    g_wire.push_back({1, std::vector<uint8_t>(init, init + 148), {kAddr[0], 41641}});
    run();
    ck(g_e[1].hs_done == hs + 1, "the genuine one is answered");
    g_wire.push_back({1, std::vector<uint8_t>(init, init + 148), {kAddr[0], 41641}});
    run();
    ck(g_e[1].hs_done == hs + 1, "the same initiation again (an old timestamp) is ignored");

    // Rekey: two minutes on, the initiator shakes hands again while sending.
    uint32_t hs0 = g_e[0].hs_done;
    g_ms += 121000;
    tne_tun_packet(&g_e[0], echo.data(), (uint32_t)echo.size());
    run();
    ck(g_e[0].hs_done == hs0 + 1, "after REKEY_AFTER_TIME the initiator renews its keys");
    size_t n0 = g_tun[1].size();
    tne_tun_packet(&g_e[0], echo.data(), (uint32_t)echo.size());
    run();
    ck(g_tun[1].size() == n0 + 1, "and traffic carries on over the new keys");

    // A handshake's X25519s let data through (tne_set_service): B handles a new
    // initiation from A, and A's data packet, queued behind it, is delivered while
    // B's arithmetic runs; a second handshake message arriving then is put off.
    {
        g_ms += 1000;
        uint8_t init2[148];
        TnSess *sa = nullptr;
        for (auto &x : g_e[0].sess) if (x.used) sa = &x;
        tne_wg_initiation(&g_e[0], sa, pub[1], init2);
        auto data = ip(tip[0], tip[1], 1, 0, 0);
        g_sender = 0;
        tne_tun_packet(&g_e[0], data.data(), (uint32_t)data.size());
        Wire queued = g_wire.back();
        g_wire.clear();
        static Wire s_data;
        static uint8_t s_init[148];
        s_data = queued;
        memcpy(s_init, init2, 148);
        static int served_data, served_calls;
        served_data = served_calls = 0;
        tne_set_service(&g_e[1], [](void *) {
            served_calls++;
            if (served_calls == 1) {
                size_t before = g_tun[1].size();
                tne_udp_packet(&g_e[1], s_data.p.data(), (uint32_t)s_data.p.size(), &s_data.from);
                served_data = (int)(g_tun[1].size() - before);
                TnEp from{kAddr[0], 41641};
                tne_udp_packet(&g_e[1], s_init, 148, &from);       // a handshake meanwhile
            }
        }, nullptr);
        uint32_t hs1 = g_e[1].hs_done, busy0 = g_e[1].drop_busy, ran0 = g_e[1].deferred_ran;
        g_sender = 1;
        TnEp from{kAddr[0], 41641};
        tne_udp_packet(&g_e[1], init2, 148, &from);
        tne_set_service(&g_e[1], nullptr, nullptr);
        ck(served_calls >= 3, "the handshake's X25519s offered the data path several turns");
        ck(served_data == 1, "a data packet queued behind the handshake was delivered during it");
        ck(g_e[1].drop_busy == busy0, "a handshake message arriving then was not dropped");
        ck(g_e[1].deferred_ran == ran0 + 1 && g_e[1].hs_done == hs1 + 1,
           "it was handled once the first finished, in the same call (a replay of it here, so refused)");
        g_wire.clear();
        sa->hs.active = false;           // the responses it would have sent are not delivered here
        n0 += (size_t)served_data;
    }

    // The same when the X25519 running is B's own spare ephemeral key (tne_tick,
    // with the tunnel quiet): an initiation arriving in the middle of it is
    // answered in that tick, not five seconds later when A sends it again.
    {
        g_ms += 1000;
        uint8_t init3[148];
        TnSess *sa = nullptr;
        for (auto &x : g_e[0].sess) if (x.used) sa = &x;
        tne_wg_initiation(&g_e[0], sa, pub[1], init3);
        static uint8_t s_init3[148];
        memcpy(s_init3, init3, 148);
        static int calls;
        calls = 0;
        tne_set_service(&g_e[1], [](void *) {
            if (++calls == 1) {
                TnEp from{kAddr[0], 41641};
                tne_udp_packet(&g_e[1], s_init3, 148, &from);
            }
        }, nullptr);
        g_e[1].spare_ok = false;
        g_e[1].last_packet = g_ms - 1000;
        uint32_t hs1 = g_e[1].hs_done;
        size_t w = g_wire.size();
        g_sender = 1;
        tne_tick(&g_e[1]);
        tne_set_service(&g_e[1], nullptr, nullptr);
        bool answered = false;
        for (size_t k = w; k < g_wire.size(); k++) if (g_wire[k].p.size() == 92) answered = true;
        ck(calls >= 1, "the spare key's X25519 offered the data path a turn");
        ck(g_e[1].hs_done == hs1 + 1 && answered, "an initiation arriving during it was answered in the same tick");
        g_wire.clear();
        sa->hs.active = false;
    }

    // After REJECT_AFTER_TIME with no traffic, old keys are not used.
    g_ms += 200000;
    size_t w = g_wire.size();
    tne_tun_packet(&g_e[0], echo.data(), (uint32_t)echo.size());
    ck(g_wire.size() == w + 1 && g_wire.back().p.size() == 148, "keys past REJECT_AFTER_TIME are replaced by a handshake first");
    run();
    ck(g_tun[1].size() == n0 + 2, "and the packet waiting for it is delivered");

    printf("tailnet_wg_test: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
