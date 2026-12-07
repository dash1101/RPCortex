// tailnet — join a Tailscale network (a tailnet).
//
//   sudo tailnet up --authkey <key> [--login-server <url>] [--hostname <name>]
//   sudo tailnet up                   reconnect with the stored node key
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

RPC_APP_VER_FLAGS("tailnet", "0.1", RPC_APP_F_ON_DEMAND);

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
    // 8 KB: the deepest path is a map message parsed inside an HTTP/2 frame
    // inside a Noise record, about 3 KB, and an X25519 under it.
    int pid = fw_task_spawn("tailnet", daemon_task, nullptr, 8192);
    if (pid < 0) { g_running = false; say("[!] tailnet: could not start its task"); return 1; }
    g_pid = pid;
    return 0;
}

static int cmd_up(int argc, char **argv) {
    const char *key = nullptr, *url = nullptr, *host = nullptr;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--authkey") && i + 1 < argc) key = argv[++i];
        else if (!strncmp(argv[i], "--authkey=", 10)) key = argv[i] + 10;
        else if (!strcmp(argv[i], "--login-server") && i + 1 < argc) url = argv[++i];
        else if (!strncmp(argv[i], "--login-server=", 15)) url = argv[i] + 15;
        else if (!strcmp(argv[i], "--hostname") && i + 1 < argc) host = argv[++i];
        else if (!strncmp(argv[i], "--hostname=", 11)) host = argv[i] + 11;
        else { say("usage: tailnet up [--authkey <key>] [--login-server <url>] [--hostname <name>]"); return 1; }
    }
    if (g_running) { say("[?] tailnet is already up; 'sudo tailnet down' first to change it"); return 1; }
    if (!fw_net_connected()) { say("[!] tailnet: no network (join Wi-Fi first)"); return 1; }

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
        if (tnn_set_url(n, want_url) < 0) { say("[!] tailnet: the login server must be an http:// or https:// URL"); return 1; }
        if (new_server || !n->have_keys) tnn_new_keys(n);
        char err[128];
        fw_printf("[:] tailnet: asking %s for its key\n", n->url);
        if (tnc_fetch_server_key(n->url, n->ctl.server_pub, err, sizeof err) < 0) { fw_printf("[!] tailnet: %s\n", err); return 1; }
        fw_printf("[:] tailnet: registering as %s\n", n->ctl.hostname);
        int r = tnn_register(n, key);
        if (r == 1) {
            // No key, or one that needs a person: they log in at the URL; the
            // server answers the follow-up once they have.
            fw_printf("[:] To log in, visit: %s\n", n->ctl.auth_url);
            say("[:] Waiting (Ctrl+C to give up)...");
            char followup[160];
            snprintf(followup, sizeof followup, "%s", n->ctl.auth_url);
            n->ctl.nm = &n->nm;
            r = tnc_connect(&n->ctl, nullptr, followup);
            tnc_close(&n->ctl);
        }
        if (r != 0) { fw_printf("[!] tailnet: %s\n", n->ctl.err[0] ? n->ctl.err : "not authorized"); return 1; }
        if (tnn_save(n) < 0) { say("[!] tailnet: could not write /os/tailnet (run it with sudo)"); return 1; }
        say("[@] tailnet: registered");
    }
    if (start_daemon()) return 1;
    // Wait a little for an address, so `up` can say what it got.
    for (int i = 0; i < 100 && g_running && !g_node.nm.self_addr; i++) {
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

static int cmd_status() {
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
    for (auto &p : n->nm.peers) {
        if (!p.used) continue;
        char path[48];
        tn_fmt_ip(p.addr, ip);
        fw_printf("  %-15s %-28s %s%s\n", ip, p.name, tne_path_name(&n->eng, &p, path, sizeof path),
                  p.online ? "" : ", offline");
    }
    if (n->nm.dropped_peers) fw_printf("  (%lu peers did not fit)\n", (unsigned long)n->nm.dropped_peers);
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

static int tailnet_cmd(int argc, char **argv) {
    const char *sub = argc > 1 ? argv[1] : "status";
    if (!strcmp(sub, "up")) return cmd_up(argc, argv);
    if (!strcmp(sub, "down")) return cmd_down(false);
    if (!strcmp(sub, "logout")) return cmd_down(true);
    if (!strcmp(sub, "status")) return cmd_status();
    if (!strcmp(sub, "ip")) {
        if (!g_running || !g_node.nm.self_addr) { say("[!] tailnet: not up"); return 1; }
        char ip[16];
        tn_fmt_ip(g_node.nm.self_addr, ip);
        say(ip);
        return 0;
    }
    if (!strcmp(sub, "ping") && argc > 2) return cmd_ping(argv[2]);
    say("usage: tailnet up [--authkey <key>] [--login-server <url>] [--hostname <name>]");
    say("       tailnet status | ip | ping <ip|name> | down | logout");
    return 1;
}

extern "C" int app_main(int arg) {
    (void)arg;
    rpc_register_command("tailnet", "join a Tailscale network (up, status, ip, ping, down)", tailnet_cmd);
    return 0;
}
