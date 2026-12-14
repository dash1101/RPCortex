// tailnet — join a Tailscale network (a tailnet).
//
//   sudo tailnet up --authkey <key> [--login-server <url>] [--hostname <name>]
//   sudo tailnet up --authkey-file <file> ...   the same, the key read from a file
//   sudo tailnet up                   reconnect with the stored node key
//   sudo tailnet run                  the same, and stay until it stops (for a service)
//   tailnet status | ip | ping <ip>
//   sudo tailnet down | logout
//
// DESIGN.md is the reference. The node runs on a task of its own; these commands
// start it, stop it and read its state, which lives in this package's static data
// (shared, because a package stays loaded while a task it started runs).
#include "rpc_app.h"
#include "tn_node.h"
#include "tn_crypto.h"

#include <stdio.h>
#include <string.h>

RPC_APP_VER_FLAGS("tailnet", "0.3", RPC_APP_F_ON_DEMAND | RPC_APP_F_NO_HEAP);

#define DEFAULT_SERVER "https://controlplane.tailscale.com"

static TnNode g_node;
static volatile bool g_running;
static volatile int g_pid;

static int daemon_task(void *) {
    tnn_run(&g_node);
    g_running = false;
    return 0;
}

static void say(const char *s) { fw_printf("%s\n", s); }

static void default_names(TnNode *n) {
    char board[24] = {0};
    fw_board(board, sizeof board);
    if (!n->ctl.hostname[0]) {
        char h[32];
        int k = snprintf(h, sizeof h, "rpc-");
        for (int i = 0; board[i] && k < (int)sizeof h - 1; i++)
            if ((board[i] >= 'a' && board[i] <= 'z') || (board[i] >= '0' && board[i] <= '9')) h[k++] = board[i];
        h[k] = 0;
        snprintf(n->ctl.hostname, sizeof n->ctl.hostname, "%s", h);
    }
    snprintf(n->ctl.os_version, sizeof n->ctl.os_version, "RPCortex (%s)", board);
}

static int start_daemon() {
    g_node.stop = false;
    g_node.phase = TNP_STARTING;
    g_running = true;
    // The default stack: 3 KB of the package's own plus the 8 KB every package
    // stack carries for the firmware's side of its calls. Measured on a Pico 2 W
    // (`mpu`, "Package stack") on tailscale.com, TLS relay included: 4976 bytes at
    // the deepest, against the 16 KB that asking for 8 KB here used to cost.
    int pid = fw_task_spawn("tailnet", daemon_task, nullptr, 0);
    if (pid < 0) { g_running = false; say("[!] tailnet: could not start its task"); return 1; }
    g_pid = pid;
    return 0;
}

// A key on the command line can end up in the shell's history; one in a file
// (put in /tmp, which is emptied at every boot) does not.
static char g_keybuf[128];

static const char *key_from_file(const char *path) {
    uint32_t n = fw_file_read(path, g_keybuf, sizeof g_keybuf - 1);
    if (!n) return nullptr;
    g_keybuf[n] = 0;
    while (n && (g_keybuf[n - 1] == '\n' || g_keybuf[n - 1] == '\r' || g_keybuf[n - 1] == ' ')) g_keybuf[--n] = 0;
    return n ? g_keybuf : nullptr;
}

static int cmd_up(int argc, char **argv) {
    const char *key = nullptr, *url = nullptr, *host = nullptr;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--authkey") && i + 1 < argc) key = argv[++i];
        else if (!strncmp(argv[i], "--authkey=", 10)) key = argv[i] + 10;
        else if (!strcmp(argv[i], "--authkey-file") && i + 1 < argc) {
            if (!(key = key_from_file(argv[++i]))) { fw_printf("[!] tailnet: cannot read a key from %s\n", argv[i]); return 1; }
        }
        else if (!strcmp(argv[i], "--login-server") && i + 1 < argc) url = argv[++i];
        else if (!strncmp(argv[i], "--login-server=", 15)) url = argv[i] + 15;
        else if (!strcmp(argv[i], "--hostname") && i + 1 < argc) host = argv[++i];
        else if (!strncmp(argv[i], "--hostname=", 11)) host = argv[i] + 11;
        else { say("usage: tailnet up [--authkey <key> | --authkey-file <file>] [--login-server <url>] [--hostname <name>]"); return 1; }
    }
    if (g_running) { say("[?] tailnet is already up; 'sudo tailnet down' first to change it"); return 1; }
    // Registered already, the node can start before Wi-Fi has joined (a startup
    // line at boot) and connects when it does; registering needs the network now.
    bool online = fw_net_connected();
    if (online) {
        // The package calls it runs on are a firmware feature (`tunnel`), left out
        // of the Pico W's standard image: say so before anything is registered.
        int probe = fw_udp_open(0);
        if (probe < 0) {
            say("[!] tailnet: this firmware has no UDP for packages (the 'tunnel' feature; 'features' lists what it has)");
            return 1;
        }
        fw_udp_close(probe);
    }

    TnNode *n = &g_node;
    memset(n, 0, sizeof *n);
    bool stored = tnn_load(n) == 0;
    if (!stored && fw_file_exists(TN_STATE_FILE)) {
        say("[!] tailnet: cannot read its state; run it with sudo");
        return 1;
    }
    char want_url[128];
    snprintf(want_url, sizeof want_url, "%s", url ? url : (stored ? n->url : DEFAULT_SERVER));
    bool new_server = !stored || strcmp(want_url, n->url) != 0;
    if (host) snprintf(n->ctl.hostname, sizeof n->ctl.hostname, "%s", host);
    default_names(n);

    if (key || new_server) {
        if (!online) { say("[!] tailnet: no network (join Wi-Fi first)"); return 1; }
        if (tnn_set_url(n, want_url) < 0) { say("[!] tailnet: the login server must be an http:// or https:// URL"); return 1; }
        if (new_server || !n->have_keys) tnn_new_keys(n);
        char err[128];
        fw_printf("[:] tailnet: asking %s for its key\n", n->url);
        if (tnc_fetch_server_key(n->url, n->ctl.server_pub, err, sizeof err) < 0) {
            tn_wipe(g_keybuf, sizeof g_keybuf);
            fw_printf("[!] tailnet: %s\n", err);
            return 1;
        }
        fw_printf("[:] tailnet: registering as %s\n", n->ctl.hostname);
        int r = tnn_register(n, key);
        if (r == 1) {
            // No key, or one that needs a person: they log in at the URL; the
            // server answers the follow-up once they have.
            // DEVICE-UNCONFIRMED: the URL was seen (tailscale.com, from the PC);
            // the follow-up after a login has not been run.
            fw_printf("[:] To log in, visit: %s\n", n->ctl.auth_url);
            say("[:] Waiting (Ctrl+C to give up)...");
            char followup[160];
            snprintf(followup, sizeof followup, "%s", n->ctl.auth_url);
            n->ctl.nm = &n->nm;
            r = tnc_connect(&n->ctl, nullptr, followup);
            tnc_close(&n->ctl);
        }
        tn_wipe(g_keybuf, sizeof g_keybuf);
        if (r != 0) { fw_printf("[!] tailnet: %s\n", n->ctl.err[0] ? n->ctl.err : "not authorized"); return 1; }
        if (tnn_save(n) < 0) { say("[!] tailnet: could not write /os/tailnet (run it with sudo)"); return 1; }
        say("[@] tailnet: registered");
    }
    if (start_daemon()) return 1;
    // Wait a little for an address, so `up` can say what it got.
    for (int i = 0; online && i < 100 && g_running && !g_node.nm.self_addr; i++) {
        if (fw_task_should_stop()) break;
        fw_task_sleep_ms(100);
    }
    if (g_node.nm.self_addr) {
        char ip[16];
        tn_fmt_ip(g_node.nm.self_addr, ip);
        fw_printf("[@] tailnet: up as %s (%s)\n", ip, g_node.nm.self_name);
    } else {
        fw_printf("[?] tailnet: started; no address yet (%s). 'tailnet status' shows progress\n", g_node.status);
    }
    return 0;
}

static int cmd_down(bool forget) {
    if (g_running) {
        g_node.stop = true;
        for (int i = 0; i < 50 && g_running; i++) fw_task_sleep_ms(100);
        if (g_running) { say("[!] tailnet: its task did not stop"); return 1; }
    }
    if (forget) {
        if (fw_file_exists(TN_STATE_FILE) && fw_file_remove(TN_STATE_FILE) < 0) {
            say("[!] tailnet: could not remove /os/tailnet/state (run it with sudo)");
            return 1;
        }
        say("[@] tailnet: logged out; the next 'up' needs an auth key");
        return 0;
    }
    say("[@] tailnet: down");
    return 0;
}

static const char *phase_name(uint8_t p) {
    switch (p) {
    case TNP_STARTING: return "starting";
    case TNP_LOGIN:    return "needs login";
    case TNP_RUNNING:  return "running";
    case TNP_RETRYING: return "reconnecting";
    default:           return "stopped";
    }
}

static int cmd_status(bool verbose) {
    TnNode *n = &g_node;
    if (!g_running) { say("tailnet: down"); return 0; }
    char ip[16];
    tn_fmt_ip(n->nm.self_addr, ip);
    fw_printf("tailnet: %s, %s %s\n", phase_name(n->phase), n->nm.self_addr ? ip : "(no address)", n->nm.self_name);
    fw_printf("  control  %s (%s), %u map messages\n", n->url, n->ctl.fd > 0 ? "connected" : n->status, (unsigned)n->nm.messages);
    TnDerp *d = &n->eng.derp[0];
    fw_printf("  relay    region %u, %s\n", (unsigned)n->eng.home, tnd_ready(d) ? "connected" : (d->err[0] ? d->err : "not connected"));
    if (n->eng.stun_ep.ip) {
        tn_fmt_ip(n->eng.stun_ep.ip, ip);
        fw_printf("  public   %s:%u (STUN), UDP port %u\n", ip, (unsigned)n->eng.stun_ep.port, (unsigned)n->eng.udp_port);
    }
    fw_printf("  traffic  %lu in (%lu direct, %lu relay), %lu out; %lu refused by the filter\n",
              (unsigned long)n->eng.rx_wg, (unsigned long)n->eng.rx_direct, (unsigned long)n->eng.rx_derp,
              (unsigned long)n->eng.tx_wg, (unsigned long)n->eng.dropped_filter);
    if (n->eng.last_err[0]) fw_printf("  last     %s\n", n->eng.last_err);
    if (n->eng.last_refused[0]) fw_printf("  refused  %s (the tailnet's access rules)\n", n->eng.last_refused);
    for (auto &p : n->nm.peers) {
        if (!p.used) continue;
        char path[48];
        tn_fmt_ip(p.addr, ip);
        fw_printf("  %-15s %-28s %s%s\n", ip, p.name, tne_path_name(&n->eng, &p, path, sizeof path),
                  p.online ? "" : ", offline");
    }
    if (n->nm.dropped_peers) fw_printf("  (%lu peers did not fit)\n", (unsigned long)n->nm.dropped_peers);
    if (!verbose) return 0;
    TnEngine *e = &n->eng;
    fw_printf("  dns      MagicDNS %s (%u values in DNSConfig); %u names handed over, %d taken\n",
              n->nm.magic_dns ? "on" : "off", (unsigned)n->nm.dns_values, (unsigned)n->dns_n, (int)n->dns_rc);
    fw_printf("  memory   %lu KB free before it started, %lu with the tunnel up, %lu with the relay, %lu now\n",
              (unsigned long)(n->heap_before / 1024), (unsigned long)(n->heap_up / 1024),
              (unsigned long)(n->heap_relay / 1024), (unsigned long)(fw_heap_free() / 1024));
    fw_printf("  static   %lu bytes of state (node %lu)\n", (unsigned long)sizeof(g_node), (unsigned long)sizeof(g_node));
    fw_printf("  shakes   %lu done, %lu given up, slowest message %lu ms\n", (unsigned long)e->hs_done,
              (unsigned long)e->hs_failed, (unsigned long)e->hs_ms_max);
    fw_printf("  dropped  no keys %lu, replay %lu, decrypt %lu, handshake %lu, waiting %lu, no path %lu, busy %lu\n",
              (unsigned long)e->drop_nokey, (unsigned long)e->drop_replay, (unsigned long)e->drop_decrypt,
              (unsigned long)e->drop_hs, (unsigned long)e->drop_pending, (unsigned long)e->drop_nopath,
              (unsigned long)e->drop_busy);
    fw_printf("  served   the longest the data path waited during a handshake: %lu ms (%lu s ago); %lu put off till after one\n",
              (unsigned long)e->gap_max, (unsigned long)(e->gap_at ? (fw_millis() - e->gap_at) / 1000 : 0),
              (unsigned long)e->deferred_ran);
    fw_printf("  loop     longest turn %lu ms (%s, %lu s ago)\n", (unsigned long)n->loop_max_ms,
              n->loop_max_what[0] ? n->loop_max_what : "-", (unsigned long)((fw_millis() - n->loop_max_at) / 1000));
    for (int i = 0; i < 6 && i < n->nslow; i++) {
        auto &r = n->slow[(n->nslow - 1 - i) % 6];
        fw_printf("  slow     %lu ms in %s, %lu s ago\n", (unsigned long)r.ms, r.what,
                  (unsigned long)((fw_millis() - r.at) / 1000));
    }
    fw_printf("  map      %lu messages, %lu keep-alives, %lu endpoint updates; relay %lu in, %lu out\n",
              (unsigned long)n->nm.messages, (unsigned long)n->nm.keepalives, (unsigned long)n->updates_sent,
              (unsigned long)e->derp[0].rx_packets, (unsigned long)e->derp[0].tx_packets);
    return 0;
}

static int cmd_ping(const char *target) {
    if (!g_running || !g_node.nm.self_addr) { say("[!] tailnet: not up"); return 1; }
    TnPrefix p;
    if (!tn_parse_prefix(target, &p) || p.len != 32) {
        // A peer's name, or the start of one.
        p.ip = 0;
        for (auto &q : g_node.nm.peers)
            if (q.used && !strncmp(q.name, target, strlen(target))) { p.ip = q.addr; break; }
        if (!p.ip) { fw_printf("[!] tailnet: no peer called %s\n", target); return 1; }
    }
    g_node.eng.ping_rtt = -1;
    g_node.ping_req = p.ip;
    for (int i = 0; i < 100; i++) {
        if (g_node.eng.ping_rtt >= 0) {
            char ip[16];
            tn_fmt_ip(p.ip, ip);
            fw_printf("pong from %s in %ld ms (%s)\n", ip, (long)g_node.eng.ping_rtt, g_node.eng.ping_via);
            return 0;
        }
        if (fw_task_should_stop()) return 1;
        fw_task_sleep_ms(100);
    }
    say("no answer in 10 s");
    return 1;
}

// How fast this board does the cryptography, for DESIGN.md's figures.
static int cmd_bench() {
    uint8_t buf[1400 + 16];          // on the command's stack: nothing static for a bench
    uint8_t k[32], pub[32], out[32], nonce[12];
    tn_keygen(k);
    uint32_t t0 = fw_millis();
    for (int i = 0; i < 4; i++) tn_x25519_base(pub, k);
    uint32_t t1 = fw_millis();
    tn_nonce_le(nonce, 1);
    for (int i = 0; i < 100; i++) tn_aead_seal(buf, k, nonce, buf, 1400, nullptr, 0);
    uint32_t t2 = fw_millis();
    for (int i = 0; i < 100; i++) tn_blake2s(out, 32, nullptr, 0, buf, 1400);
    uint32_t t3 = fw_millis();
    // The cost of the firmware calls the loop makes per packet: one that only
    // looks (nothing waiting), and a datagram sent, which enters lwIP.
    uint32_t t4 = fw_millis();
    for (int i = 0; i < 2000; i++) fw_tun_read(buf, sizeof buf, 0);
    uint32_t t5 = fw_millis();
    int u = fw_udp_open(0);
    uint32_t t6 = fw_millis(), sent = 0;
    if (u >= 0) {
        FwAddr lo{0x7f000001u, 9, 0};
        for (int i = 0; i < 200; i++) sent += fw_udp_send(u, &lo, buf, 64) > 0;
        fw_udp_close(u);
    }
    uint32_t t7 = fw_millis();
    fw_printf("X25519             %lu ms each\n", (unsigned long)((t1 - t0) / 4));
    fw_printf("ChaCha20-Poly1305  %lu KB/s (1400-byte packets)\n", (unsigned long)(t2 > t1 ? 140000UL / (t2 - t1) : 0));
    fw_printf("BLAKE2s            %lu KB/s\n", (unsigned long)(t3 > t2 ? 140000UL / (t3 - t2) : 0));
    fw_printf("a call that looks  %lu us (2000 calls)\n", (unsigned long)((t5 - t4) * 1000 / 2000));
    if (sent) fw_printf("a datagram sent    %lu us (%lu of 200)\n", (unsigned long)((t7 - t6) * 1000 / 200), (unsigned long)sent);
    return 0;
}

static int tailnet_cmd(int argc, char **argv) {
    const char *sub = argc > 1 ? argv[1] : "status";
    if (!strcmp(sub, "up")) return cmd_up(argc, argv);
    if (!strcmp(sub, "run")) {
        // `up`, then stay until the node stops: the form for a service, which
        // starts a command again when it returns.
        // At boot a service starts before Wi-Fi has joined: wait for it rather
        // than fail and be restarted until it has.
        while (!fw_net_connected()) {
            if (fw_task_should_stop()) return 0;
            fw_task_sleep_ms(1000);
        }
        if (!g_running && cmd_up(argc, argv) != 0) return 1;
        while (g_running) {
            if (fw_task_should_stop()) { cmd_down(false); return 0; }
            fw_task_sleep_ms(500);
        }
        return 1;
    }
    if (!strcmp(sub, "down")) return cmd_down(false);
    if (!strcmp(sub, "logout")) return cmd_down(true);
    if (!strcmp(sub, "status")) return cmd_status(argc > 2 && !strcmp(argv[2], "-v"));
    if (!strcmp(sub, "ip")) {
        if (!g_running || !g_node.nm.self_addr) { say("[!] tailnet: not up"); return 1; }
        char ip[16];
        tn_fmt_ip(g_node.nm.self_addr, ip);
        say(ip);
        return 0;
    }
    if (!strcmp(sub, "ping") && argc > 2) return cmd_ping(argv[2]);
    if (!strcmp(sub, "bench")) return cmd_bench();
    say("usage: tailnet up [--authkey <key>] [--login-server <url>] [--hostname <name>]");
    say("       tailnet run ...      (the same as up, and stays: for 'sudo service add tailnet run')");
    say("       tailnet status [-v] | ip | ping <ip|name> | bench | down | logout");
    return 1;
}

extern "C" int app_main(int arg) {
    (void)arg;
    rpc_register_command("tailnet", "join a Tailscale network (up, status, ip, ping, down)", tailnet_cmd);
    return 0;
}
