// tailnet_interop — the tailnet package's node against a real Headscale and a real
// tailscaled, on this machine. Driven by tailnet_interop_test.sh, which starts both
// (each with its own state, ports and socket) and passes their details in the
// environment:
//
//   TAILNET_URL       the Headscale URL (plain HTTP, embedded DERP on the same port)
//   TAILNET_AUTHKEY   a pre-authorized key file
//   TAILNET_CLI       a shell command prefix for the peer's `tailscale` CLI
//   TAILNET_PEER_IP   the peer's tailnet address
//
// What it proves, in order: the node registers and reads the map; connects to the
// relay; a disco ping and ICMP both ways get through with every direct UDP packet
// dropped (so through the relay); then, with UDP let through, the path becomes
// direct and ICMP still gets through.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <thread>
#include <atomic>
#include <string>

#include "../include/rpc_app.h"
#include "../apps/tailnet/tn_node.h"
#include "../apps/tailnet/tn_crypto.h"

extern int g_host_udp_block;
extern int g_tun_echoes;
extern volatile int g_host_stop;

static int g_checks, g_fails;
static void ck(bool cond, const char *what) {
    g_checks++;
    printf("  %s: %s\n", cond ? "ok  " : "FAIL", what);
    fflush(stdout);
    if (!cond) g_fails++;
}

static TnNode g_node;

static std::string run(const std::string &cmd) {
    std::string out;
    FILE *p = popen((cmd + " 2>&1").c_str(), "r");
    if (!p) return out;
    char buf[512];
    while (fgets(buf, sizeof buf, p)) out += buf;
    pclose(p);
    return out;
}

static bool wait_for(int ms, bool (*cond)()) {
    for (int t = 0; t < ms; t += 100) { if (cond()) return true; usleep(100000); }
    return cond();
}

int main() {
    const char *url = getenv("TAILNET_URL"), *keyf = getenv("TAILNET_AUTHKEY"),
               *cli = getenv("TAILNET_CLI"), *peer = getenv("TAILNET_PEER_IP");
    if (!url || !keyf || !cli || !peer) { printf("SKIPPED: run from tailnet_interop_test.sh\n"); return 77; }
    char key[200] = {0};
    FILE *f = fopen(keyf, "r");
    if (!f || !fgets(key, sizeof key, f)) { printf("no auth key\n"); return 1; }
    fclose(f);
    key[strcspn(key, "\r\n")] = 0;

    TnNode *n = &g_node;
    ck(tnn_set_url(n, url) == 0, "the login URL parses");
    tnn_new_keys(n);
    snprintf(n->ctl.hostname, sizeof n->ctl.hostname, "interop");
    snprintf(n->ctl.os_version, sizeof n->ctl.os_version, "RPCortex host test");
    char err[128];
    ck(tnc_fetch_server_key(n->url, n->ctl.server_pub, err, sizeof err) == 0, "the server's Noise key is fetched");
    int r = tnn_register(n, key);
    if (r) printf("    register: %d %s\n", r, n->ctl.err);
    ck(r == 0, "register with the auth key: authorized");
    if (r) return 1;

    std::thread loop([n] { tnn_run(n); });

    ck(wait_for(10000, [] { return g_node.phase == TNP_RUNNING && g_node.nm.self_addr != 0; }),
       "the map arrives with this node's address");
    char ip[16];
    tn_fmt_ip(g_node.nm.self_addr, ip);
    printf("    this node is %s; %u map messages\n", ip, g_node.nm.messages);
    uint32_t peer_ip = 0;
    TnPrefix pp;
    if (tn_parse_prefix(peer, &pp)) peer_ip = pp.ip;
    ck(wait_for(5000, [] { for (auto &p : g_node.nm.peers) if (p.used && p.has_disco) return true; return false; }),
       "the peer is in the map, with its disco key");
    ck(wait_for(8000, [] { return tnd_ready(&g_node.eng.derp[0]); }), "the home relay connection is up");
    printf("    home relay %u, STUN sees %s\n", g_node.eng.home,
           g_node.eng.stun_ep.ip ? "an endpoint" : "nothing yet");

    // The peer learns of this node from its own map stream, a moment later, and of
    // its home relay only after this node has reported it (an endpoint update).
    bool known = false;
    for (int i = 0; i < 100 && !known; i++) {
        std::string js = run(std::string(cli) + " status --json");
        size_t at = js.find("\"HostName\": \"interop\"");
        known = at != std::string::npos && js.find("\"Relay\": \"test\"", at) != std::string::npos;
        if (!known) usleep(200000);
    }
    ck(known, "the peer's map lists this node and its home relay");

    // --- through the relay: every direct packet dropped except STUN answers.
    TnRegion *reg = tnm_region(&g_node.nm, g_node.eng.home);
    g_host_udp_block = reg && reg->stun_port > 0 ? reg->stun_port : 3478;
    std::string out = run(std::string(cli) + " ping -c 5 --until-direct=false " + ip);
    printf("    peer: %s", out.c_str());
    ck(out.find("via DERP") != std::string::npos, "the peer's disco ping is answered through the relay");
    int echoes0 = g_tun_echoes;
    out = run(std::string(cli) + " ping --icmp -c 3 " + ip);
    printf("    peer: %s", out.c_str());
    ck(g_tun_echoes > echoes0 && out.find("pong") != std::string::npos,
       "ICMP from the peer reaches the device and the reply goes back, through the relay");
    g_node.ping_req = peer_ip;
    ck(wait_for(5000, [] { return g_node.eng.ping_rtt >= 0; }), "ICMP from the device to the peer is answered");
    printf("    device ping: %d ms via %s\n", g_node.eng.ping_rtt, g_node.eng.ping_via);
    ck(!strcmp(g_node.eng.ping_via, "relay"), "... and that went through the relay");
    ck(g_node.eng.rx_direct == 0 && g_node.eng.rx_derp > 0, "nothing arrived directly while blocked");

    // --- direct: let UDP through and wait for the path to be proven.
    g_host_udp_block = 0;
    bool direct = false;
    for (int i = 0; i < 6 && !direct; i++) {
        out = run(std::string(cli) + " ping -c 5 " + ip);
        direct = out.find("via DERP") == std::string::npos && out.find("pong") != std::string::npos;
    }
    printf("    peer: %s", out.c_str());
    ck(direct, "the peer's disco ping goes direct once UDP is let through");
    echoes0 = g_tun_echoes;
    uint32_t direct0 = g_node.eng.rx_direct;
    out = run(std::string(cli) + " ping --icmp -c 3 " + ip);
    ck(g_tun_echoes > echoes0 && g_node.eng.rx_direct > direct0, "ICMP from the peer arrives directly and is answered");
    g_node.eng.ping_rtt = -1;
    g_node.ping_req = peer_ip;
    ck(wait_for(5000, [] { return g_node.eng.ping_rtt >= 0; }), "ICMP from the device is answered");
    printf("    device ping: %d ms via %s\n", g_node.eng.ping_rtt, g_node.eng.ping_via);
    ck(!strcmp(g_node.eng.ping_via, "direct"), "... directly");

    // The node's own view, as `tailnet status` reads it.
    for (auto &p : g_node.nm.peers) {
        if (!p.used) continue;
        char path[48];
        printf("    peer %s: %s\n", p.name, tne_path_name(&g_node.eng, &p, path, sizeof path));
    }
    g_node.stop = true;
    loop.join();
    ck(g_node.phase == TNP_STOPPED, "the loop stops when asked");
    printf("tailnet_interop: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
