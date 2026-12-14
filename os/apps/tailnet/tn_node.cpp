// A tailnet node (tn_node.h).
#include "tn_node.h"
#include "tn_crypto.h"
#include "rpc_app.h"

#include <stdio.h>
#include <string.h>

static uint32_t now() { return fw_millis(); }
static bool after(uint32_t t, uint32_t ref) { return (int32_t)(t - ref) > 0; }

static void hexkey(const uint8_t k[32], char out[65]) { tn_hex(k, 32, out); }

static bool unhex32(const char *s, uint8_t out[32]) {
    char buf[80];
    snprintf(buf, sizeof buf, "x:%s", s);
    return tn_parse_key(buf, "x:", out);
}

int tnn_set_url(TnNode *n, const char *url) {
    const char *h;
    bool https;
    if (!strncmp(url, "https://", 8)) { h = url + 8; https = true; }
    else if (!strncmp(url, "http://", 7)) { h = url + 7; https = false; }
    else return -1;
    char host[64];
    int i = 0;
    while (h[i] && h[i] != ':' && h[i] != '/' && i < (int)sizeof host - 1) { host[i] = h[i]; i++; }
    host[i] = 0;
    if (!i) return -1;
    unsigned port = 0;
    if (h[i] == ':') { for (int k = i + 1; h[k] >= '0' && h[k] <= '9'; k++) port = port * 10 + (unsigned)(h[k] - '0'); }
    snprintf(n->url, sizeof n->url, "%s%s%s%s", https ? "https://" : "http://", host,
             port ? ":" : "", "");
    if (port) { size_t l = strlen(n->url); snprintf(n->url + l, sizeof n->url - l, "%u", port); }
    snprintf(n->ctl.host, sizeof n->ctl.host, "%s", host);
    // An https server without a port is asked on port 80 first: the Noise layer
    // encrypts and authenticates, so the outer TLS is not needed, and it saves a
    // second TLS connection's memory (tailscale.com answers there). With a port,
    // that port and TLS are what the server offers.
    if (https && port) { n->ctl.port = (uint16_t)port; n->ctl.tls = true; }
    else if (https) { n->ctl.port = 80; n->ctl.tls = false; }
    else { n->ctl.port = (uint16_t)(port ? port : 80); n->ctl.tls = false; }
    n->plain_derp = !https;
    return 0;
}

void tnn_new_keys(TnNode *n) {
    tn_keygen(n->ctl.machine_priv);
    tn_x25519_base(n->ctl.machine_pub, n->ctl.machine_priv);
    tn_keygen(n->ctl.node_priv);
    tn_x25519_base(n->ctl.node_pub, n->ctl.node_priv);
    n->have_keys = true;
}

int tnn_save(TnNode *n) {
    char buf[600], a[65], b[65], c[65];
    hexkey(n->ctl.machine_priv, a);
    hexkey(n->ctl.node_priv, b);
    hexkey(n->ctl.server_pub, c);
    int len = snprintf(buf, sizeof buf, "machine=%s\nnode=%s\nserver=%s\nurl=%s\nhostname=%s\ntai=%lu\n",
                       a, b, c, n->url, n->ctl.hostname, (unsigned long)n->tai_saved);
    tn_wipe(a, sizeof a);
    tn_wipe(b, sizeof b);
    fw_mkdir(TN_STATE_DIR);
    int r = fw_file_write(TN_STATE_FILE, buf, (uint32_t)len);
    tn_wipe(buf, sizeof buf);
    return r < 0 ? -1 : 0;
}

int tnn_load(TnNode *n) {
    char buf[600];
    uint32_t got = fw_file_read(TN_STATE_FILE, buf, sizeof buf - 1);
    if (!got) return -1;
    buf[got] = 0;
    bool m = false, k = false, s = false;
    char *line = buf;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        char *eq = strchr(line, '=');
        if (eq) {
            *eq = 0;
            const char *v = eq + 1;
            if (!strcmp(line, "machine")) m = unhex32(v, n->ctl.machine_priv);
            else if (!strcmp(line, "node")) k = unhex32(v, n->ctl.node_priv);
            else if (!strcmp(line, "server")) s = unhex32(v, n->ctl.server_pub);
            else if (!strcmp(line, "url")) tnn_set_url(n, v);
            else if (!strcmp(line, "hostname")) snprintf(n->ctl.hostname, sizeof n->ctl.hostname, "%s", v);
            else if (!strcmp(line, "tai")) { uint64_t t = 0; for (const char *q = v; *q >= '0' && *q <= '9'; q++) t = t * 10 + (uint64_t)(*q - '0'); n->tai_saved = t; }
        }
        line = nl ? nl + 1 : nullptr;
    }
    tn_wipe(buf, sizeof buf);
    if (!m || !k || !s) return -1;
    tn_x25519_base(n->ctl.machine_pub, n->ctl.machine_priv);
    tn_x25519_base(n->ctl.node_pub, n->ctl.node_priv);
    n->have_keys = true;
    return 0;
}

int tnn_register(TnNode *n, const char *auth_key) {
    n->ctl.nm = &n->nm;
    int r = tnc_connect(&n->ctl, auth_key, nullptr);
    if (r == 0) tnc_close(&n->ctl);
    return r;
}

// Days from 1970-01-01 to a date (the proleptic Gregorian calendar).
static int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static void tai_start(TnNode *n) {
    uint64_t base = n->tai_saved + 1;
    struct FwTime t;
    if (fw_time_get(&t) && t.year >= 2024) {
        uint64_t wall = (uint64_t)(days_from_civil(t.year, (unsigned)t.month, (unsigned)t.day) * 86400 +
                                   t.hour * 3600 + t.minute * 60 + t.second);
        if (wall > base) base = wall;
    }
    n->eng.tai_base = base;
    n->eng.tai_ms0 = now();
    // Reserve an hour ahead, so a restart within it still starts later.
    n->tai_saved = base + 3600;
    tnn_save(n);
}

// The longest a part of the loop has taken, and which part: every packet waits
// behind it.
static void took(TnNode *n, const char *what, uint32_t since) {
    uint32_t d = now() - since;
    if (d > 50 && n->phase == TNP_RUNNING) {
        auto &r = n->slow[n->nslow % 6];
        r.at = now(); r.ms = d;
        snprintf(r.what, sizeof r.what, "%s", what);
        n->nslow++;
    }
    if (d <= n->loop_max_ms) return;
    n->loop_max_ms = d;
    n->loop_max_at = now();
    snprintf(n->loop_max_what, sizeof n->loop_max_what, "%s", what);
}

static void set_status(TnNode *n, const char *s) { snprintf(n->status, sizeof n->status, "%s", s); }

static void open_control(TnNode *n) {
    n->phase = TNP_STARTING;
    tnm_begin(&n->nm);
    int r = tnc_connect(&n->ctl, nullptr, nullptr);
    if (r == 0 && tnc_start_map(&n->ctl) == 0) {
        n->backoff = 0;
        n->map_ms = now();
        n->eng.endpoints_dirty = true;      // a new session: tell it where this node is
        set_status(n, "connected");
        return;
    }
    tnc_close(&n->ctl);
    if (r == 1) { n->phase = TNP_LOGIN; set_status(n, "the node needs to be logged in again: run 'sudo tailnet up --authkey <key>'"); }
    else { n->phase = TNP_RETRYING; set_status(n, n->ctl.err); }
    n->backoff = n->backoff ? (n->backoff * 2 > 60000 ? 60000 : n->backoff * 2) : 2000;
    n->retry_at = now() + n->backoff;
}

// MagicDNS: the firmware's resolver answers for every machine on the tailnet. The whole
// list each time (it replaces the last), and the firmware keeps it until the package
// ends. fw_dns_local_set is new in API 1.38, so an older firmware lacks the call and
// the package does not load there (its minos says so).
static void publish_names(TnNode *n) {
    static TnDnsName names[2 * (TN_MAX_PEERS + 1)];
    static_assert(sizeof(TnDnsName) == sizeof(FwDnsName), "the package's record is the firmware's");
    unsigned k = tnm_dns_names(&n->nm, names, sizeof names / sizeof names[0]);
    if (k > FW_DNS_LOCAL_MAX) k = FW_DNS_LOCAL_MAX;
    n->dns_rc = (int16_t)fw_dns_local_set((const FwDnsName *)names, k);
    n->dns_n = (uint16_t)k;
}

static void apply_map(TnNode *n) {
    uint32_t ch = n->nm.changed;
    n->nm.changed = 0;
    tne_netmap_changed(&n->eng, ch);
    if ((ch & TN_CHG_SELF) && n->nm.self_addr && !n->tun_open) {
        n->eng.self_ip = n->nm.self_addr;
        if (fw_tun_open(n->nm.self_addr, 10, TN_MTU) == 0) n->tun_open = true;
        else set_status(n, "could not open the tunnel interface");
    }
    if (ch & (TN_CHG_SELF | TN_CHG_PEERS | TN_CHG_DNS)) publish_names(n);
    if (!n->eng.home && n->nm.nregions) tne_pick_home(&n->eng);
    if (n->phase != TNP_RUNNING && n->nm.have_self) n->phase = TNP_RUNNING;
}

// Called from inside a handshake's X25519 (tne_set_service): move the data packets
// waiting on the UDP socket and the tunnel, so a rekey is not a third of a second
// with nothing moving. A buffer of its own: whatever the handshake came in on
// may still be in use by it.
static void service(void *ctx) {
    TnNode *n = (TnNode *)ctx;
    TnEngine *e = &n->eng;
    static uint8_t buf[TN_MTU + 64];
    for (int k = 0; k < 4 && e->udp >= 0; k++) {
        FwAddr from;
        int r = fw_udp_recv(e->udp, buf, sizeof buf, &from, 0);
        if (r <= 0) break;
        TnEp ep{from.ip, from.port};
        tne_udp_packet(e, buf, (uint32_t)r, &ep);
    }
    for (int k = 0; k < 4 && n->tun_open; k++) {
        int r = fw_tun_read(buf, sizeof buf, 0);
        if (r <= 0) break;
        tne_tun_packet(e, buf, (uint32_t)r);
    }
}

void tnn_run(TnNode *n) {
    TnEngine *e = &n->eng;
    n->ctl.nm = &n->nm;
    tnm_init(&n->nm);
    e->nm = &n->nm;
    memcpy(e->node_priv, n->ctl.node_priv, 32);
    memcpy(e->node_pub, n->ctl.node_pub, 32);
    // A disco key of its own every start, as Tailscale's client does.
    tn_keygen(e->disco_priv);
    tn_x25519_base(e->disco_pub, e->disco_priv);
    memcpy(n->ctl.disco_pub, e->disco_pub, 32);
    tne_init(e, &n->nm);
    tne_set_service(e, service, n);
    e->derp_tls = !n->plain_derp;
    e->home = 0;
    e->self_ip = 0;
    n->tun_open = false;
    n->started_ms = now();
    n->backoff = 0;
    n->retry_at = now();
    tai_start(n);

    n->heap_before = fw_heap_free();
    n->heap_up = n->heap_relay = 0;
    n->loop_max_ms = 0;
    // The UDP port: Tailscale's own, or the next ones up when it is taken.
    e->udp = -1;
    for (unsigned p = 41641; p < 41650 && e->udp < 0; p++) {
        e->udp = fw_udp_open(p);
        if (e->udp >= 0) e->udp_port = (uint16_t)p;
    }
    char ipbuf[24];
    TnPrefix lp;
    if (fw_net_ip(ipbuf, sizeof ipbuf) > 0 && tn_parse_prefix(ipbuf, &lp)) e->lan_ip = lp.ip;

    static uint8_t pkt[1600];
    while (!n->stop && !fw_task_should_stop()) {
        bool busy = false;
        uint32_t t = now();
        if (n->ctl.fd <= 0 && after(t, n->retry_at) && n->phase != TNP_LOGIN) open_control(n);
        t = now();
        if (n->ctl.fd > 0) {
            int r = tnc_poll(&n->ctl, 0);
            if (r < 0) {
                tnc_close(&n->ctl);
                set_status(n, n->ctl.err);
                n->phase = TNP_RETRYING;
                n->backoff = n->backoff ? (n->backoff * 2 > 60000 ? 60000 : n->backoff * 2) : 2000;
                n->retry_at = now() + n->backoff;
            } else if (r > 0 || n->nm.changed) {
                apply_map(n);
                busy = true;
            }
        }
        took(n, "control", t);
        t = now();
        for (int i = 0; i < 2; i++) {
            if (e->derp[i].fd > 0 && tnd_poll(&e->derp[i], 0) < 0) {
                snprintf(e->last_err, sizeof e->last_err, "relay %u: %s", e->derp[i].region, e->derp[i].err);
                e->derp_retry_at[i] = now() + 3000;
            }
        }
        // The radio going down (`wifi off`, a lost network) closes the socket and the
        // tunnel under us (netpkg_radio_down): both come back when they can.
        if ((e->udp < 0 || !n->tun_open) && after(t, n->reopen_at) && fw_net_connected()) {
            n->reopen_at = t + 3000;
            if (e->udp < 0) {
                e->udp = fw_udp_open(e->udp_port ? e->udp_port : 41641);
                if (e->udp >= 0) {
                    if (!e->udp_port) e->udp_port = 41641;
                    e->endpoints_dirty = true;
                }
                char ipb[24];
                TnPrefix lp2;
                if (fw_net_ip(ipb, sizeof ipb) > 0 && tn_parse_prefix(ipb, &lp2)) e->lan_ip = lp2.ip;
            }
            if (!n->tun_open && n->nm.self_addr && fw_tun_open(n->nm.self_addr, 10, TN_MTU) == 0) n->tun_open = true;
        }
        took(n, "relay", t);
        t = now();
        for (int k = 0; k < 8 && e->udp >= 0; k++) {
            FwAddr from;
            int r = fw_udp_recv(e->udp, pkt, sizeof pkt, &from, 0);
            if (r == -1) { fw_udp_close(e->udp); e->udp = -1; break; }
            if (r <= 0) break;
            TnEp ep{from.ip, from.port};
            tne_udp_packet(e, pkt, (uint32_t)r, &ep);
            busy = true;
        }
        took(n, "udp", t);
        t = now();
        for (int k = 0; k < 8 && n->tun_open; k++) {
            int r = fw_tun_read(pkt, sizeof pkt, 0);
            if (r == -1) { fw_tun_close(); n->tun_open = false; break; }
            if (r <= 0) break;
            tne_tun_packet(e, pkt, (uint32_t)r);
            busy = true;
        }
        took(n, "tunnel", t);
        t = now();
        if (n->ping_req) { tne_ping(e, n->ping_req); n->ping_req = 0; }
        tne_tick(e);
        took(n, "timers", t);
        tne_served(e, now());
        if (!n->heap_up && n->tun_open) n->heap_up = fw_heap_free();
        if (!n->heap_relay && tnd_ready(&e->derp[0])) n->heap_relay = fw_heap_free();
        if (e->endpoints_dirty && n->ctl.fd > 0 && n->phase == TNP_RUNNING) {
            char eps[4][24];
            const char *ptrs[4];
            int types[4];
            int ne = tne_endpoints(e, eps, types, 4);
            for (int i = 0; i < ne; i++) ptrs[i] = eps[i];
            n->ctl.home_derp = e->home;
            if (tnc_update(&n->ctl, ptrs, types, ne) == 0) { e->endpoints_dirty = false; n->updates_sent++; }
        }
        if (tne_tai_secs(e) + 600 > n->tai_saved) { n->tai_saved = tne_tai_secs(e) + 3600; tnn_save(n); }
        // 1 ms: a packet waits at most this long to be noticed. Each idle turn is
        // a handful of calls that answer from a flag (netpkg.cpp), so this is
        // cheap; at 3 ms a ping across the LAN measured 3 ms at best.
        if (!busy) fw_task_sleep_ms(1);
    }
    tne_set_service(e, nullptr, nullptr);
    tnc_close(&n->ctl);
    tnd_close(&e->derp[0]);
    tnd_close(&e->derp[1]);
    if (e->udp >= 0) fw_udp_close(e->udp);
    e->udp = -1;
    fw_dns_local_set(nullptr, 0);
    if (n->tun_open) fw_tun_close();
    n->tun_open = false;
    n->phase = TNP_STOPPED;
    set_status(n, "stopped");
}
