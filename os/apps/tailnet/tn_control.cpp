// The control client (tn_control.h).
//
// Protocol references, all in tailscale.com (BSD-3-Clause):
//   control/controlhttp/client.go   the POST /ts2021 upgrade and its headers
//   control/controlbase/handshake.go   Noise IK, the 101- and 51-byte messages
//   control/controlbase/conn.go     records: 04, length (BE16), ciphertext; 4096 max
//   control/ts2021/conn.go          the early payload, ff ff ff 'T' 'S' + BE32 + JSON
//   control/tsp/{register,map}.go   the requests, and the map stream's LE32 framing
#include "tn_control.h"
#include "tn_crypto.h"
#include "tn_json.h"
#include "rpc_app.h"

#include <stdio.h>
#include <string.h>

#define REC_MAX   4096
#define PLAIN_MAX ((uint32_t)sizeof(((TnCtl *)0)->tbuf) - 3 - 16)

static uint32_t now_ms() { return fw_millis(); }

static void seterr(TnCtl *c, const char *a, const char *b = nullptr) {
    snprintf(c->err, sizeof c->err, "%s%s", a, b ? b : "");
}

int tn_b64(const uint8_t *in, int n, char *out, int cap) {
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int o = 0;
    for (int i = 0; i < n; i += 3) {
        if (o + 5 > cap) return -1;
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < n) v |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < n) v |= in[i + 2];
        out[o++] = t[(v >> 18) & 63];
        out[o++] = t[(v >> 12) & 63];
        out[o++] = i + 1 < n ? t[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? t[v & 63] : '=';
    }
    out[o] = 0;
    return o;
}

// --- Noise IK (controlbase/handshake.go) -------------------------------------------
//
// st: h (32) | ck (32) | ephemeral private key (32)

static void mix_hash(uint8_t h[32], const uint8_t *d, uint32_t n) {
    TnBlake2s s;
    tn_blake2s_init(&s, 32, nullptr, 0);
    tn_blake2s_update(&s, h, 32);
    tn_blake2s_update(&s, d, n);
    tn_blake2s_final(&s, h);
}

static int mix_dh(uint8_t ck[32], uint8_t k[32], const uint8_t priv[32], const uint8_t pub[32]) {
    uint8_t dh[32];
    int r = tn_x25519(dh, priv, pub);
    tn_hkdf(ck, k, nullptr, ck, dh, 32);
    tn_wipe(dh, 32);
    return r;
}

static const uint8_t kZeroNonce[12] = {0};

int tnc_noise_init(TnCtl *c, uint8_t msg[101], uint8_t st[96]) {
    uint8_t *h = st, *ck = st + 32, *e = st + 64, k[32], epub[32];
    static const char proto[] = "Noise_IK_25519_ChaChaPoly_BLAKE2s";
    tn_blake2s(h, 32, nullptr, 0, proto, sizeof proto - 1);
    memcpy(ck, h, 32);
    char prologue[40];
    int pl = snprintf(prologue, sizeof prologue, "Tailscale Control Protocol v%d", TN_CAPVER);
    mix_hash(h, (const uint8_t *)prologue, (uint32_t)pl);
    mix_hash(h, c->server_pub, 32);
    tn_keygen(e);
    tn_x25519_base(epub, e);
    msg[0] = (uint8_t)(TN_CAPVER >> 8); msg[1] = (uint8_t)TN_CAPVER;
    msg[2] = 1;
    msg[3] = 0; msg[4] = 96;
    memcpy(msg + 5, epub, 32);
    mix_hash(h, epub, 32);
    if (mix_dh(ck, k, e, c->server_pub) < 0) return -1;                    // es
    tn_aead_seal(msg + 37, k, kZeroNonce, c->machine_pub, 32, h, 32);
    mix_hash(h, msg + 37, 48);
    if (mix_dh(ck, k, c->machine_priv, c->server_pub) < 0) return -1;       // ss
    tn_aead_seal(msg + 85, k, kZeroNonce, nullptr, 0, h, 32);
    mix_hash(h, msg + 85, 16);
    tn_wipe(k, 32);
    return 0;
}

int tnc_noise_finish(TnCtl *c, const uint8_t resp[51], uint8_t st[96]) {
    uint8_t *h = st, *ck = st + 32, *e = st + 64, k[32];
    if (resp[0] != 2 || resp[1] != 0 || resp[2] != 48) return -1;
    mix_hash(h, resp + 3, 32);
    if (mix_dh(ck, k, e, resp + 3) < 0) return -1;                         // ee
    if (mix_dh(ck, k, c->machine_priv, resp + 3) < 0) return -1;           // se
    uint8_t dummy[1];
    if (tn_aead_open(dummy, k, kZeroNonce, resp + 35, 16, h, 32) < 0) return -1;
    mix_hash(h, resp + 35, 16);
    tn_hkdf(c->tx_k, c->rx_k, nullptr, ck, nullptr, 0);
    c->tx_n = c->rx_n = 0;
    tn_wipe(k, 32);
    tn_wipe(st, 96);
    return 0;
}

// --- records --------------------------------------------------------------------

static int send_all(TnCtl *c, const uint8_t *p, uint32_t n) {
    while (n) {
        int w = fw_tcp_send(c->fd, p, n);
        if (w <= 0) return -1;
        p += w; n -= (uint32_t)w;
    }
    return 0;
}

// tbuf holds a record in place: 3 bytes of header, the plaintext, room for the tag.
static int flush(TnCtl *c) {
    if (!c->tlen) return 0;
    uint8_t *rec = c->tbuf;
    rec[0] = 4;
    rec[1] = (uint8_t)((c->tlen + 16) >> 8);
    rec[2] = (uint8_t)(c->tlen + 16);
    uint8_t nonce[12];
    tn_nonce_be(nonce, c->tx_n++);
    tn_aead_seal(rec + 3, c->tx_k, nonce, rec + 3, c->tlen, nullptr, 0);
    int r = send_all(c, rec, 3 + c->tlen + 16);
    c->tlen = 0;
    return r;
}

static int noise_write(void *ctx, const uint8_t *p, uint32_t n) {
    TnCtl *c = (TnCtl *)ctx;
    while (n) {
        uint32_t k = PLAIN_MAX - c->tlen;
        if (k > n) k = n;
        memcpy(c->tbuf + 3 + c->tlen, p, k);
        c->tlen += k; p += k; n -= k;
        if (c->tlen == PLAIN_MAX && flush(c) < 0) return -1;
    }
    return 0;
}

// Plaintext from the server: the early payload first, then HTTP/2.
static bool plaintext(TnCtl *c, const uint8_t *p, uint32_t n) {
    while (n && c->ep_state != 2) {
        if (c->ep_state == 0) {
            uint32_t k = 9 - c->ep_n;
            if (k > n) k = n;
            memcpy(c->ep_hdr + c->ep_n, p, k);
            c->ep_n += k; p += k; n -= k;
            if (c->ep_n < 9) return true;
            if (memcmp(c->ep_hdr, "\xff\xff\xffTS", 5) != 0) {
                c->ep_state = 2;                       // no early payload: it was HTTP/2
                if (!tnh2_feed(&c->h2, c->ep_hdr, 9)) return false;
                break;
            }
            c->ep_n = ((uint32_t)c->ep_hdr[5] << 24) | ((uint32_t)c->ep_hdr[6] << 16) |
                      ((uint32_t)c->ep_hdr[7] << 8) | c->ep_hdr[8];
            c->ep_state = c->ep_n ? 1 : 2;
        } else {
            // The early payload is JSON with a node-key challenge; Tailscale's own
            // client does not answer it either, so it is read past.
            uint32_t k = c->ep_n < n ? c->ep_n : n;
            c->ep_n -= k; p += k; n -= k;
            if (!c->ep_n) c->ep_state = 2;
        }
    }
    if (n && !tnh2_feed(&c->h2, p, n)) return false;
    return flush(c) == 0;
}

// Take records out of rbuf. -1 on a bad record.
static int records(TnCtl *c, const uint8_t *in, uint32_t n) {
    while (n) {
        uint32_t need = c->rlen < 3 ? 3 : 3 + (((uint32_t)c->rbuf[1] << 8) | c->rbuf[2]);
        uint32_t k = need - c->rlen;
        if (k > n) k = n;
        memcpy(c->rbuf + c->rlen, in, k);
        c->rlen += k; in += k; n -= k;
        if (c->rlen == 3) {
            uint32_t len = ((uint32_t)c->rbuf[1] << 8) | c->rbuf[2];
            if (c->rbuf[0] != 4 || len < 16 || len > REC_MAX - 3) { seterr(c, "bad record from the control server"); return -1; }
            continue;
        }
        if (c->rlen < 3 || c->rlen < 3 + (((uint32_t)c->rbuf[1] << 8) | c->rbuf[2])) continue;
        uint32_t len = c->rlen - 3;
        uint8_t nonce[12];
        tn_nonce_be(nonce, c->rx_n++);
        if (tn_aead_open(c->rbuf + 3, c->rx_k, nonce, c->rbuf + 3, len, nullptr, 0) < 0) {
            seterr(c, "a record from the control server did not decrypt");
            return -1;
        }
        c->rlen = 0;
        if (!plaintext(c, c->rbuf + 3, len - 16)) { seterr(c, "HTTP/2 error from the control server"); return -1; }
    }
    return 0;
}

// --- HTTP/2 events ------------------------------------------------------------------

static void ev_headers(void *ctx, uint32_t stream, int status, bool end) {
    TnCtl *c = (TnCtl *)ctx;
    if (stream == c->reg_stream) { if (status) c->reg_status = status; if (end) c->reg_done = true; }
    else if (stream == c->map_stream) { if (status) c->map_status = status; if (end) c->map_ended = true; }
}

static void ev_data(void *ctx, uint32_t stream, const uint8_t *p, uint32_t n, bool end) {
    TnCtl *c = (TnCtl *)ctx;
    if (stream == c->reg_stream) {
        // Read as it arrives (the map's reader is free until the map starts);
        // only the first bytes are kept, for a refusal's message.
        uint32_t room = sizeof c->reg_snip - 1 - (c->reg_len < sizeof c->reg_snip ? c->reg_len : sizeof c->reg_snip - 1);
        uint32_t k = n < room ? n : room;
        if (k) memcpy(c->reg_snip + c->reg_len, p, k);
        c->reg_len += n;
        c->reg_snip[c->reg_len < sizeof c->reg_snip ? c->reg_len : sizeof c->reg_snip - 1] = 0;
        if (n) tnj_feed(&c->nm->js, (const char *)p, (int)n);
        if (end) c->reg_done = true;
        return;
    }
    if (stream != c->map_stream) return;          // an endpoint update's answer: not needed
    if (end) { c->map_ended = true; return; }
    if (c->map_status != 200) return;
    c->map_bytes += n;
    while (n) {
        if (c->mf_hlen < 4) {
            c->mf_hdr[c->mf_hlen++] = *p++; n--;
            if (c->mf_hlen == 4) {
                c->mf_left = (uint32_t)c->mf_hdr[0] | ((uint32_t)c->mf_hdr[1] << 8) |
                             ((uint32_t)c->mf_hdr[2] << 16) | ((uint32_t)c->mf_hdr[3] << 24);
                tnm_begin(c->nm);
                if (!c->mf_left) c->mf_hlen = 0;
            }
            continue;
        }
        uint32_t k = n < c->mf_left ? n : c->mf_left;
        tnm_feed(c->nm, (const char *)p, (int)k);
        p += k; n -= k; c->mf_left -= k;
        if (!c->mf_left) {
            tnm_end(c->nm);
            c->mf_hlen = 0;
        }
    }
}

static void ev_reset(void *ctx, uint32_t stream, uint32_t code) {
    TnCtl *c = (TnCtl *)ctx;
    if (stream == c->map_stream) c->map_ended = true;
    if (stream == c->reg_stream) c->reg_done = true;
    (void)code;
}

static void ev_goaway(void *ctx, uint32_t last, uint32_t code) {
    TnCtl *c = (TnCtl *)ctx;
    c->goaway = true;
    (void)last; (void)code;
}

// --- JSON building ----------------------------------------------------------------

// The one request body being built: register, the map request and an endpoint
// update are each built and sent before the next, all on the node's task.
static char g_body[1024];

struct Jb { char *p; uint32_t n, cap; bool over; };

static void jb_raw(Jb *b, const char *s) {
    uint32_t k = (uint32_t)strlen(s);
    if (b->n + k >= b->cap) { b->over = true; return; }
    memcpy(b->p + b->n, s, k);
    b->n += k;
    b->p[b->n] = 0;
}

static void jb_str(Jb *b, const char *s) {
    jb_raw(b, "\"");
    for (; *s; s++) {
        char e[8] = { *s, 0 };
        if (*s == '"' || *s == '\\') { e[0] = '\\'; e[1] = *s; e[2] = 0; }
        else if ((unsigned char)*s < 0x20) snprintf(e, sizeof e, "\\u%04x", (unsigned)(unsigned char)*s);
        jb_raw(b, e);
    }
    jb_raw(b, "\"");
}

static void jb_key(Jb *b, const char *prefix, const uint8_t k[32]) {
    char hex[65], s[80];
    tn_hex(k, 32, hex);
    snprintf(s, sizeof s, "\"%s%s\"", prefix, hex);
    jb_raw(b, s);
}

static void jb_hostinfo(TnCtl *c, Jb *b) {
    char num[16];
    jb_raw(b, "\"Hostinfo\":{\"IPNVersion\":\"1.92.0-rpcortex\",\"OS\":\"linux\",\"OSVersion\":");
    jb_str(b, c->os_version);
    jb_raw(b, ",\"GoArch\":\"arm\",\"Hostname\":");
    jb_str(b, c->hostname);
    if (c->home_derp) {
        snprintf(num, sizeof num, "%u", (unsigned)c->home_derp);
        jb_raw(b, ",\"NetInfo\":{\"PreferredDERP\":");
        jb_raw(b, num);
        jb_raw(b, "}");
    }
    jb_raw(b, "}");
}

// --- the connection ------------------------------------------------------------------

static int read_some(TnCtl *c, uint8_t *buf, uint32_t cap, uint32_t timeout_ms) {
    int r = fw_tcp_recv(c->fd, buf, cap, timeout_ms);
    if (r > 0) c->last_rx_ms = now_ms();
    return r;
}

void tnc_close(TnCtl *c) {
    if (c->fd > 0) fw_tcp_close(c->fd);
    c->fd = 0;
}

// Wait for a response on the register stream.
static int wait_register(TnCtl *c, uint32_t timeout_ms) {
    uint32_t start = now_ms();
    uint8_t buf[1024];
    while (!c->reg_done) {
        if (now_ms() - start > timeout_ms) { seterr(c, "no answer to the register request"); return -1; }
        if (fw_task_should_stop()) { seterr(c, "interrupted"); return -1; }
        int r = read_some(c, buf, sizeof buf, 500);
        if (r == -2) continue;
        if (r <= 0) { seterr(c, "the control server closed the connection"); return -1; }
        if (records(c, buf, (uint32_t)r) < 0) return -1;
    }
    return 0;
}

static void reg_value(TnJson *j, const char *key, TnjType t, const char *v, int) {
    TnCtl *c = (TnCtl *)j->ctx;
    if (j->depth != 1 || !key) return;
    if (!strcmp(key, "MachineAuthorized")) c->authorized = t == TNJ_TRUE;
    else if (!strcmp(key, "NodeKeyExpired")) c->key_expired = t == TNJ_TRUE;
    else if (!strcmp(key, "AuthURL")) snprintf(c->auth_url, sizeof c->auth_url, "%s", v);
    else if (!strcmp(key, "Error") && v[0]) snprintf(c->reg_err, sizeof c->reg_err, "%s", v);
}

static void reg_begin(TnCtl *c) {
    c->authorized = c->key_expired = false;
    c->auth_url[0] = 0;
    c->reg_err[0] = 0;
    c->reg_snip[0] = 0;
    c->reg_len = 0;
    TnJson *j = &c->nm->js;
    j->on_value = reg_value;
    j->on_container = nullptr;
    j->ctx = c;
    tnj_init(j);
}

static int read_register_answer(TnCtl *c) {
    if (c->reg_status != 200) {
        char s[100];
        snprintf(s, sizeof s, "register refused (HTTP %d): %.60s", c->reg_status, c->reg_snip);
        seterr(c, s);
        return -1;
    }
    if (!tnj_done(&c->nm->js)) { seterr(c, "the register answer was not JSON"); return -1; }
    if (c->reg_err[0]) { seterr(c, c->reg_err); return -1; }
    if (c->authorized && !c->key_expired) return 0;
    if (c->auth_url[0]) return 1;
    seterr(c, c->key_expired ? "the node key has expired: run 'tailnet up' with a new auth key"
                             : "not authorized: the auth key was refused or is needed");
    return -1;
}

int tnc_connect(TnCtl *c, const char *auth_key, const char *followup) {
    c->err[0] = 0;
    c->rlen = c->tlen = 0;
    c->ep_state = 0; c->ep_n = 0;
    c->reg_stream = c->map_stream = c->upd_stream = 0;
    c->reg_status = 0; c->reg_done = false; c->reg_len = 0;
    c->map_status = 0; c->mf_hlen = 0; c->mf_left = 0; c->map_ended = false; c->goaway = false;
    c->map_bytes = 0;

    c->last_rx_ms = now_ms();
    c->fd = fw_tcp_connect(c->host, c->port, c->tls ? FW_TCP_TLS : 0, 10000);
    if (c->fd <= 0) { c->fd = 0; seterr(c, "could not connect to the control server ", c->host); return -1; }

    uint8_t init[101], st[96];
    if (tnc_noise_init(c, init, st) < 0) { seterr(c, "bad control server key"); tnc_close(c); return -1; }
    char b64[160], req[512];
    tn_b64(init, 101, b64, sizeof b64);
    char hostport[80];
    if ((c->tls && c->port != 443) || (!c->tls && c->port != 80)) snprintf(hostport, sizeof hostport, "%s:%u", c->host, (unsigned)c->port);
    else snprintf(hostport, sizeof hostport, "%s", c->host);
    int rn = snprintf(req, sizeof req,
                      "POST /ts2021 HTTP/1.1\r\nHost: %s\r\nUpgrade: tailscale-control-protocol\r\n"
                      "Connection: upgrade\r\nX-Tailscale-Handshake: %s\r\nContent-Length: 0\r\n\r\n",
                      hostport, b64);
    if (send_all(c, (const uint8_t *)req, (uint32_t)rn) < 0) { seterr(c, "send failed"); tnc_close(c); return -1; }

    // The HTTP answer, then the 51-byte Noise response, then records.
    uint8_t buf[1024];
    uint32_t have = 0;
    uint32_t start = now_ms();
    int hdr_end = -1;
    while (hdr_end < 0) {
        if (now_ms() - start > 10000 || have == sizeof buf) { seterr(c, "no upgrade from the control server"); tnc_close(c); return -1; }
        int r = read_some(c, buf + have, sizeof buf - have, 500);
        if (r == -2) continue;
        if (r <= 0) { seterr(c, "the control server closed the connection during the upgrade"); tnc_close(c); return -1; }
        have += (uint32_t)r;
        for (uint32_t i = 3; i < have; i++)
            if (buf[i - 3] == '\r' && buf[i - 2] == '\n' && buf[i - 1] == '\r' && buf[i] == '\n') { hdr_end = (int)i + 1; break; }
    }
    if (have < 12 || memcmp(buf + 9, "101", 3) != 0) {
        char s[80];
        int k = 0;
        while (k < 40 && k < (int)have && buf[k] != '\r') { s[k] = (char)buf[k]; k++; }
        s[k] = 0;
        seterr(c, "the control server did not upgrade: ", s);
        tnc_close(c);
        return -1;
    }
    memmove(buf, buf + hdr_end, have - (uint32_t)hdr_end);
    have -= (uint32_t)hdr_end;
    while (have < 51) {
        if (now_ms() - start > 10000) { seterr(c, "no Noise answer from the control server"); tnc_close(c); return -1; }
        int r = read_some(c, buf + have, sizeof buf - have, 500);
        if (r == -2) continue;
        if (r <= 0) { seterr(c, "the control server closed the connection during the handshake"); tnc_close(c); return -1; }
        have += (uint32_t)r;
        if (have >= 3 && buf[0] == 3) {
            uint32_t ml = ((uint32_t)buf[1] << 8) | buf[2];
            if (have >= 3 + ml || have == sizeof buf) {
                buf[have < sizeof buf ? have : sizeof buf - 1] = 0;
                seterr(c, "the control server refused: ", (const char *)buf + 3);
                tnc_close(c);
                return -1;
            }
        }
    }
    if (tnc_noise_finish(c, buf, st) < 0) { seterr(c, "the Noise handshake failed (wrong server key?)"); tnc_close(c); return -1; }

    memset(&c->h2, 0, sizeof c->h2);
    c->h2.send = noise_write;
    c->h2.ctx = c;
    c->h2.ev.headers = ev_headers;
    c->h2.ev.data = ev_data;
    c->h2.ev.reset = ev_reset;
    c->h2.ev.goaway = ev_goaway;
    c->h2.authority = c->host;
    if (tnh2_start(&c->h2) < 0) { seterr(c, "send failed"); tnc_close(c); return -1; }
    if (have > 51 && records(c, buf + 51, have - 51) < 0) { tnc_close(c); return -1; }

    // Register.
    char *body = g_body;
    Jb b{body, 0, sizeof g_body, false};
    char num[16];
    snprintf(num, sizeof num, "%d", TN_CAPVER);
    jb_raw(&b, "{\"Version\":");
    jb_raw(&b, num);
    jb_raw(&b, ",\"NodeKey\":");
    jb_key(&b, "nodekey:", c->node_pub);
    if (auth_key && auth_key[0]) {
        jb_raw(&b, ",\"Auth\":{\"AuthKey\":");
        jb_str(&b, auth_key);
        jb_raw(&b, "}");
    }
    if (followup && followup[0]) { jb_raw(&b, ",\"Followup\":"); jb_str(&b, followup); }
    jb_raw(&b, ",");
    jb_hostinfo(c, &b);
    jb_raw(&b, "}");
    if (b.over) { seterr(c, "register request too long"); tnc_close(c); return -1; }
    char hex[65], lb[80];
    tn_hex(c->node_pub, 32, hex);
    snprintf(lb, sizeof lb, "nodekey:%s", hex);
    reg_begin(c);
    c->reg_stream = tnh2_request(&c->h2, "POST", "/machine/register", "application/json",
                                 (const uint8_t *)body, b.n, "ts-lb", lb);
    tn_wipe(body, sizeof g_body);                   // it held the auth key
    if (!c->reg_stream || flush(c) < 0) { seterr(c, "send failed"); tnc_close(c); return -1; }
    // An interactive login waits for a person: give it minutes, not seconds.
    if (wait_register(c, followup && followup[0] ? 600000 : 30000) < 0) { tnc_close(c); return -1; }
    int r = read_register_answer(c);
    if (r < 0) tnc_close(c);
    return r;
}

int tnc_start_map(TnCtl *c) {
    char *body = g_body;
    Jb b{body, 0, sizeof g_body, false};
    char num[16];
    snprintf(num, sizeof num, "%d", TN_CAPVER);
    jb_raw(&b, "{\"Version\":");
    jb_raw(&b, num);
    jb_raw(&b, ",\"NodeKey\":");
    jb_key(&b, "nodekey:", c->node_pub);
    jb_raw(&b, ",\"DiscoKey\":");
    jb_key(&b, "discokey:", c->disco_pub);
    jb_raw(&b, ",\"Stream\":true,\"KeepAlive\":true,\"Compress\":\"\",");
    jb_hostinfo(c, &b);
    jb_raw(&b, "}");
    if (b.over) return -1;
    char hex[65], lb[80];
    tn_hex(c->node_pub, 32, hex);
    snprintf(lb, sizeof lb, "nodekey:%s", hex);
    c->map_status = 0; c->mf_hlen = 0; c->mf_left = 0; c->map_ended = false;
    c->map_stream = tnh2_request(&c->h2, "POST", "/machine/map", "application/json",
                                 (const uint8_t *)body, b.n, "ts-lb", lb);
    if (!c->map_stream || flush(c) < 0) { seterr(c, "send failed"); return -1; }
    return 0;
}

int tnc_update(TnCtl *c, const char *const *eps, const int *types, int n) {
    if (c->fd <= 0) return -1;
    char *body = g_body;
    Jb b{body, 0, sizeof g_body, false};
    char num[16];
    snprintf(num, sizeof num, "%d", TN_CAPVER);
    jb_raw(&b, "{\"Version\":");
    jb_raw(&b, num);
    jb_raw(&b, ",\"NodeKey\":");
    jb_key(&b, "nodekey:", c->node_pub);
    jb_raw(&b, ",\"DiscoKey\":");
    jb_key(&b, "discokey:", c->disco_pub);
    jb_raw(&b, ",\"Stream\":false,\"OmitPeers\":true,\"Compress\":\"\",\"Endpoints\":[");
    for (int i = 0; i < n; i++) { if (i) jb_raw(&b, ","); jb_str(&b, eps[i]); }
    jb_raw(&b, "],\"EndpointTypes\":[");
    for (int i = 0; i < n; i++) { snprintf(num, sizeof num, "%s%d", i ? "," : "", types[i]); jb_raw(&b, num); }
    jb_raw(&b, "],");
    jb_hostinfo(c, &b);
    jb_raw(&b, "}");
    if (b.over) return -1;
    char hex[65], lb[80];
    tn_hex(c->node_pub, 32, hex);
    snprintf(lb, sizeof lb, "nodekey:%s", hex);
    c->upd_stream = tnh2_request(&c->h2, "POST", "/machine/map", "application/json",
                                 (const uint8_t *)body, b.n, "ts-lb", lb);
    if (!c->upd_stream || flush(c) < 0) return -1;
    return 0;
}

int tnc_poll(TnCtl *c, uint32_t timeout_ms) {
    if (c->fd <= 0) return -1;
    uint8_t buf[1024];
    uint32_t before = c->nm->messages;
    int r = read_some(c, buf, sizeof buf, timeout_ms);
    if (r == -2) {
        // The map stream carries a keep-alive about every minute. Nothing for
        // two and a half means the connection is dead without having said so (an
        // access point restarted, a NAT forgot the mapping, no FIN ever came):
        // without this the map would stay frozen for good.
        if (now_ms() - c->last_rx_ms > 150000) { seterr(c, "no keep-alive from the control server"); return -1; }
        return 0;
    }
    if (r <= 0) { seterr(c, "the control connection closed"); return -1; }
    if (records(c, buf, (uint32_t)r) < 0) return -1;
    if (c->map_ended || c->goaway) { seterr(c, "the control server ended the map stream"); return -1; }
    return (int)(c->nm->messages - before);
}

// --- the server's key -----------------------------------------------------------------

int tnc_fetch_server_key(const char *url, uint8_t out[32], char *err, unsigned errcap) {
    char full[200];
    snprintf(full, sizeof full, "%s/key?v=%d", url, TN_CAPVER);
    static const char path[] = "/tmp/tailnet-key.json";
    FwHttpRequest r;
    memset(&r, 0, sizeof r);
    r.size = sizeof r;
    r.url = full;
    r.path = path;
    r.max_bytes = 2048;
    int n = fw_http_request(&r);
    if (n < 0) { snprintf(err, errcap, "could not reach %s: %s", url, r.detail); return -1; }
    if (r.status != 200) { snprintf(err, errcap, "%s/key answered HTTP %d", url, r.status); return -1; }
    char body[600];
    uint32_t got = fw_file_read(path, body, sizeof body - 1);
    fw_file_remove(path);
    body[got] = 0;
    struct X { uint8_t *out; bool ok; } x{out, false};
    TnJson j;
    j.on_value = [](TnJson *jj, const char *key, TnjType, const char *v, int) {
        X *xx = (X *)jj->ctx;
        if (jj->depth == 1 && key && !strcmp(key, "publicKey")) xx->ok = tn_parse_key(v, "mkey:", xx->out);
    };
    j.on_container = nullptr;
    j.ctx = &x;
    tnj_init(&j);
    tnj_feed(&j, body, (int)got);
    if (!x.ok) { snprintf(err, errcap, "%s/key did not give a key", url); return -1; }
    return 0;
}
