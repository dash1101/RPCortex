// link — the console as a framed request/response channel for host tools.
//
// The protocol is LINK.md at the root of the repository; this file is the
// device's half of it, and the two are kept in step. In short: no echo, no line
// editor, no colour; one request per line from the host; every answer a frame
// beginning with 0x1E, ending with exactly one OK or ERR.
//
// Runs on the shell's own task, as the logged-in account, so every request has
// exactly the permissions the same thing typed at the prompt would have.
#include "persist.h"
#include "command.h"
#include "out.h"
#include "interrupt.h"
#include "task.h"
#include "storage.h"
#include "loader.h"
#include "fsguard.h"
#include "session.h"
#include "kernel.h"
#include "netlock.h"
#include "path.h"
#include "sha256.h"
#include "b64.h"
#include "linkreq.h"
#include "sudo.h"
#include "users.h"
#include "logring.h"
#include "httproute.h"
#include "bridge.h"
#include "civil.h"
#include "pico/aon_timer.h"
#include <time.h>
#include "blelink.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/stdio_usb.h"

const char *fs_cwd(void);
int shell_run_line_now(char *line);

// The most output one EXEC hands back. Tried at this size, then halved down to
// 2 KB if the heap cannot spare it, so a busy device still answers.
#define LINK_EXEC_MAX  32768
// A transfer that goes quiet this long is abandoned and its partial file removed.
#define LINK_XFER_MS   10000
// The USB host not asserting DTR for this long means the port was closed.
#define LINK_GONE_MS   3000
// On SSH, link mode ends after this long with no request at all (hosts PING
// to stay): a phone that walks out of Wi-Fi range closes nothing, and the
// server has no other way to learn that the other end has gone.
#define LINK_REMOTE_IDLE_MS 90000

// Everything link mode needs that is bigger than a few words, in one block on
// the heap for as long as it runs. It sits on the shell's own stack otherwise,
// and an EXEC runs a whole shell line underneath it.
struct LinkState {
    char    req[LINK_LINE_MAX];               // the request being read
    char    cmd[LINK_LINE_MAX];               // EXEC's line, which the runner splits in place
    char    frame[LINK_LINE_MAX + 16];        // one frame being written
    uint8_t data[LINK_CHUNK];                 // one chunk of a file
};

static bool g_in_link;
// Whether link mode is running (a host tool on the console): output that is
// not part of a reply must not be written into its frames.
bool link_running(void) { return g_in_link; }
// Link mode on an SSH session (`ssh dev@board link`): its bytes come from that
// session's terminal, and the session ending (closed, dropped, stopped) has to
// end link mode too, or a phone walking out of Wi-Fi range would hold one of
// the server's sessions, and link mode, until a restart.
static bool g_link_remote;
// AUTH was used in this link session. Its grace is the console's, so it is
// forgotten when link mode ends: a host tool that has finished must not leave
// the serial console able to sudo for five more minutes without a password.
static bool g_link_authed;

// --- writing frames ---------------------------------------------------------

static void send_frame(LinkState *st, uint32_t n) {
    st->frame[n++] = '\n';
    // To whoever is linked: the console, or the SSH session's terminal (out_write
    // goes to the task's own terminal; out_console always to the serial port).
    if (g_link_remote) { out_write(st->frame, n); return; }
    out_console(st->frame, n);
    stdio_flush();
}

static void frame(LinkState *st, const char *fmt, ...) {
    st->frame[0] = 0x1E;
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(st->frame + 1, sizeof(st->frame) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((uint32_t)n > sizeof(st->frame) - 3) n = (int)sizeof(st->frame) - 3;
    send_frame(st, 1 + (uint32_t)n);
}

// TYPE then the bytes in base64. `n` is at most LINK_CHUNK.
static void frame_data(LinkState *st, const char *type, const uint8_t *d, uint32_t n) {
    uint32_t t = (uint32_t)strlen(type);
    st->frame[0] = 0x1E;
    memcpy(st->frame + 1, type, t);
    st->frame[1 + t] = ' ';
    uint32_t e = b64_encode(d, n, st->frame + 2 + t);
    send_frame(st, 2 + t + e);
}

#define ERR(st, code, ...) do { frame(st, "ERR " code " " __VA_ARGS__); } while (0)

// --- reading requests -------------------------------------------------------

enum ReadResult { RL_OK, RL_TIMEOUT, RL_INTR, RL_LONG, RL_GONE };

// One line, without its newline. `timeout_ms` 0 waits for ever; otherwise it is
// the longest gap between bytes. `watch_usb` ends the wait when the host has
// closed the port.
//
// Read a buffer at a time (intr_getkeys), not a byte at a time: one byte per
// call is a trip through the SDK's stdio and the USB stack for each, and that,
// not the flash, was what set the speed of `rpc put`. What is left in the
// buffer when the line is complete goes straight back (intr_unget), so nothing
// past this line is ever held here: a command an EXEC runs, polling for Ctrl+C,
// sees every byte after its own request, as it did when reading byte by byte.
static ReadResult read_line_inner(char *buf, uint32_t cap, uint32_t timeout_ms,
                                  bool watch_usb, uint32_t *len, char *rx, int *rx_n, int *rx_at);

static ReadResult read_line(char *buf, uint32_t cap, uint32_t timeout_ms,
                            bool watch_usb, uint32_t *len) {
    char rx[256];
    int rx_n = 0, rx_at = 0;
    ReadResult r = read_line_inner(buf, cap, timeout_ms, watch_usb, len, rx, &rx_n, &rx_at);
    if (rx_at < rx_n) intr_unget(rx + rx_at, rx_n - rx_at);
    return r;
}

static ReadResult read_line_inner(char *buf, uint32_t cap, uint32_t timeout_ms,
                                  bool watch_usb, uint32_t *len, char *rx, int *rx_n, int *rx_at) {
    uint32_t n = 0, last = task_now_ms(), gone_since = 0;
    bool over = false;
    for (;;) {
        int c = -1;
        if (*rx_at >= *rx_n) {
            *rx_at = 0;
            *rx_n = intr_getkeys(rx, 256);
            if (*rx_n < 0) *rx_n = 0;
        }
        if (*rx_at < *rx_n) c = (unsigned char)rx[(*rx_at)++];
        if (c < 0) {
            uint32_t now = task_now_ms();
            // A remote session's Ctrl+C, and its connection going, both raise
            // this task's interrupt (sshd.cpp); the bytes never carry a 0x03.
            if (g_link_remote && (intr_pending() || task_should_stop())) return RL_INTR;
            if (timeout_ms && now - last >= timeout_ms) return RL_TIMEOUT;
            if (watch_usb) {
                if (stdio_usb_connected()) gone_since = 0;
                else if (!gone_since) gone_since = now ? now : 1;
                else if (now - gone_since >= LINK_GONE_MS) return RL_GONE;
            }
            // A millisecond, not a yield: link mode mostly waits, and a yield
            // loop would hold a core at 100% doing it. Bytes already queued
            // are all read before this is reached again.
            // While a computer is attached the prompt's idle wait never runs,
            // so finished background jobs give their memory back here instead.
            task_release_finished();
            // And settings written behind (core/persist.h): the prompt that
            // would write them is not running while a computer holds the link.
            persist_flush_due();
            task_sleep_ms(1);
            continue;
        }
        last = task_now_ms();
        if (c == 0x03) return RL_INTR;
        if (c == '\r') continue;
        if (c == '\n') {
            if (over) return RL_LONG;
            buf[n] = 0;
            *len = n;
            return RL_OK;
        }
        if (n + 1 < cap) buf[n++] = (char)c;
        else over = true;
    }
}

// --- paths ------------------------------------------------------------------

// Resolve, then ask the same question the shell's commands ask, without
// printing: in link mode a refusal is a frame, not a line on the console.
static bool link_path(LinkState *st, const char *in, char *out, uint32_t cap, bool change) {
    if (!in[0]) { ERR(st, "badreq", "a path is needed"); return false; }
    if (!path_resolve(fs_cwd(), in, out, cap)) { ERR(st, "toolong", "path too long"); return false; }
    if (change ? fs_change_needs_sudo(out) : fs_read_needs_sudo(out)) {
        // An admin, a system path (or, to read, one holding passwords or keys)
        // and no grace: AUTH, then the same request again, gets it through.
        ERR(st, "sudo", "%s needs sudo: send AUTH first", out);
        return false;
    }
    if (change ? !fs_may_change(out) : !fs_may_read(out)) {
        ERR(st, "perm", "%s is protected for this account", out);
        return false;
    }
    return true;
}

// The file requests run with sudo while the session's grace holds, which AUTH
// starts: AUTH is the host saying "and do this as sudo". An EXEC is different:
// there, as at the prompt, a command needs `sudo` in front, and the grace only
// saves it asking.
struct LinkSudo {
    bool was;
    LinkSudo() {
        TaskShell *ts = task_shell();
        was = ts->elevated;
        if (!was && users_is_admin(session_user()) && sudo_grace_valid()) ts->elevated = true;
    }
    ~LinkSudo() { task_shell()->elevated = was; }
};

// --- the requests -----------------------------------------------------------

// The cwd travels percent-encoded (space as %20, % as %25) so the HELLO frame
// stays one key=value per space-separated word.
static void hello(LinkState *st) {
    char cwd[200];
    uint32_t o = 0;
    for (const char *p = fs_cwd(); *p && o + 4 < sizeof(cwd); p++) {
        if (*p == ' ' || *p == '%') { snprintf(cwd + o, 4, "%%%02X", (unsigned)*p); o += 3; }
        else cwd[o++] = *p;
    }
    cwd[o] = 0;
    const char *u = session_user();
#if PICO_RP2040
    const char *arch = "armv6m";
#elif defined(ESP_PLATFORM)
    // A host picks a package's code by this. There is no native Xtensa build, and
    // "xtensa" matches no ARM slice, which is the truth; packages reach this board
    // as WebAssembly builds (ESP32.md, packages).
    const char *arch = "xtensa";
#else
    const char *arch = "armv8m";
#endif
    // time=: the board's clock in Unix seconds (UTC), so a host can put it right
    // (a board has no battery-backed clock, and one without Wi-Fi has nothing
    // else to correct it). Left out while the clock is not running. A key a host
    // does not know is ignored, so this needs no protocol bump (LINK.md).
    char clock[24] = "";
    struct tm now;
    if (aon_timer_get_time_calendar(&now))
        snprintf(clock, sizeof(clock), " time=%lld", (long long)civil_epoch(&now));
    frame(st, "HELLO proto=%d os=%s build=%s board=%s arch=%s user=%s cwd=%s chunk=%d exec_max=%d bridge=%d ble=%d%s",
          LINK_PROTO, RPC_OS_VERSION, RPC_OS_BUILD, PICO_BOARD, arch, u ? u : "", cwd,
          LINK_CHUNK, LINK_EXEC_MAX, bridge_available() ? 1 : 0, blelink_available() ? 1 : 0, clock);
}

// An EXEC's output goes to the computer AS IT IS PRINTED, from the printing
// task, wherever that printed from: the same places a command at the console
// prints to the USB port from. Declined (kept in the buffer, sent at the next
// chance or at the end) where a write must not be made: an interrupt handler,
// a lock other than the filesystem's own, a stack too short for it
// (storage_write_safe_here asks exactly that, for the redirect's spill).
static bool exec_spill(void *ctx, const char *data, uint32_t len) {
    if (!storage_write_safe_here()) return false;
    LinkState *st = (LinkState *)ctx;
    for (uint32_t i = 0; i < len; i += LINK_CHUNK) {
        uint32_t m = len - i < LINK_CHUNK ? len - i : LINK_CHUNK;
        frame_data(st, "OUT", (const uint8_t *)data + i, m);
    }
    return true;
}

static void do_exec(LinkState *st, const char *line) {
    if (!line[0]) { ERR(st, "badreq", "EXEC needs a command"); return; }
    // The output buffer takes at most a quarter of what is free, so the command it
    // runs keeps the rest. 32 KB on a Pico, Pico 2 and Pico 2 W (about 150 KB
    // free); 8 KB on a Pico W, whose heap is 71 KB: there the full 32 KB left the
    // command 14 KB, and `pkg install` of a 7 KB package failed with "out of
    // memory" through RPC Studio while it worked at the console. Output beyond
    // the buffer is cut and the reply says truncated=1.
    //
    // Over the console the output is sent as it is printed (exec_spill), so
    // the buffer only holds what was printed where a frame cannot be written,
    // and a sixteenth will do: 2 KB on a Pico W. Those 6 KB were what a package
    // with a full TLS handshake to make was short of there (selftest 1.5's
    // https check passed at the console and failed through RPC Studio). Over
    // SSH or Bluetooth a frame goes out through the session's terminal, which
    // the capture sits on top of, so the output is held to the end as before.
    const bool stream = !g_link_remote;
    uint32_t cap = LINK_EXEC_MAX;
    const uint32_t room = heap_free();
    while (cap > 2048 && cap > room / (stream ? 16 : 4)) cap /= 2;
    char *out = nullptr;
    while (cap >= 2048 && !(out = (char *)malloc(cap))) cap /= 2;
    if (!out) { ERR(st, "busy", "not enough memory to run it"); return; }

    snprintf(st->cmd, sizeof(st->cmd), "%s", line);
    // Nothing the host sent may be left over to be read as the command's input,
    // and a Ctrl+C from before must not stop this one.
    intr_clear();
    intr_stash_clear();
    if (!(stream ? out_capture_begin_spill_all(out, cap, exec_spill, st)
                 : out_capture_begin_all(out, cap))) {
        free(out);
        ERR(st, "busy", "too many captures running at once");
        return;
    }
    // No password prompt: the keys come from a program, which would never
    // answer one. sudo uses the grace AUTH started, or says it needs one.
    TaskShell *ts = task_shell();
    ts->noprompt++;
    ts->sudo_flags &= (uint8_t)~SUDO_F_BLOCKED;
    int rc = shell_run_line_now(st->cmd);
    task_detach_console_leftovers();      // what the command left running is background now
    ts->noprompt--;
    bool blocked = ts->sudo_flags & SUDO_F_BLOCKED;
    ts->sudo_flags &= (uint8_t)~SUDO_F_BLOCKED;
    uint32_t n = out_capture_end();
    bool over = out_capture_overflowed();
    intr_clear();
    intr_stash_clear();

    for (uint32_t i = 0; i < n; i += LINK_CHUNK) {
        uint32_t m = n - i < LINK_CHUNK ? n - i : LINK_CHUNK;
        frame_data(st, "OUT", (const uint8_t *)out + i, m);
    }
    free(out);
    // What ran before the command that needed sudo has run; the host repeats
    // the line after AUTH. LINK.md says so.
    if (blocked) ERR(st, "sudo", "sudo needs a password: send AUTH, then the request again");
    else         frame(st, "OK rc=%d truncated=%d", rc ? 1 : 0, over ? 1 : 0);
}

// AUTH <base64 password>: the check sudo makes, without a prompt. Starts the
// grace for this session (the console's), as typing the password there would.
static void do_auth(LinkState *st, const char *rest) {
    char pw[USR_CRED_MAX];
    int32_t n = rest[0] ? b64_decode(rest, (uint32_t)strlen(rest), (uint8_t *)pw, sizeof(pw) - 1)
                        : -1;
    if (n < 0) { ERR(st, "badreq", "AUTH <password in base64>"); return; }
    pw[n] = 0;
    SudoCheck r = sudo_check_password(pw);
    for (unsigned i = 0; i < sizeof(pw); i++) ((volatile char *)pw)[i] = 0;
    switch (r) {
    case SUDO_OK:        g_link_authed = true;
                         frame(st, "OK grace=%u", (unsigned)(SUDO_GRACE_MS / 1000u)); break;
    case SUDO_WRONG:     ERR(st, "auth", "wrong password"); break;
    case SUDO_NOPASS:    ERR(st, "auth", "%s has no password, so it cannot use sudo", session_user()); break;
    case SUDO_NOT_ADMIN: ERR(st, "perm", "%s is not an admin", session_user()); break;
    default:             ERR(st, "perm", "nobody is signed in"); break;
    }
}

// BTPAIR <password> <name> (protocol 4): a credential for the Bluetooth link
// (LINK.md "Over Bluetooth"). Over the console or SSH only: those are the trusted
// links the credential is issued over, and a Bluetooth session must not be able to
// mint more of itself. The secret is in this one frame and nowhere else.
static uint32_t g_pair_fails;
static void do_btpair(LinkState *st, const char *rest) {
    if (!blelink_available()) { ERR(st, "unsupported", "this image has no Bluetooth"); return; }
    if (blelink_is_current()) { ERR(st, "perm", "pair over USB or SSH, not over the Bluetooth link"); return; }
    char pw[USR_CRED_MAX], name[48];
    const char *sp = strchr(rest, ' ');
    int32_t n = sp ? b64_decode(rest, (uint32_t)(sp - rest), (uint8_t *)pw, sizeof(pw) - 1) : -1;
    int32_t m = sp ? b64_decode(sp + 1, (uint32_t)strlen(sp + 1), (uint8_t *)name, sizeof(name) - 1) : -1;
    if (n < 0 || m < 0) { ERR(st, "badreq", "BTPAIR <password in base64> <name in base64>"); return; }
    pw[n] = 0;
    name[m > 32 ? 32 : m] = 0;
    const char *who = session_user();
    bool good = who && who[0] && !users_is_nopass(who) && users_verify(who, pw);
    for (unsigned i = 0; i < sizeof(pw); i++) ((volatile char *)pw)[i] = 0;
    if (!good) {
        // As AUTH does: a second, longer with every three in a row.
        uint32_t k = ++g_pair_fails, step = (k - 1) / 3;
        if (k % 3 == 0) log_addf(LOG_K_WARN, "bt link: %u wrong passwords in a row pairing '%s'", (unsigned)k, who ? who : "");
        task_sleep_ms(step >= 5 ? 30000u : (1000u << step));
        ERR(st, "auth", "%s", who && users_is_nopass(who) ? "an account with no password cannot pair" : "wrong password");
        return;
    }
    g_pair_fails = 0;
    char id[33], secret[65], adv[32];
    bool on = false;
    int rc = blelink_pair(who, name, id, secret, adv, sizeof(adv), &on);
    if (rc == -2) { ERR(st, "full", "8 hosts are paired already; 'bt link revoke' one"); return; }
    if (rc != 0) { ERR(st, "io", "could not store the credential"); return; }
    char adv_enc[96];
    uint32_t o = 0;
    for (const char *p = adv; *p && o + 4 < sizeof(adv_enc); p++) {
        if (*p == ' ' || *p == '%') { snprintf(adv_enc + o, 4, "%%%02X", (unsigned)*p); o += 3; }
        else adv_enc[o++] = *p;
    }
    adv_enc[o] = 0;
    frame(st, "OK id=%s secret=%s name=%s on=%d", id, secret, adv_enc, on ? 1 : 0);
    for (unsigned i = 0; i < sizeof(secret); i++) ((volatile char *)secret)[i] = 0;
    for (unsigned i = 0; i < sizeof(st->frame); i++) ((volatile char *)st->frame)[i] = 0;
}

// BRIDGE [on|off] (protocol 3): the host will, or will no longer, answer the
// fetch requests a command sends when this image has no network of its own.
// The offer is the USB connection's, not link mode's, so BYE leaves it standing
// for the terminal a host hands the port to next (bridge.cpp says when it ends).
static void do_bridge(LinkState *st, const char *rest) {
    bool on = !strcmp(rest, "on"), off = !strcmp(rest, "off");
    if (rest[0] && !on && !off) { ERR(st, "badreq", "BRIDGE on|off"); return; }
    if (!bridge_available()) {
        ERR(st, "nobridge", "this image has a network of its own");
        return;
    }
    if (on && network_locked()) { ERR(st, "netoff", "the network is switched off on this board"); return; }
    if (on || off) bridge_set_offer(on);
    frame(st, "OK bridge=%s chunk=%d", bridge_offered() ? "on" : "off", BRIDGE_CHUNK);
}

static void do_put(LinkState *st, const char *rest) {
    uint32_t size = 0;
    char want[65];
    const char *rp = nullptr;
    if (!link_parse_put(rest, &size, want, &rp)) {
        ERR(st, "badreq", "PUT <size> <sha256> <path>");
        return;
    }
    char path[200];
    LinkSudo sudo;
    if (!link_path(st, rp, path, sizeof(path), /*change*/true)) return;
    bool is_dir = false;
    if (storage_stat(path, &is_dir, nullptr) && is_dir) {
        ERR(st, "nofile", "%s is a directory", path);
        return;
    }
    if (!storage_would_fit(size)) {
        ERR(st, "nospace", "%lu bytes free", (unsigned long)storage_free_bytes());
        return;
    }
    void *sink = storage_open_sink(path);
    if (!sink) { ERR(st, "io", "could not open %s for writing", path); return; }

    Sha256Ctx sha;
    sha256_init(&sha);
    // window: how many D lines the host may send before the first is
    // acknowledged. Two keeps the next line already waiting in the USB buffer
    // while this one is written, so the round trip stops adding to every
    // chunk. Nothing overflows: USB holds the host off (NAK) until there is
    // room, and read_line puts back what it read past a line.
    frame(st, "READY chunk=%d window=%d", LINK_CHUNK, LINK_PUT_WINDOW);

    uint32_t got = 0;
    const char *fail_code = nullptr, *fail_msg = nullptr;
    while (got < size) {
        uint32_t n = 0;
        ReadResult r = read_line(st->req, sizeof(st->req), LINK_XFER_MS, false, &n);
        if (r == RL_TIMEOUT) { fail_code = "timeout"; fail_msg = "nothing from the host for 10 s"; break; }
        if (r == RL_INTR || (r == RL_OK && !strcmp(st->req, "CANCEL"))) {
            fail_code = "cancelled"; fail_msg = "cancelled by the host"; break;
        }
        if (r != RL_OK || n < 3 || st->req[0] != 'D' || st->req[1] != ' ') {
            fail_code = "badreq"; fail_msg = "expected a D line"; break;
        }
        int32_t m = b64_decode(st->req + 2, n - 2, st->data, sizeof(st->data));
        if (m <= 0 || got + (uint32_t)m > size) {
            fail_code = "badreq"; fail_msg = "bad or oversized D line"; break;
        }
        if (!storage_sink_write(sink, st->data, (uint32_t)m)) {
            fail_code = "io"; fail_msg = "the filesystem refused the write"; break;
        }
        sha256_update(&sha, st->data, (size_t)m);
        got += (uint32_t)m;
        frame(st, "ACK %lu", (unsigned long)got);
    }
    bool closed = storage_close_sink(sink);
    if (fail_code) {
        storage_remove(path);
        frame(st, "ERR %s %s", fail_code, fail_msg);
        return;
    }
    uint8_t dg[SHA256_DIGEST_LEN];
    char hex[65];
    sha256_final(&sha, dg);
    hex_encode(dg, sizeof(dg), hex);
    if (!closed) { storage_remove(path); ERR(st, "io", "the last write did not complete"); return; }
    if (strcmp(hex, want) != 0) {
        storage_remove(path);
        ERR(st, "digest", "received %s; nothing was kept", hex);
        return;
    }
    frame(st, "OK sha=%s", hex);
}

static void do_get(LinkState *st, const char *rest) {
    char path[200];
    LinkSudo sudo;
    if (!link_path(st, rest, path, sizeof(path), /*change*/false)) return;
    bool is_dir = false;
    if (!storage_stat(path, &is_dir, nullptr)) { ERR(st, "nofile", "there is no %s", path); return; }
    if (is_dir) { ERR(st, "nofile", "%s is a directory", path); return; }
    AppSource src;
    void *h = nullptr;
    if (!storage_open_source(path, &src, &h)) { ERR(st, "io", "could not open %s", path); return; }

    frame(st, "SIZE %lu", (unsigned long)src.size);
    Sha256Ctx sha;
    sha256_init(&sha);
    const char *fail_code = nullptr, *fail_msg = nullptr;
    for (uint32_t off = 0; off < src.size; ) {
        uint32_t m = src.size - off < LINK_CHUNK ? src.size - off : LINK_CHUNK;
        int r = src.read(src.ctx, off, st->data, m);
        if (r != (int)m) { fail_code = "io"; fail_msg = "the filesystem refused a read"; break; }
        sha256_update(&sha, st->data, m);
        frame_data(st, "D", st->data, m);
        off += m;
        uint32_t n = 0;
        ReadResult rr = read_line(st->req, sizeof(st->req), LINK_XFER_MS, false, &n);
        if (rr == RL_TIMEOUT) { fail_code = "timeout"; fail_msg = "nothing from the host for 10 s"; break; }
        if (rr == RL_INTR || (rr == RL_OK && !strcmp(st->req, "CANCEL"))) {
            fail_code = "cancelled"; fail_msg = "cancelled by the host"; break;
        }
        if (rr != RL_OK || st->req[0] != 'A') { fail_code = "badreq"; fail_msg = "expected A"; break; }
    }
    storage_close_source(h);
    if (fail_code) { frame(st, "ERR %s %s", fail_code, fail_msg); return; }
    uint8_t dg[SHA256_DIGEST_LEN];
    char hex[65];
    sha256_final(&sha, dg);
    hex_encode(dg, sizeof(dg), hex);
    frame(st, "OK sha=%s", hex);
}

struct LsCtx { LinkState *st; uint32_t n; };

static void do_ls(LinkState *st, const char *rest) {
    char path[200];
    LinkSudo sudo;
    if (!link_path(st, rest[0] ? rest : ".", path, sizeof(path), /*change*/false)) return;
    bool is_dir = false;
    if (!storage_stat(path, &is_dir, nullptr)) { ERR(st, "nofile", "there is no %s", path); return; }
    if (!is_dir) { ERR(st, "nofile", "%s is not a directory", path); return; }
    LsCtx c{st, 0};
    bool ok = storage_walk(path, [](void *ctx, const char *name, bool d, uint32_t size) {
        LsCtx *x = (LsCtx *)ctx;
        frame(x->st, "E %c %lu %s", d ? 'd' : 'f', (unsigned long)(d ? 0 : size), name);
        x->n++;
    }, &c);
    if (!ok) { ERR(st, "io", "could not read %s", path); return; }
    frame(st, "OK n=%lu", (unsigned long)c.n);
}

static void do_stat(LinkState *st, const char *rest) {
    char path[200];
    LinkSudo sudo;
    if (!link_path(st, rest, path, sizeof(path), /*change*/false)) return;
    bool is_dir = false;
    uint32_t size = 0;
    if (!storage_stat(path, &is_dir, &size)) { ERR(st, "nofile", "there is no %s", path); return; }
    frame(st, "OK type=%c size=%lu", is_dir ? 'd' : 'f', (unsigned long)(is_dir ? 0 : size));
}

// --- the command ------------------------------------------------------------

static int cmd_link(int, char **) {
    // At the console's prompt, or on an SSH session: those are the two places
    // that read keys. An SSH session reads its own connection's, through its
    // terminal, and never the console's.
    bool remote = task_shell()->term != nullptr;
    if (!remote && task_shell_pid() && task_self() != task_shell_pid()) {
        out_err("'link' talks to a host tool over the console or SSH, so it runs only at a prompt.");
        return 1;
    }
    if (g_in_link) { out_err("Link mode is already running (one host tool at a time)."); return 1; }

    LinkState *st = (LinkState *)malloc(sizeof(LinkState));
    if (!st) { out_err("Not enough memory for link mode."); return 1; }
    // The console's bytes are claimed for the length of link mode; an SSH
    // session's are its own already.
    bool claimed = false;
    if (!remote) {
        if (!intr_input_claim()) {
            free(st);
            out_err("Another transfer has the console.");
            return 1;
        }
        claimed = true;
    }

    out_multi("Link mode, for host tools (LINK.md). Ctrl+C returns to the prompt.");
    out_flush();
    g_in_link = true;
    g_link_remote = remote;
    // Watch for the port closing only if it was open to begin with: on a UART
    // console (the emulator) there is no DTR to watch. A remote session has
    // its own way of ending (above, in the line reader).
    bool watch = !remote && stdio_usb_connected();
    intr_clear();
    intr_stash_clear();
    hello(st);

    for (;;) {
        uint32_t n = 0;
        ReadResult r = read_line(st->req, sizeof(st->req), remote ? LINK_REMOTE_IDLE_MS : 0, watch, &n);
        if (r == RL_INTR || r == RL_GONE) break;
        if (r == RL_TIMEOUT) break;                // remote only: nobody there any more
        if (r == RL_LONG) { ERR(st, "badreq", "line too long"); continue; }
        if (r != RL_OK || n == 0) continue;
        LinkReq q;
        if (!link_parse(st->req, &q)) { ERR(st, "badreq", "no verb"); continue; }
        if      (!strcmp(q.verb, "PING"))  frame(st, "OK");
        else if (!strcmp(q.verb, "HELLO")) { hello(st); frame(st, "OK"); }
        else if (!strcmp(q.verb, "EXEC"))  do_exec(st, q.rest);
        else if (!strcmp(q.verb, "PUT"))   do_put(st, q.rest);
        else if (!strcmp(q.verb, "GET"))   do_get(st, q.rest);
        else if (!strcmp(q.verb, "LS"))    do_ls(st, q.rest);
        else if (!strcmp(q.verb, "STAT"))  do_stat(st, q.rest);
        else if (!strcmp(q.verb, "AUTH"))  do_auth(st, q.rest);
        else if (!strcmp(q.verb, "BRIDGE")) do_bridge(st, q.rest);
        else if (!strcmp(q.verb, "BTPAIR")) do_btpair(st, q.rest);
        else if (!strcmp(q.verb, "BYE"))   { frame(st, "OK"); break; }
        // A D line the host had already sent when a PUT failed (window above).
        // The PUT's ERR has told it; answering this too would be read as the
        // reply to its next request.
        else if (!strcmp(q.verb, "D"))     continue;
        else ERR(st, "badreq", "unknown verb %s", q.verb);
    }

    // However it ended (BYE, Ctrl+C, the port closing), the host is told. A
    // stray 0x03 arriving just after a final frame used to end link mode with
    // nothing on the wire, and the host's next request landed at the prompt.
    frame(st, "BYE");
    if (g_link_authed) { sudo_grace_forget(task_shell()->intr_dom); g_link_authed = false; }
    g_in_link = false;
    g_link_remote = false;
    intr_clear();
    intr_stash_clear();
    free(st);
    if (claimed) intr_input_release();
    out_multi("Left link mode.");
    return 0;
}

// The console's console mirror (shell/display.cpp) keeps link mode's frames off the screen.
bool link_in_progress(void) { return g_in_link && !g_link_remote; }

void link_register(void) {
    static const Command c{"link", "framed mode for RPC Studio and host tools", cmd_link, nullptr};
    cmd_register(&c);
}
