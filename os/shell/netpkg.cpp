// UDP, outbound TLS, and a tunnel interface, for packages (API 1.33).
//
// What a VPN client needs from the firmware and could not get: datagrams, a TLS
// connection it keeps open for hours, and a network interface whose far side is
// the package, so packets it decrypts reach the device's own IP stack and the
// device's servers (SSH, httpd) answer on the tunnel's address. Everything above
// that (WireGuard, the relays, Tailscale's control protocol) is the package's.
//
// The rules nettcp.cpp follows hold here too, for the same reasons (netown.h):
//
//   - handles, not pointers, with a generation so a stale one misses;
//   - every entry into lwIP under NetOwn, on the radio's core, with the radio up;
//   - the network held for each operation, never across a wait;
//   - everything a task opened is closed when the task ends (netpkg_task_ended),
//     and everything is taken apart before the radio goes (netpkg_radio_down).
//
// And one more for the tunnel: lwIP never calls package code. Packets lwIP sends
// out through the tunnel are copied into a ring the firmware owns, and the
// package collects them with fw_tun_read; calling into a sandboxed package from
// inside the network stack would be the hard direction across that boundary.
//
// A call that only looks (a timeout of 0, nothing waiting) answers from a flag
// without taking the network: the tailnet package polls four sources in a loop,
// and taking the network moves the caller to the radio's core and back.
#include "command.h"
#include "out.h"
#include "task.h"
#include "interrupt.h"
#include "netown.h"
#include "netlock.h"
#include "logring.h"
#include "pktring.h"
#include "lock.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "lwip/udp.h"
#include "lwip/netif.h"
#include "lwip/ip4.h"
#include "lwip/pbuf.h"
#include "lwip/altcp.h"
#include "lwip/altcp_tls.h"
#include "mbedtls/ssl.h"

bool net_is_connected(void);
bool net_resolve(const char *host, ip_addr_t *out);              // net.cpp
struct altcp_tls_config *http_tls_client_config(void);          // httptransport.cpp

namespace {

struct LwipLock {
    LwipLock()  { if (!net_op_held()) net_unowned_note(); cyw43_arch_lwip_begin(); }
    ~LwipLock() { cyw43_arch_lwip_end(); }
};

struct Own {
    NetOwn n;
    bool   ok;
    Own() : ok(n.ok && net_radio_is_up()) {}
};

bool past(absolute_time_t deadline) { return absolute_time_diff_us(get_absolute_time(), deadline) < 0; }

}  // namespace

// --- handles ------------------------------------------------------------------------
//
// nettcp.cpp's handles have bit 23 set; these have bit 22 (TLS) or bit 21 (UDP),
// so fw_tcp_recv can tell a TLS connection from a plain one by its handle alone.
#define H_TLS  0x400000u
#define H_UDP  0x200000u
#define H_MAKE(kind, i, g) (int)((kind) | (((uint32_t)(g) & 0x1FFFu) << 8) | ((uint32_t)(i) & 0xFFu))
#define H_INDEX(h)         (int)((uint32_t)(h) & 0xFFu)
#define H_GEN(h)           (uint16_t)((((uint32_t)(h)) >> 8) & 0x1FFFu)

bool net_pkg_is_tls(int h) { return h > 0 && ((uint32_t)h & 0xE00000u) == H_TLS; }

// --- TLS connections -------------------------------------------------------------------

#define TLS_SLOTS 2

struct TlsSlot {
    bool     used;
    uint16_t gen;
    int      owner;
    struct altcp_pcb *pcb;
    struct pbuf *rx;
    volatile bool connected, closed, failed;
    uint32_t rgen;
    uint32_t verify_flags;
};
static TlsSlot g_tls[TLS_SLOTS];

static TlsSlot *tls_of(int h) {
    if (!net_pkg_is_tls(h)) return nullptr;
    int i = H_INDEX(h);
    if (i >= TLS_SLOTS) return nullptr;
    TlsSlot *s = &g_tls[i];
    if (!s->used || s->gen != H_GEN(h)) return nullptr;
    if (s->rgen != net_radio_gen()) s->failed = true;      // opened before the radio last went down
    return s;
}

static err_t tls_on_recv(void *arg, struct altcp_pcb *, struct pbuf *p, err_t err) {
    TlsSlot *s = (TlsSlot *)arg;
    if (!s || !s->used) { if (p) pbuf_free(p); return ERR_OK; }
    if (err != ERR_OK) { s->failed = true; if (p) pbuf_free(p); return ERR_OK; }
    if (!p) { s->closed = true; return ERR_OK; }
    // Taken, always: a refused plaintext pbuf is not re-delivered under TLS
    // (httptransport.cpp says how that was found). Acknowledged as it is read.
    if (s->rx) pbuf_cat(s->rx, p);
    else s->rx = p;
    return ERR_OK;
}

static void tls_on_err(void *arg, err_t) {
    TlsSlot *s = (TlsSlot *)arg;
    if (!s || !s->used) return;
    s->pcb = nullptr;                                     // lwIP has freed it
    s->failed = true;
}

static err_t tls_on_connected(void *arg, struct altcp_pcb *pcb, err_t err) {
    TlsSlot *s = (TlsSlot *)arg;
    if (!s || !s->used) return ERR_OK;
    if (err != ERR_OK) { s->failed = true; return ERR_OK; }
    // Verification is REQUIRED in the configuration; this is the second lock on
    // the door, as in httptransport.cpp: nothing is sent on a connection whose
    // certificate did not verify.
    uint32_t r = mbedtls_ssl_get_verify_result((mbedtls_ssl_context *)altcp_tls_context(pcb));
    if (r) { s->verify_flags |= r; s->failed = true; return ERR_OK; }
    s->connected = true;
    return ERR_OK;
}

static int tls_on_verify(void *arg, mbedtls_x509_crt *, int, uint32_t *flags) {
    TlsSlot *s = (TlsSlot *)arg;
    if (*flags) s->verify_flags |= *flags;
    return 0;
}

// Under the lwIP lock.
static void tls_release(TlsSlot *s) {
    if (!s->used) return;
    if (s->rx) { pbuf_free(s->rx); s->rx = nullptr; }
    if (s->pcb) {
        altcp_arg(s->pcb, nullptr);
        altcp_recv(s->pcb, nullptr);
        altcp_err(s->pcb, nullptr);
        if (altcp_close(s->pcb) != ERR_OK) altcp_abort(s->pcb);
        s->pcb = nullptr;
    }
    s->used = false;
}

static int tls_close_handle(int h) {
    Own own;
    if (!own.ok) {
        TlsSlot *s = tls_of(h);
        if (!s) return -1;
        s->pcb = nullptr; s->rx = nullptr; s->used = false;   // the radio took them down
        return 0;
    }
    LwipLock lk;
    TlsSlot *s = tls_of(h);
    if (!s) return -1;
    tls_release(s);
    return 0;
}

// A TLS handshake's turns, taken by the task waiting for it (shell/tlspump.cpp; not
// in every image, hence weak).
extern "C" bool tls_pump_help(void) __attribute__((weak));

int net_pkg_tls_connect(const char *host, unsigned port, uint32_t timeout_ms) {
    if (!host || !port || port > 65535 || !net_is_connected() || network_locked()) return -1;
    ip_addr_t addr;
    {
        Own own;
        if (!own.ok || !net_resolve(host, &addr)) return -1;
    }
    int h;
    {
        Own own;
        if (!own.ok) return -1;
        struct altcp_tls_config *cfg = http_tls_client_config();
        if (!cfg) return -1;                              // no roots: refuse, never downgrade
        LwipLock lk;
        TlsSlot *s = nullptr;
        int i = 0;
        for (; i < TLS_SLOTS; i++) if (!g_tls[i].used) { s = &g_tls[i]; break; }
        if (!s) { log_addf(LOG_K_WARN, "tls: no free connection for a package"); return -1; }
        uint16_t g = (uint16_t)((s->gen + 1) & 0x1FFF);
        memset(s, 0, sizeof *s);
        s->used = true; s->gen = g; s->owner = task_slot_index(); s->rgen = net_radio_gen();
        s->pcb = altcp_tls_new(cfg, IP_GET_TYPE(&addr));
        if (!s->pcb) { s->used = false; return -1; }
        mbedtls_ssl_context *ssl = (mbedtls_ssl_context *)altcp_tls_context(s->pcb);
        mbedtls_ssl_set_hostname(ssl, host);              // SNI, and the name the certificate must carry
        mbedtls_ssl_set_verify(ssl, tls_on_verify, s);
        altcp_arg(s->pcb, s);
        altcp_recv(s->pcb, tls_on_recv);
        altcp_err(s->pcb, tls_on_err);
        if (altcp_connect(s->pcb, &addr, (u16_t)port, tls_on_connected) != ERR_OK) { tls_release(s); return -1; }
        h = H_MAKE(H_TLS, i, s->gen);
    }
    absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
    for (;;) {
        {
            Own own;
            if (!own.ok) return -1;
            LwipLock lk;
            TlsSlot *s = tls_of(h);
            if (!s) return -1;
            if (s->failed) {
                if (s->verify_flags)
                    log_addf(LOG_K_WARN, "tls: %s refused: its certificate did not verify (flags 0x%lx)",
                             host, (unsigned long)s->verify_flags);
                tls_release(s);
                return -1;
            }
            if (s->connected) return h;
        }
        if (past(deadline) || intr_check()) { tls_close_handle(h); return -2; }
        if (tls_pump_help && tls_pump_help()) continue;     // its turns (shell/tlspump.cpp)
        task_sleep_ms(10);
    }
}

int net_pkg_tls_recv(int h, void *buf, unsigned cap, uint32_t timeout_ms) {
    if (!buf || !cap) return -1;
    absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
    for (;;) {
        TlsSlot *peek = tls_of(h);
        if (!peek) return -1;
        // Nothing waiting and nothing to report: no need for the network to say so.
        if (!peek->rx && !peek->closed && !peek->failed) {
            if (!timeout_ms || past(deadline) || intr_check()) return -2;
            task_sleep_ms(5);
            continue;
        }
        Own own;
        if (!own.ok) return -1;
        LwipLock lk;
        TlsSlot *s = tls_of(h);
        if (!s || s->failed) return -1;
        if (s->rx) {
            uint16_t have = s->rx->tot_len;
            uint16_t take = (uint16_t)(cap < have ? cap : have);
            pbuf_copy_partial(s->rx, buf, take, 0);
            s->rx = pbuf_free_header(s->rx, take);
            if (s->pcb) altcp_recved(s->pcb, take);
            return (int)take;
        }
        return 0;                                         // closed, everything read
    }
}

int net_pkg_tls_send(int h, const void *buf, unsigned len) {
    if (!buf || !len) return -1;
    unsigned sent = 0;
    absolute_time_t deadline = make_timeout_time_ms(10000);
    while (sent < len) {
        unsigned chunk = 0;
        {
            Own own;
            if (!own.ok) return sent ? (int)sent : -1;
            LwipLock lk;
            TlsSlot *s = tls_of(h);
            if (!s || s->failed || !s->pcb) return sent ? (int)sent : -1;
            uint16_t room = altcp_sndbuf(s->pcb);
            if (room) {
                chunk = len - sent;
                if (chunk > room) chunk = room;
                err_t e = altcp_write(s->pcb, (const uint8_t *)buf + sent, (u16_t)chunk, TCP_WRITE_FLAG_COPY);
                if (e == ERR_OK) { altcp_output(s->pcb); sent += chunk; }
                else if (e != ERR_MEM) return sent ? (int)sent : -1;
                else chunk = 0;
            }
        }
        if (sent >= len) break;
        if (!chunk) {
            if (past(deadline) || intr_check()) return sent ? (int)sent : -2;
            task_sleep_ms(5);
        }
    }
    return (int)sent;
}

int net_pkg_tls_close(int h) { return tls_close_handle(h); }

// --- UDP ----------------------------------------------------------------------------------

#define UDP_SLOTS 4
// Datagrams are copied out of lwIP's pbuf the moment they arrive and wait in a
// ring of the socket's own (core/pktring.h, 4 KB from the heap while the socket
// is open: a few full-size datagrams, dozens of small ones). Holding the pbufs
// instead took lwIP's receive pool (32 on an RP2350, 18 on an RP2040, and a TLS
// record needs twelve in hand at once), and reading one meant entering lwIP,
// which moves a task on the other core over to the radio's core and back for
// every packet. Reading from the ring takes only the brief hardware spinlock
// around its indexes.
#define UDP_RING_BYTES 4096
#define UDP_REC_HDR    8          // the sender: IPv4 (host order) and port

struct UdpSlot {
    bool     used;
    uint16_t gen;
    int      owner;
    struct udp_pcb *pcb;
    uint32_t rgen;
    uint8_t *mem;
    PktRing  ring;
    uint32_t dropped;
};
static UdpSlot g_udp[UDP_SLOTS];

static UdpSlot *udp_of(int h) {
    if (h <= 0 || ((uint32_t)h & 0xE00000u) != H_UDP) return nullptr;
    int i = H_INDEX(h);
    if (i >= UDP_SLOTS) return nullptr;
    UdpSlot *s = &g_udp[i];
    if (!s->used || s->gen != H_GEN(h) || s->rgen != net_radio_gen()) return nullptr;
    return s;
}

// lwIP's context, under its lock. The copy is outside the spinlock: a reserved
// record is invisible to the reader until it is committed.
static void udp_on_recv(void *arg, struct udp_pcb *, struct pbuf *p, const ip_addr_t *addr, u16_t port) {
    UdpSlot *s = (UdpSlot *)arg;
    uint8_t *dst = nullptr;
    uint32_t len = p->tot_len;
    if (s && s->used && s->mem && addr && len <= 1500) {
        lock_hw_enter();
        dst = pktring_reserve(&s->ring, UDP_REC_HDR + len);
        lock_hw_exit();
    }
    if (!dst) { if (s) s->dropped++; pbuf_free(p); return; }
    uint32_t ip = lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(addr)));
    memcpy(dst, &ip, 4);
    dst[4] = (uint8_t)port; dst[5] = (uint8_t)(port >> 8); dst[6] = dst[7] = 0;
    pbuf_copy_partial(p, dst + UDP_REC_HDR, (u16_t)len, 0);
    pbuf_free(p);
    lock_hw_enter();
    pktring_commit(&s->ring, UDP_REC_HDR + len);
    lock_hw_exit();
}

// Under the lwIP lock. `free_mem`: also give the ring back, which only the owner
// (closing it, or gone) may do, because the owner may be reading from it.
static void udp_release(UdpSlot *s, bool free_mem = true) {
    if (!s->used) return;
    if (s->pcb) { udp_recv(s->pcb, nullptr, nullptr); udp_remove(s->pcb); s->pcb = nullptr; }
    if (!free_mem) return;
    lock_hw_enter();
    pktring_init(&s->ring, nullptr, 0);
    lock_hw_exit();
    free(s->mem);
    s->mem = nullptr;
    s->used = false;
}

// A slot whose pcb lwIP no longer has (the radio went down): only its memory left.
static void udp_forget(UdpSlot *s) {
    s->pcb = nullptr;
    lock_hw_enter();
    pktring_init(&s->ring, nullptr, 0);
    lock_hw_exit();
    free(s->mem);
    s->mem = nullptr;
    s->used = false;
}

int net_pkg_udp_open(unsigned port) {
    if (port > 65535 || !net_is_connected() || network_locked()) return -1;
    Own own;
    if (!own.ok) return -1;
    LwipLock lk;
    int i = 0;
    UdpSlot *s = nullptr;
    for (; i < UDP_SLOTS; i++) if (!g_udp[i].used) { s = &g_udp[i]; break; }
    if (!s) return -1;
    uint8_t *mem = (uint8_t *)malloc(UDP_RING_BYTES);
    if (!mem) return -1;
    uint16_t g = (uint16_t)((s->gen + 1) & 0x1FFF);
    memset(s, 0, sizeof *s);
    s->used = true; s->gen = g; s->owner = task_slot_index(); s->rgen = net_radio_gen();
    s->mem = mem;
    pktring_init(&s->ring, mem, UDP_RING_BYTES);
    s->pcb = udp_new_ip_type(IPADDR_TYPE_V4);
    if (!s->pcb) { udp_release(s); return -1; }
    if (udp_bind(s->pcb, IP4_ADDR_ANY, (u16_t)port) != ERR_OK) { udp_remove(s->pcb); s->pcb = nullptr; udp_release(s); return -1; }
    udp_recv(s->pcb, udp_on_recv, s);
    return H_MAKE(H_UDP, i, s->gen);
}

int net_pkg_udp_send(int h, uint32_t ip, unsigned port, const void *buf, unsigned len) {
    if (!buf || !len || len > 1500 || !port || port > 65535) return -1;
    Own own;
    if (!own.ok) return -1;
    LwipLock lk;
    UdpSlot *s = udp_of(h);
    if (!s || !s->pcb) return -1;
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
    if (!p) return -1;
    memcpy(p->payload, buf, len);
    ip_addr_t to;
    ip_addr_set_ip4_u32(&to, lwip_htonl(ip));
    err_t e = udp_sendto(s->pcb, p, &to, (u16_t)port);
    pbuf_free(p);
    return e == ERR_OK ? (int)len : -1;
}

int net_pkg_udp_recv(int h, void *buf, unsigned cap, uint32_t *ip, uint16_t *port, uint32_t timeout_ms) {
    if (!buf || !cap) return -1;
    absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
    for (;;) {
        UdpSlot *s = udp_of(h);
        if (!s || !s->mem) return -1;
        uint32_t len = 0;
        lock_hw_enter();
        const uint8_t *rec = s->ring.count ? pktring_peek(&s->ring, &len) : nullptr;
        lock_hw_exit();
        if (!rec) {
            if (!timeout_ms || past(deadline) || intr_check()) return -2;
            task_sleep_ms(2);
            continue;
        }
        memcpy(ip, rec, 4);
        *port = (uint16_t)(rec[4] | rec[5] << 8);
        uint32_t n = len - UDP_REC_HDR;
        if (n > cap) n = cap;
        memcpy(buf, rec + UDP_REC_HDR, n);
        lock_hw_enter();
        pktring_pop(&s->ring);
        lock_hw_exit();
        return (int)n;
    }
}

int net_pkg_udp_close(int h) {
    Own own;
    if (!own.ok) {
        if (h <= 0 || ((uint32_t)h & 0xE00000u) != H_UDP || H_INDEX(h) >= UDP_SLOTS) return -1;
        UdpSlot *s = &g_udp[H_INDEX(h)];
        if (!s->used || s->gen != H_GEN(h)) return -1;
        udp_forget(s);                                    // the radio took its pcb down
        return 0;
    }
    LwipLock lk;
    if (h <= 0 || ((uint32_t)h & 0xE00000u) != H_UDP || H_INDEX(h) >= UDP_SLOTS) return -1;
    UdpSlot *s = &g_udp[H_INDEX(h)];
    if (!s->used || s->gen != H_GEN(h)) return -1;
    udp_release(s);
    return 0;
}

// --- the tunnel interface -------------------------------------------------------------------

// What lwIP sends out through the tunnel waits here, each packet at its own length
// (core/pktring.h), in a block from the heap while the interface is up. 6 KB holds
// four full 1280-byte segments or a hundred acknowledgements; the eight MTU-sized
// slots it replaces took 10 KB and spent a full slot on every 40-byte ACK.
#define TUN_RING_BYTES 6144

static struct netif g_tun;
static bool     g_tun_up;
static int      g_tun_owner;
static uint32_t g_tun_rgen;
static uint16_t g_tun_mtu;
static uint8_t *g_tun_mem;
static PktRing  g_tun_ring;
static uint32_t g_tun_dropped;          // queue full: lwIP's packet thrown away
uint32_t netpkg_tun_dropped(void) { return g_tun_dropped; }

// lwIP's context, under its lock. The reader takes only the spinlock (it may be on
// the other core), so the indexes are moved under that and the copy is outside it.
static err_t tun_output(struct netif *, struct pbuf *p, const ip4_addr_t *) {
    uint8_t *dst = nullptr;
    if (p->tot_len <= g_tun_mtu) {
        lock_hw_enter();
        dst = pktring_reserve(&g_tun_ring, p->tot_len);
        lock_hw_exit();
    }
    if (!dst) { g_tun_dropped++; return ERR_OK; }
    uint32_t n = pbuf_copy_partial(p, dst, p->tot_len, 0);
    lock_hw_enter();
    pktring_commit(&g_tun_ring, n);
    lock_hw_exit();
    return ERR_OK;
}

static err_t tun_init(struct netif *nif) {
    nif->name[0] = 't';
    nif->name[1] = 'n';
    nif->output = tun_output;
    nif->mtu = g_tun_mtu;
    nif->flags = 0;                                       // point to point: no ARP, no broadcast
    return ERR_OK;
}

// Under the lwIP lock. The interface goes; its queue stays until the owner closes
// it (`free_mem`), because the owner reads the queue without lwIP's lock and may
// be copying out of it right now. The radio going down takes the interface only.
static void tun_teardown(bool touch_lwip, bool free_mem = true) {
    if (g_tun_up && touch_lwip) netif_remove(&g_tun);
    g_tun_up = false;
    if (!free_mem || !g_tun_mem) return;
    lock_hw_enter();
    pktring_init(&g_tun_ring, nullptr, 0);
    lock_hw_exit();
    free(g_tun_mem);
    g_tun_mem = nullptr;
}

int net_pkg_tun_open(uint32_t ip, unsigned prefix, unsigned mtu) {
    if (!ip || prefix == 0 || prefix > 32 || mtu < 576 || mtu > 1500 || !net_is_connected() || network_locked()) return -1;
    uint8_t *ring = (uint8_t *)malloc(TUN_RING_BYTES);
    if (!ring) return -1;
    Own own;
    if (!own.ok) { free(ring); return -1; }
    LwipLock lk;
    if (g_tun_up || g_tun_mem) { free(ring); return -1; }   // one per device (and closed first)
    g_tun_mtu = (uint16_t)mtu;
    g_tun_mem = ring;
    pktring_init(&g_tun_ring, ring, TUN_RING_BYTES);
    ip4_addr_t a, m, gw;
    ip4_addr_set_u32(&a, lwip_htonl(ip));
    ip4_addr_set_u32(&m, lwip_htonl(0xffffffffu << (32 - prefix)));
    ip4_addr_set_zero(&gw);
    if (!netif_add(&g_tun, &a, &m, &gw, nullptr, tun_init, ip_input)) {
        free(ring); g_tun_mem = nullptr;
        pktring_init(&g_tun_ring, nullptr, 0);
        return -1;
    }
    netif_set_up(&g_tun);
    netif_set_link_up(&g_tun);
    g_tun_up = true;
    g_tun_owner = task_slot_index();
    g_tun_rgen = net_radio_gen();
    log_addf(LOG_K_INFO, "tun: up for a package, %u.%u.%u.%u/%u", (unsigned)(ip >> 24), (unsigned)(ip >> 16 & 255),
             (unsigned)(ip >> 8 & 255), (unsigned)(ip & 255), prefix);
    return 0;
}

int net_pkg_tun_read(void *buf, unsigned cap, uint32_t timeout_ms) {
    if (!buf || !cap) return -1;
    absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
    for (;;) {
        if (!g_tun_up || !g_tun_mem || g_tun_rgen != net_radio_gen()) return -1;
        uint32_t len = 0;
        lock_hw_enter();
        const uint8_t *p = g_tun_ring.count ? pktring_peek(&g_tun_ring, &len) : nullptr;
        lock_hw_exit();
        if (!p) {
            if (!timeout_ms || past(deadline) || intr_check()) return -2;
            task_sleep_ms(2);
            continue;
        }
        unsigned n = len < cap ? len : cap;
        memcpy(buf, p, n);
        lock_hw_enter();
        pktring_pop(&g_tun_ring);
        lock_hw_exit();
        return (int)n;
    }
}

int net_pkg_tun_write(const void *pkt, unsigned len) {
    const uint8_t *b = (const uint8_t *)pkt;
    if (!pkt || len < 20 || len > g_tun_mtu || (b[0] >> 4) != 4) return -1;
    Own own;
    if (!own.ok) return -1;
    LwipLock lk;
    if (!g_tun_up || g_tun_rgen != net_radio_gen()) return -1;
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_POOL);
    if (!p) return -1;
    if (pbuf_take(p, pkt, (u16_t)len) != ERR_OK) { pbuf_free(p); return -1; }
    if (g_tun.input(p, &g_tun) != ERR_OK) { pbuf_free(p); return -1; }
    return 0;
}

int net_pkg_tun_close(void) {
    Own own;
    if (!own.ok) { tun_teardown(false); return 0; }
    LwipLock lk;
    if (!g_tun_up && !g_tun_mem) return -1;
    tun_teardown(true);
    return 0;
}

// --- what `net` shows ------------------------------------------------------------------------

// A line for each kind of thing packages have open, and what each had to drop:
// the first place to look when a tunnel loses packets.
void netpkg_show(void) {
    int tls = 0, udp = 0;
    uint32_t udrop = 0;
    for (auto &s : g_tls) tls += s.used;
    for (auto &s : g_udp) if (s.used) { udp++; udrop += s.dropped; }
    if (!tls && !udp && !g_tun_up && !g_tun_dropped) return;
    out_blank();
    out_multi("  Packages  %d TLS connection%s, %d UDP socket%s (%lu datagram%s dropped, queue full)",
              tls, tls == 1 ? "" : "s", udp, udp == 1 ? "" : "s", (unsigned long)udrop, udrop == 1 ? "" : "s");
    if (g_tun_up) {
        out_multi("  Tunnel    %s, %lu packet%s waiting, %lu dropped (queue full)",
                  ip4addr_ntoa(netif_ip4_addr(&g_tun)), (unsigned long)g_tun_ring.count,
                  g_tun_ring.count == 1 ? "" : "s", (unsigned long)g_tun_dropped);
    }
}

// --- the radio going, a task ending --------------------------------------------------------

// Called by wifi_radio_stopping with the network held, before the driver goes.
void netpkg_radio_down(void) {
    LwipLock lk;
    for (auto &s : g_tls) if (s.used) { if (s.rx) { pbuf_free(s.rx); s.rx = nullptr; }
        if (s.pcb) { altcp_arg(s.pcb, nullptr); altcp_recv(s.pcb, nullptr); altcp_err(s.pcb, nullptr); altcp_abort(s.pcb); s.pcb = nullptr; }
        s.failed = true; }
    for (auto &s : g_udp) if (s.used) udp_release(&s, /*free_mem*/false);
    tun_teardown(true, /*free_mem*/false);
}

// A task has gone: whatever it left open is closed (from task_slot_recycled).
extern "C" void netpkg_task_ended(int slot) {
    bool tun_mine = (g_tun_up || g_tun_mem) && g_tun_owner == slot;
    bool any = tun_mine;
    for (auto &s : g_tls) if (s.used && s.owner == slot) any = true;
    for (auto &s : g_udp) if (s.used && s.owner == slot) any = true;
    if (!any) return;
    Own own;
    if (!own.ok) {
        for (auto &s : g_tls) if (s.used && s.owner == slot) { s.pcb = nullptr; s.rx = nullptr; s.used = false; }
        for (auto &s : g_udp) if (s.used && s.owner == slot) udp_forget(&s);
        if (tun_mine && !net_radio_is_up()) tun_teardown(false);
        return;
    }
    LwipLock lk;
    for (auto &s : g_tls) if (s.used && s.owner == slot) tls_release(&s);
    for (auto &s : g_udp) if (s.used && s.owner == slot) udp_release(&s);
    if (tun_mine) tun_teardown(true);
}

// --- names a package answers for (API 1.38, core/localdns.h) ---------------------------
//
// The resolver (net.cpp) asks net_local_name before it asks a DNS server. Its own lock:
// a lookup can come from either core while the package replaces the list.
#include "localdns.h"
static RpcLock g_names_lock;

int net_pkg_names_set(const void *owner, const LdnsEntry *e, unsigned n) {
    LockGuard g(&g_names_lock);
    return ldns_replace(owner, e, n);
}
bool net_local_name(const char *host, uint32_t *ip_host_order) {
    LockGuard g(&g_names_lock);
    return ldns_lookup(host, ip_host_order);
}
void net_pkg_names_drop(const void *owner) {
    LockGuard g(&g_names_lock);
    ldns_drop_owner(owner);
}
