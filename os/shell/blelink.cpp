// The Bluetooth link (LINK.md "Over Bluetooth"): link mode over BLE for a browser
// or a program nearby, inside the secure channel of core/blechan.
//
// Three places run code here, and what each may touch is the whole design:
//
//   btstack's context (its callbacks and a 10 ms timer, on the radio's core, under
//   its own lock): the GATT writes go into the RX ring, the TX ring goes out as
//   notifications, and connections come and go. It never decrypts, never waits,
//   never allocates. Every btstack call in this file is made from here or, for
//   switching the link on and off, with the radio and btstack's lock held (as
//   radio_quiesce_begin does) by the task that runs `bt link on`.
//
//   the "bt-link" task: one per board while the link is on. It answers the
//   handshake (an elliptic-curve multiplication, which is why it is a task and not
//   a callback), enforces the limits, starts the session, and tidies up when the
//   connection ends.
//
//   the session task, one per connection: runs `link` as the paired account, the
//   way sshd runs an exec session, with a terminal whose keys are the decrypted
//   records and whose output is sealed into the TX ring.
//
// Tasks and btstack meet only in the two rings and a few flags. A task never calls
// btstack: a command running under the link may hold the radio (a download), and
// btstack's lock is held per core, so a task taking it from the wrong place could
// wait for ever. The timer picks the flags up instead.
//
// Run end to end on a Pico 2 W from Linux (TESTING.md, "Bluetooth link"): 14 of 14,
// a whole session over the air. Phones and the Pico W: DEVICE-UNCONFIRMED.
#include "blelink.h"
#include "netlock.h"
#include "command.h"
#include "out.h"
#include "task.h"
#include "interrupt.h"
#include "session.h"
#include "registry.h"
#include "persist.h"
#include "logring.h"
#include "users.h"
#include "sudo.h"
#include "lock.h"
#include "storage.h"
#include "shell.h"
#include "../core/blechan.h"
#include "../core/btcred.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/cyw43_arch.h"
#include "btstack.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/platform_util.h"
#include "blelink_db.h"          // generated from blelink_db.gatt

void net_op_acquire(void);
void net_op_release(void);
bool net_core_ok(void);
bool bt_stack_up(void);
extern "C" int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen);

#define CRED_PATH        "/os/btlink.cfg"
#define RX_H             ATT_CHARACTERISTIC_322d5cd6_5868_40e0_9a90_46c1c04b9ba1_01_VALUE_HANDLE
#define TX_H             ATT_CHARACTERISTIC_89328886_14ca_4517_b446_eb33f03fa12b_01_VALUE_HANDLE
#define TX_CCC_H         ATT_CHARACTERISTIC_89328886_14ca_4517_b446_eb33f03fa12b_01_CLIENT_CONFIGURATION_HANDLE
#define HANDSHAKE_MS     10000u
#define RATE_WINDOW_MS   60000u
#define RATE_MAX         6
// Powers of two. RX stays 4 KB everywhere: writes from the host are not paced (a
// file upload arrives as fast as Web Bluetooth queues it) and a full RX ring ends
// the connection. TX only ever makes the sender wait (sess_sink sleeps for room),
// so on the RP2040, where the whole heap is 92 KB, it is 4 KB instead of 8.
#define RX_CAP           4096u
#if PICO_RP2040
#define TX_CAP           4096u
#else
#define TX_CAP           8192u
#endif
#define TICK_MS          10

// --- the rings: one writer, one reader each -------------------------------------------

struct Ring {
    uint8_t *buf;
    uint32_t cap;
    uint32_t head, tail;         // free-running; head written by the producer only
};

static uint32_t ring_used(const Ring *r) {
    if (!r->buf) return 0;
    return __atomic_load_n(&r->head, __ATOMIC_ACQUIRE) - __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);
}
static uint32_t ring_put(Ring *r, const uint8_t *d, uint32_t n) {
    if (!r->buf) return 0;
    uint32_t h = r->head, room = r->cap - (h - __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE));
    if (n > room) n = room;
    for (uint32_t i = 0; i < n; i++) r->buf[(h + i) & (r->cap - 1)] = d[i];
    __atomic_store_n(&r->head, h + n, __ATOMIC_RELEASE);
    return n;
}
static uint32_t ring_peek(const Ring *r, uint8_t *d, uint32_t n) {
    if (!r->buf) return 0;
    uint32_t t = r->tail, used = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE) - t;
    if (n > used) n = used;
    for (uint32_t i = 0; i < n; i++) d[i] = r->buf[(t + i) & (r->cap - 1)];
    return n;
}
static void ring_drop(Ring *r, uint32_t n) { __atomic_store_n(&r->tail, r->tail + n, __ATOMIC_RELEASE); }
static uint32_t ring_get(Ring *r, uint8_t *d, uint32_t n) { n = ring_peek(r, d, n); ring_drop(r, n); return n; }

// On the heap while the link is on, and only then (12 KB nobody else pays for).
// btstack's side reads them only with the link on, and they are given back only
// after the task has stopped and with btstack's lock held.
static Ring g_rx = {nullptr, RX_CAP, 0, 0}, g_tx = {nullptr, TX_CAP, 0, 0};

// --- shared state ------------------------------------------------------------------------

static volatile bool     g_on;                  // switched on and the task is running
static volatile bool     g_ready;               // between connections: rings empty, nothing open
static volatile uint16_t g_con = HCI_CON_HANDLE_INVALID;
static volatile uint32_t g_conn_gen;            // +1 for each connection accepted
static volatile bool     g_notify;              // the host enabled notifications
static volatile bool     g_rx_over;             // the host wrote more than the ring holds
static volatile uint16_t g_mtu = 23;
// Asked by a task, done by the timer.
static volatile bool     g_want_disc;           // disconnect now
static volatile bool     g_disc_after_tx;       // disconnect once the TX ring is empty
static bool              g_send_pending;        // timer's own: a CAN_SEND_NOW is on its way
static volatile uint32_t g_rx_total, g_tx_total, g_refused, g_ccc_writes, g_other_writes, g_turned_away; // for `bt link`
static volatile uint32_t g_notify_fails;
static volatile int      g_task_pid;

static btstack_timer_source_t g_tick;
static bool g_att_ready;
static uint8_t g_adv[31], g_adv_len, g_scan[31], g_scan_len;
static char g_adv_name[30];

// --- btstack's side -------------------------------------------------------------------------

static void tx_pump(void) {
    if (g_con == HCI_CON_HANDLE_INVALID || !g_notify || g_send_pending) return;
    if (ring_used(&g_tx)) {
        g_send_pending = true;
        att_server_request_can_send_now_event(g_con);
    }
}

// A notification handed to btstack is still to go out over the air (a connection
// event or two, 45 ms each on a computer's usual settings). Hanging up as soon as
// the ring was empty lost the last one: a REFUSED, or the OK that answers BYE.
#define DRAIN_MS 300

static void tick(btstack_timer_source_t *ts) {
    static uint32_t drained_at;
    if (g_con != HCI_CON_HANDLE_INVALID) {
        uint32_t now = btstack_run_loop_get_time_ms();
        bool drained = g_disc_after_tx && !ring_used(&g_tx) && !g_send_pending;
        if (!drained) drained_at = 0;
        else if (!drained_at) drained_at = now ? now : 1;
        if (g_want_disc || (drained && now - drained_at >= DRAIN_MS)) {
            g_want_disc = false;
            g_disc_after_tx = false;
            drained_at = 0;
            gap_disconnect(g_con);
        } else {
            tx_pump();
        }
    }
    if (g_on) {
        btstack_run_loop_set_timer(ts, TICK_MS);
        btstack_run_loop_add_timer(ts);
    }
}

static void packet_handler(uint8_t type, uint16_t, uint8_t *packet, uint16_t) {
    if (type != HCI_EVENT_PACKET) return;
    switch (hci_event_packet_get_type(packet)) {
    case ATT_EVENT_CONNECTED: {
        hci_con_handle_t h = att_event_connected_get_handle(packet);
        // One at a time, and only once the last one is tidied away.
        if (g_con != HCI_CON_HANDLE_INVALID || !g_ready || !g_on) { g_turned_away = g_turned_away + 1; gap_disconnect(h); break; }
        g_ready = false;
        g_notify = false;
        g_rx_over = false;
        g_mtu = 23;
        g_send_pending = false;
        g_con = h;
        g_conn_gen = g_conn_gen + 1;
        break;
    }
    case ATT_EVENT_DISCONNECTED:
        if (att_event_disconnected_get_handle(packet) == g_con) {
            g_con = HCI_CON_HANDLE_INVALID;
            g_notify = false;
            g_send_pending = false;
        }
        if (g_on) gap_advertisements_enable(1);
        break;
    case ATT_EVENT_MTU_EXCHANGE_COMPLETE:
        g_mtu = att_event_mtu_exchange_complete_get_MTU(packet);
        break;
    case ATT_EVENT_CAN_SEND_NOW: {
        g_send_pending = false;
        if (g_con == HCI_CON_HANDLE_INVALID) break;
        uint8_t buf[512];
        uint32_t room = (uint32_t)(g_mtu > 3 ? g_mtu - 3 : 20);
        if (room > sizeof(buf)) room = sizeof(buf);
        uint32_t n = ring_peek(&g_tx, buf, room);
        if (n) {
            uint8_t rc = att_server_notify(g_con, TX_H, buf, (uint16_t)n);
            if (rc == ERROR_CODE_SUCCESS) { ring_drop(&g_tx, n); g_tx_total = g_tx_total + n; }
            else g_notify_fails = g_notify_fails + 1;
        }
        tx_pump();
        break;
    }
    default:
        break;
    }
}

static uint16_t att_read(hci_con_handle_t, uint16_t, uint16_t, uint8_t *, uint16_t) { return 0; }

static int att_write(hci_con_handle_t con, uint16_t handle, uint16_t mode, uint16_t offset,
                     uint8_t *buf, uint16_t size) {
    if (con != g_con) { g_other_writes = g_other_writes + 1; return 0; }
    if (mode != ATT_TRANSACTION_MODE_NONE || offset) return ATT_ERROR_REQUEST_NOT_SUPPORTED;
    if (handle == TX_CCC_H) {
        g_ccc_writes = g_ccc_writes + 1;
        g_notify = size >= 2 && (little_endian_read_16(buf, 0) & GATT_CLIENT_CHARACTERISTICS_CONFIGURATION_NOTIFICATION);
        return 0;
    }
    if (handle == RX_H) {
        if (ring_put(&g_rx, buf, size) != size) { g_rx_over = true; g_want_disc = true; }
        g_rx_total = g_rx_total + size;
        return 0;
    }
    return 0;
}

// --- randomness ----------------------------------------------------------------------------

static mbedtls_ctr_drbg_context g_drbg;
static bool    g_drbg_ok;
static RpcLock g_drbg_lock;

// From the hardware source in eight-byte pieces: the SDK's poll writes past a
// buffer that is not a multiple of eight (core/sshcrypto.cpp has the story).
static int entropy(void *, unsigned char *out, size_t n) {
    while (n) {
        unsigned char w[8];
        size_t got = 0;
        if (mbedtls_hardware_poll(nullptr, w, sizeof(w), &got) != 0 || got != sizeof(w))
            return MBEDTLS_ERR_CTR_DRBG_ENTROPY_SOURCE_FAILED;
        size_t take = n < sizeof(w) ? n : sizeof(w);
        memcpy(out, w, take);
        mbedtls_platform_zeroize(w, sizeof(w));
        out += take; n -= take;
    }
    return 0;
}

static int rng(void *, unsigned char *out, size_t n) {
    LockGuard g(&g_drbg_lock);
    if (!g_drbg_ok) {
        mbedtls_ctr_drbg_init(&g_drbg);
        static const unsigned char pers[] = "rpcortex-blelink";
        if (mbedtls_ctr_drbg_seed(&g_drbg, entropy, nullptr, pers, sizeof(pers) - 1) != 0) {
            mbedtls_ctr_drbg_free(&g_drbg);
            return MBEDTLS_ERR_CTR_DRBG_ENTROPY_SOURCE_FAILED;
        }
        g_drbg_ok = true;
    }
    while (n) {
        size_t take = n > MBEDTLS_CTR_DRBG_MAX_REQUEST ? MBEDTLS_CTR_DRBG_MAX_REQUEST : n;
        int rc = mbedtls_ctr_drbg_random(&g_drbg, out, take);
        if (rc) return rc;
        out += take; n -= take;
    }
    return 0;
}

// --- the credential file -------------------------------------------------------------------

static RpcLock g_cred_lock;

// The table, read from the file; null when there is no memory. Free with creds_free.
static BtCreds *creds_load(void) {
    BtCreds *t = (BtCreds *)calloc(1, sizeof(BtCreds));
    char *text = (char *)malloc(2048);
    if (!t || !text) { free(t); free(text); return nullptr; }
    uint32_t n = storage_read_file(CRED_PATH, (uint8_t *)text, 2047);
    btcred_parse(t, text, n);
    mbedtls_platform_zeroize(text, 2048);
    free(text);
    return t;
}
static void creds_free(BtCreds *t) { if (t) { btcred_wipe(t); free(t); } }
static bool creds_save(const BtCreds *t) {
    char *text = (char *)malloc(2048);
    if (!text) return false;
    uint32_t n = btcred_serialize(t, text, 2048);
    bool ok = t->n == 0 ? (storage_remove(CRED_PATH), true)
                        : (n > 0 && storage_write_file(CRED_PATH, (const uint8_t *)text, n));
    mbedtls_platform_zeroize(text, 2048);
    free(text);
    return ok;
}

// The handshake's lookup. An account that no longer exists, or that has no
// password (anyone may sign in as it), is not let in over the air whatever the
// file says.
static bool lookup(void *, const uint8_t id[BLE_ID_LEN], uint8_t secret[BLE_SECRET_LEN], char *user, size_t cap) {
    LockGuard g(&g_cred_lock);
    BtCreds *t = creds_load();
    if (!t) return false;
    const BtCred *c = btcred_find(t, id);
    bool ok = c && users_exists(c->user) && !users_is_nopass(c->user);
    if (ok) { memcpy(secret, c->secret, BLE_SECRET_LEN); snprintf(user, cap, "%s", c->user); }
    creds_free(t);
    return ok;
}

// --- the session -------------------------------------------------------------------------------

struct BleSess {
    BleSession ch;
    BleReader  rd;
    TaskTerm   term;
    RpcLock    out_lock;            // sealing in order, whichever task prints
    uint16_t   dom;
    volatile bool done, dead;
    char       user[BTCRED_USER_MAX];
    char       fmt[192];
    uint8_t    raw[256];            // RX bytes taken from the ring, not yet framed
    uint32_t   raw_n, raw_at;
    uint8_t    plain[BLE_PLAIN_MAX];
    uint32_t   pn, pp;
    uint8_t    msg[BLE_HDR + BLE_BODY_MAX];
};

static BleSess *volatile g_sess;

static void sess_fail(BleSess *s) {
    s->dead = true;
    g_want_disc = true;
    if (s->dom) intr_raise_in(s->dom);
}

// The next decrypted byte from the host, or -1.
static int sess_getkey(void *ctx) {
    BleSess *s = (BleSess *)ctx;
    if (s->pp < s->pn) return s->plain[s->pp++];
    if (s->dead) return -1;
    for (int rounds = 0; rounds < 8; rounds++) {
        if (s->raw_at >= s->raw_n) {
            s->raw_at = 0;
            s->raw_n = ring_get(&g_rx, s->raw, sizeof(s->raw));
            if (!s->raw_n) return -1;
        }
        const uint8_t *in = s->raw + s->raw_at;
        uint32_t n = s->raw_n - s->raw_at;
        uint8_t type; const uint8_t *body; uint32_t len;
        int k = ble_reader_next(&s->rd, &in, &n, &type, &body, &len);
        s->raw_at = s->raw_n - n;
        if (k < 0 || (k == 1 && type != BLE_T_DATA)) { sess_fail(s); return -1; }
        if (k == 1) {
            int m = ble_open(&s->ch, body, len, s->plain);
            if (m < 0) { log_add(LOG_K_WARN, "bt link: a record failed its check; closed"); sess_fail(s); return -1; }
            s->pn = (uint32_t)m; s->pp = 0;
            return s->pp < s->pn ? s->plain[s->pp++] : -1;
        }
    }
    return -1;
}

static void sess_hangup(void *ctx) { sess_fail((BleSess *)ctx); }
static bool sess_size(void *, uint16_t *cols, uint16_t *rows) { *cols = 80; *rows = 24; return false; }

// What the session prints: sealed in records of at most 1024 bytes, into the TX
// ring, waiting for room. Inside a critical section nothing may wait; output there
// is not worth a session, so the session ends instead (it never happens in link
// mode, whose output is frames written from the session's own task).
static void sess_sink(void *ctx, const char *d, uint32_t n) {
    BleSess *s = (BleSess *)ctx;
    LockGuard g(&s->out_lock);
    while (n && !s->dead) {
        uint32_t take = n > BLE_PLAIN_MAX ? BLE_PLAIN_MAX : n;
        int m = ble_seal(&s->ch, (const uint8_t *)d, take, s->msg);
        if (m < 0) { sess_fail(s); return; }
        uint32_t sent = 0;
        while (sent < (uint32_t)m) {
            sent += ring_put(&g_tx, s->msg + sent, (uint32_t)m - sent);
            if (sent == (uint32_t)m) break;
            if (s->dead || g_con == HCI_CON_HANDLE_INVALID || task_crit_active()) { sess_fail(s); return; }
            task_sleep_ms(2);
        }
        d += take; n -= take;
    }
}

static int sess_main(void *arg) {
    BleSess *s = (BleSess *)arg;
    session_attach(s->user, &s->term, s->dom);
    if (out_capture_begin_term(s->fmt, sizeof(s->fmt), sess_sink, s)) {
        intr_clear();
        char line[] = "link";
        shell_run_input(line);
        out_capture_end();
    }
    __atomic_store_n(&s->done, true, __ATOMIC_RELEASE);
    return 0;
}

bool blelink_is_current(void) {
    BleSess *s = g_sess;
    return s && task_shell()->term == &s->term;
}

// --- the bt-link task ---------------------------------------------------------------------------

static uint32_t g_hs_at[RATE_MAX];
static int g_hs_next;

static bool rate_ok(void) {
    uint32_t now = task_now_ms();
    if (g_hs_at[g_hs_next] && now - g_hs_at[g_hs_next] < RATE_WINDOW_MS) return false;
    g_hs_at[g_hs_next] = now ? now : 1;
    g_hs_next = (g_hs_next + 1) % RATE_MAX;
    return true;
}

static void send_plain(uint8_t type, const uint8_t *body, uint32_t len) {
    uint8_t hdr[3] = {type, (uint8_t)(len >> 8), (uint8_t)len};
    ring_put(&g_tx, hdr, 3);
    ring_put(&g_tx, body, len);
}

static void refuse(uint8_t why) {
    g_refused = g_refused + 1;
    send_plain(BLE_T_REFUSED, &why, 1);
    g_disc_after_tx = true;
}

// Between connections: the TX ring is the task's to empty only once btstack can no
// longer be reading it, which is when the connection is gone.
static void reset_between(void) {
    __atomic_store_n(&g_rx.tail, __atomic_load_n(&g_rx.head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    __atomic_store_n(&g_tx.head, __atomic_load_n(&g_tx.tail, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    g_want_disc = false;
    g_disc_after_tx = false;
    g_ready = true;
}

static void end_session(BleSess *s, int pid) {
    s->dead = true;
    if (s->dom) intr_raise_in(s->dom);
    for (int i = 0; i < 300 && !__atomic_load_n(&s->done, __ATOMIC_ACQUIRE); i++) task_sleep_ms(10);
    if (!__atomic_load_n(&s->done, __ATOMIC_ACQUIRE) && pid > 0) {
        task_kill(pid);
        for (int i = 0; i < 100 && !__atomic_load_n(&s->done, __ATOMIC_ACQUIRE); i++) task_sleep_ms(10);
    }
    g_sess = nullptr;
    if (s->dom) { sudo_grace_forget(s->dom); intr_domain_free(s->dom); }
    ble_session_free(&s->ch);
    mbedtls_platform_zeroize(s, sizeof(*s));
    free(s);
}

static int link_task(void *) {
    uint32_t seen = g_conn_gen;
    reset_between();
    while (g_on) {
        task_sleep_ms(TICK_MS);
        uint32_t gen = g_conn_gen;
        if (gen == seen) {
            // Nothing new. Between connections the board must be ready for the
            // next one, whatever happened to the last: a board left not ready
            // turns every connection away from then on.
            if (g_con == HCI_CON_HANDLE_INVALID && !g_ready && !g_sess) reset_between();
            continue;
        }
        seen = gen;
        // One that came and went between two looks: nothing to do but get ready.
        if (g_con == HCI_CON_HANDLE_INVALID) { reset_between(); continue; }

        // A connection: the handshake, within HANDSHAKE_MS.
        BleSess *s = (BleSess *)calloc(1, sizeof(BleSess));
        if (!s) { refuse(BLE_REF_BUSY); }
        uint32_t t0 = task_now_ms();
        int pid = -1;
        bool open = false;
        if (s) {
            ble_session_init(&s->ch, true);
            ble_reader_init(&s->rd);
        }
        while (s && g_on && g_con != HCI_CON_HANDLE_INVALID && !open && !g_disc_after_tx) {
            if (task_now_ms() - t0 > HANDSHAKE_MS || g_rx_over) { g_want_disc = true; break; }
            uint8_t chunk[128];
            uint32_t got = ring_get(&g_rx, chunk, sizeof(chunk));
            if (!got) { task_sleep_ms(5); continue; }
            const uint8_t *in = chunk;
            while (got && !open && !g_disc_after_tx) {
                uint8_t type; const uint8_t *body; uint32_t len;
                int k = ble_reader_next(&s->rd, &in, &got, &type, &body, &len);
                if (k == 0) break;
                if (k < 0) { g_want_disc = true; got = 0; break; }
                if (type == BLE_T_HELLO && s->ch.state == BLE_S_START) {
                    if (!rate_ok()) { refuse(BLE_REF_LATER); log_add(LOG_K_WARN, "bt link: too many handshakes, refused"); break; }
                    uint8_t accept[BLE_ACCEPT_LEN];
                    int rc = ble_board_hello(&s->ch, body, len, lookup, nullptr, rng, nullptr, accept, s->user, sizeof(s->user));
                    if (rc) { refuse((uint8_t)rc); log_add(LOG_K_WARN, "bt link: a host that is not paired was refused"); break; }
                    send_plain(BLE_T_ACCEPT, accept, sizeof(accept));
                } else if (type == BLE_T_FINISH && s->ch.state == BLE_S_WAIT_FINISH) {
                    if (ble_board_finish(&s->ch, body, len) != 0) {
                        refuse(BLE_REF_NOT_PAIRED);
                        log_addf(LOG_K_WARN, "bt link: a wrong proof for '%s', refused", s->user);
                        break;
                    }
                    open = true;
                    // Whatever arrived after FINISH is the session's first record.
                    if (got) { memcpy(s->raw, in, got); s->raw_n = got; s->raw_at = 0; got = 0; }
                } else {
                    g_want_disc = true;            // anything else before the handshake ends it
                    got = 0;
                    break;
                }
            }
        }

        if (open) {
            s->term.getkey = sess_getkey;
            s->term.hangup = sess_hangup;
            s->term.size = sess_size;
            s->term.ctx = s;
            s->term.hist = nullptr;
            s->dom = intr_domain_new();
            char name[TASK_NAME_MAX];
            snprintf(name, sizeof(name), "ble-%.11s", s->user);
            g_sess = s;
            pid = s->dom ? task_spawn(name, "(ble)", sess_main, s, TASK_STACK_SHELL, AFFINITY_ANY) : -1;
            if (pid < 0) { g_sess = nullptr; g_want_disc = true; }
            else log_addf(LOG_K_OK, "bt link: %s connected", s->user);
            while (pid > 0 && g_on && g_con != HCI_CON_HANDLE_INVALID && !__atomic_load_n(&s->done, __ATOMIC_ACQUIRE))
                task_sleep_ms(20);
            // Link mode has ended (BYE, the idle limit): what it said last goes out
            // before the connection is closed.
            if (pid > 0 && __atomic_load_n(&s->done, __ATOMIC_ACQUIRE)) g_disc_after_tx = true;
        }
        // Wait for the connection to go, then tidy up for the next. Never on while
        // it is still open: the rings are this connection's until it has gone.
        for (uint32_t t1 = task_now_ms(), asked = 0; g_con != HCI_CON_HANDLE_INVALID && g_on;) {
            uint32_t waited = task_now_ms() - t1;
            if (waited >= 3000 && waited - asked >= 3000) { g_want_disc = true; asked = waited; }   // a host not going
            task_sleep_ms(10);
        }
        if (s) {
            if (open) { end_session(s, pid); log_add(LOG_K_OK, "bt link: disconnected"); }
            else { ble_session_free(&s->ch); free(s); }
        }
        if (g_con == HCI_CON_HANDLE_INVALID) reset_between();
    }
    g_task_pid = 0;
    return 0;
}

// --- switching it on and off ----------------------------------------------------------------------

static const uint8_t kSvcUuidLE[16] = {   // de82d80e-6aa8-4de2-96bf-e3bf1102fae3, least significant byte first
    0xe3, 0xfa, 0x02, 0x11, 0xbf, 0xe3, 0xbf, 0x96, 0xe2, 0x4d, 0xa8, 0x6a, 0x0e, 0xd8, 0x82, 0xde};

static void build_adv(void) {
    uint8_t o = 0;
    g_adv[o++] = 2; g_adv[o++] = BLUETOOTH_DATA_TYPE_FLAGS; g_adv[o++] = 0x06;
    g_adv[o++] = 17; g_adv[o++] = BLUETOOTH_DATA_TYPE_COMPLETE_LIST_OF_128_BIT_SERVICE_CLASS_UUIDS;
    memcpy(g_adv + o, kSvcUuidLE, 16); o += 16;
    g_adv_len = o;
    snprintf(g_adv_name, sizeof(g_adv_name), "RPC %s", reg_get("System.Device_ID", "vela"));
    uint8_t nl = (uint8_t)strlen(g_adv_name);
    if (nl > 29) nl = 29;
    g_scan[0] = (uint8_t)(nl + 1); g_scan[1] = BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME;
    memcpy(g_scan + 2, g_adv_name, nl);
    g_scan_len = (uint8_t)(nl + 2);
}

static bool start(bool quiet) {
    if (g_on) return true;
    net_op_acquire();
    if (!net_core_ok() || !bt_stack_up()) {
        net_op_release();
        if (!quiet) out_err("Bluetooth is not available right now.");
        return false;
    }
    if (!g_rx.buf) g_rx.buf = (uint8_t *)malloc(RX_CAP);
    if (!g_tx.buf) g_tx.buf = (uint8_t *)malloc(TX_CAP);
    if (!g_rx.buf || !g_tx.buf) {
        free(g_rx.buf); free(g_tx.buf); g_rx.buf = g_tx.buf = nullptr;
        net_op_release();
        if (!quiet) out_err("Not enough memory for the Bluetooth link.");
        return false;
    }
    g_rx.head = g_rx.tail = g_tx.head = g_tx.tail = 0;
    g_ready = false;
    g_on = true;
    // The link task does the handshake (P-256, HKDF) and moves records; the commands
    // run in a session task of their own. Measured on a Pico W after three
    // handshakes: 1.7 of 8 KB. On the RP2040, 4 KB.
#if PICO_RP2040
    g_task_pid = task_spawn("bt-link", "(kernel)", link_task, nullptr, 4096, AFFINITY_ANY);
#else
    g_task_pid = task_spawn("bt-link", "(kernel)", link_task, nullptr, TASK_STACK_NET, AFFINITY_ANY);
#endif
    if (g_task_pid < 0) {
        g_on = false; g_task_pid = 0;
        free(g_rx.buf); free(g_tx.buf); g_rx.buf = g_tx.buf = nullptr;   // btstack never saw them: the link was off
        net_op_release();
        if (!quiet) out_err("No room for the link's task.");
        return false;
    }
    build_adv();
    cyw43_arch_lwip_begin();
    if (!g_att_ready) {
        att_server_init(profile_data, att_read, att_write);
        att_server_register_packet_handler(packet_handler);
        g_att_ready = true;
    }
    bd_addr_t none = {0, 0, 0, 0, 0, 0};
    gap_advertisements_set_params(0x00A0, 0x00A0, 0 /* ADV_IND: connectable */, 0, none, 0x07, 0);
    gap_advertisements_set_data(g_adv_len, g_adv);
    gap_scan_response_set_data(g_scan_len, g_scan);
    gap_advertisements_enable(1);
    btstack_run_loop_set_timer_handler(&g_tick, tick);
    btstack_run_loop_set_timer(&g_tick, TICK_MS);
    btstack_run_loop_add_timer(&g_tick);
    cyw43_arch_lwip_end();
    net_op_release();
    log_addf(LOG_K_OK, "bt link: on, advertising as '%s'", g_adv_name);
    return true;
}

static void stop(void) {
    if (!g_on) return;
    net_op_acquire();
    if (net_core_ok()) {
        cyw43_arch_lwip_begin();
        gap_advertisements_enable(0);
        if (g_con != HCI_CON_HANDLE_INVALID) gap_disconnect(g_con);
        cyw43_arch_lwip_end();
    }
    g_on = false;                               // the timer and the task stop on their own
    net_op_release();
    for (int i = 0; i < 500 && g_task_pid; i++) task_sleep_ms(10);
    if (!g_task_pid) {
        net_op_acquire();
        if (net_core_ok()) {
            cyw43_arch_lwip_begin();            // btstack cannot be in a callback while they go
            uint8_t *rx = g_rx.buf, *tx = g_tx.buf;
            g_rx.buf = g_tx.buf = nullptr;
            cyw43_arch_lwip_end();
            free(rx); free(tx);
        }
        net_op_release();
    }
    log_add(LOG_K_OK, "bt link: off");
}

bool blelink_available(void) { return true; }
bool blelink_on(void) { return g_on; }

void blelink_boot(void) {
    // A credential names its account; one whose account has gone (a restore, a
    // removal that did not come through `user del`) must not let in a later account
    // given the same name.
    {
        LockGuard g(&g_cred_lock);
        BtCreds *t = creds_load();
        if (t) {
            int gone = 0;
            for (int i = 0; i < t->n;) {
                if (!users_exists(t->c[i].user)) { gone += btcred_remove_user(t, t->c[i].user); i = 0; }
                else i++;
            }
            if (gone) { creds_save(t); log_addf(LOG_K_WARN, "bt link: %d credential(s) of accounts that no longer exist removed", gone); }
            creds_free(t);
        }
    }
    if (strcmp(reg_get("BT.Link", "off"), "on") == 0) start(true);
}

// --- pairing and the credential list ---------------------------------------------------------------

int blelink_pair(const char *user, const char *name, char id_hex[33], char secret_hex[65],
                 char *adv_name, uint32_t adv_cap, bool *on) {
    uint8_t id[16], secret[32];
    if (rng(nullptr, id, sizeof(id)) || rng(nullptr, secret, sizeof(secret))) return -4;
    int rc = 0;
    {
        LockGuard g(&g_cred_lock);
        BtCreds *t = creds_load();
        if (!t) return -3;
        int a = btcred_add(t, user, name, id, secret);
        if (a == -1) rc = -2;
        else if (a != 0 || !creds_save(t)) rc = -3;
        creds_free(t);
    }
    if (rc == 0) {
        btcred_hex(id, 16, id_hex);
        btcred_hex(secret, 32, secret_hex);
        if (!g_adv_name[0]) build_adv();
        snprintf(adv_name, adv_cap, "%s", g_adv_name);
        *on = g_on;
        log_addf(LOG_K_OK, "bt link: '%s' paired a host (%.8s)", user, id_hex);
    }
    mbedtls_platform_zeroize(secret, sizeof(secret));
    return rc;
}

void blelink_forget_user(const char *user) {
    int n = 0;
    {
        LockGuard g(&g_cred_lock);
        BtCreds *t = creds_load();
        if (!t) return;
        n = btcred_remove_user(t, user);
        if (n) creds_save(t);
        creds_free(t);
    }
    BleSess *s = g_sess;
    if (s && !strcmp(s->user, user)) sess_fail(s);
    if (n) log_addf(LOG_K_OK, "bt link: %d credential(s) of '%s' removed with the account", n, user);
}

int blelink_cmd(int argc, char **argv) {
    const char *sub = argc > 2 ? argv[2] : "status";
    if (!strcmp(sub, "status")) {
        BtCreds *t = nullptr;
        { LockGuard g(&g_cred_lock); t = creds_load(); }
        BleSess *s = g_sess;
        out_info("Bluetooth link (RPC Studio, LINK.md)");
        if (network_locked())
            out_multi("  State     off: the network is switched off ('network status')%s",
                      g_on ? "; once it is back on, it starts at the next boot or with 'sudo bt link on'" : "");
        else
            out_multi("  State     %s", g_on ? "on" : "off ('sudo bt link on' to start it)");
        if (g_on) out_multi("  Name      %s", g_adv_name);
        out_multi("  Session   %s", s ? s->user : (g_con != HCI_CON_HANDLE_INVALID ? "connecting" : "none"));
        out_multi("  Paired    %d of %d", t ? t->n : 0, BTCRED_MAX);
        out_multi("  Traffic   %u connection(s), %u turned away, %u refused; %u bytes in, %u out (%u send failures)",
                  (unsigned)g_conn_gen, (unsigned)g_turned_away, (unsigned)g_refused, (unsigned)g_rx_total,
                  (unsigned)g_tx_total, (unsigned)g_notify_fails);
        out_multi("  Now       notify %s (%u subscription writes, %u from elsewhere), MTU %u",
                  g_notify ? "on" : "off", (unsigned)g_ccc_writes, (unsigned)g_other_writes, (unsigned)g_mtu);
        creds_free(t);
        return 0;
    }
    if (!strcmp(sub, "on")) {
        reg_set("BT.Link", "on");
        persist_save_dirty();
        if (!start(false)) return 1;
        out_okp("bt", "Link on, advertising as '%s'. It starts again at every boot.", g_adv_name);
        out_multi("  Only hosts paired over USB or SSH can connect (BTPAIR, LINK.md).");
        return 0;
    }
    if (!strcmp(sub, "off")) {
        reg_set("BT.Link", "off");
        persist_save_dirty();
        if (blelink_is_current()) {
            out_okp("bt", "Link stopping; this session ends with it.");
            g_on = false;
            g_want_disc = true;
            return 0;
        }
        stop();
        out_okp("bt", "Link off.");
        return 0;
    }
    const char *me = session_user();
    bool admin = me && users_is_admin(me);
    if (!strcmp(sub, "list")) {
        LockGuard g(&g_cred_lock);
        BtCreds *t = creds_load();
        if (!t) { out_err("Not enough memory."); return 1; }
        if (!t->n) out_info("No hosts paired. A host pairs over USB or SSH (RPC Studio does it for you).");
        for (int i = 0; i < t->n; i++) {
            if (!admin && (!me || strcmp(me, t->c[i].user))) continue;
            char id[33];
            btcred_hex(t->c[i].id, 16, id);
            out_multi("  %.8s  %-12s %s", id, t->c[i].user, t->c[i].name);
        }
        creds_free(t);
        return 0;
    }
    if (!strcmp(sub, "revoke") || !strcmp(sub, "remove")) {
        if (argc < 4) { out_err("Usage: bt link revoke <id>   (the first 8 digits 'bt link list' shows are enough)"); return 1; }
        int rc;
        char who[BTCRED_USER_MAX] = "";
        {
            LockGuard g(&g_cred_lock);
            BtCreds *t = creds_load();
            if (!t) { out_err("Not enough memory."); return 1; }
            for (int i = 0; i < t->n; i++) {
                char id[33];
                btcred_hex(t->c[i].id, 16, id);
                if (!strncasecmp(id, argv[3], strlen(argv[3]))) snprintf(who, sizeof(who), "%s", t->c[i].user);
            }
            rc = btcred_revoke(t, argv[3], me, admin);
            if (rc == 1 && !creds_save(t)) rc = -9;
            creds_free(t);
        }
        switch (rc) {
        case 1:  out_ok("Revoked. That host can no longer connect.");
                 log_addf(LOG_K_OK, "bt link: a credential of '%s' revoked", who);
                 if (g_sess && !strcmp(g_sess->user, who)) sess_fail(g_sess);
                 return 0;
        case 0:  out_err("No paired host with that id."); return 1;
        case -1: out_err("More than one id starts like that; give more digits."); return 1;
        case -2: out_err("That host belongs to another account."); return 1;
        case -3: out_err("Give at least 4 digits of the id."); return 1;
        default: out_err("Could not write %s.", CRED_PATH); return 1;
        }
    }
    out_multi("Usage:");
    out_multi("  bt link [status]         on or off, the name, who is connected");
    out_multi("  sudo bt link on|off      start or stop it (and at every boot)");
    out_multi("  bt link list             the hosts paired (an admin sees everyone's)");
    out_multi("  bt link revoke <id>      a host can no longer connect");
    return 1;
}
