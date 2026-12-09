// The TLS handshake pump: where an HTTPS or package TLS handshake runs.
//
// THE PROBLEM. lwIP's TLS layer ran mbedtls_ssl_handshake() inside its receive
// callback, and on a W board lwIP's callbacks run in the cyw43 async_context's
// low-priority interrupt on core 0. A full handshake (the certificate chain, the
// server's signature over its key share, ECDHE) is several elliptic curve
// operations, and on a Pico W that interrupt held core 0 for 1.6 s
// (raw.githubusercontent.com) to 3.6 s (github.com): the USB console, SSH sessions
// and the shell all stood still, and `ps -s` put it down to "interrupt handler 47".
//
// WHY NOT SIMPLY A TASK. The scheduler is cooperative: the 100 ms tick only ever
// ends a task that will not stop, it never switches one out. A task running the
// same handshake would hold the core exactly as long as the interrupt did. So two
// things are needed together:
//
//   1. The handshake leaves the interrupt. lwIP's callbacks only queue the bytes
//      and say there is work (os/patches/altcp-tls-task.patch); this task runs it.
//      It holds nothing while it computes, and takes the network (NetOwn) and
//      lwIP's lock only for the moments mbedTLS reads or writes bytes.
//   2. The arithmetic yields. Every field multiplication of every curve goes
//      through mbedtls_mpi_mul_mpi, called from ecp.c into bignum.c, so the linker
//      can wrap it (-Wl,--wrap, os/CMakeLists.txt). On this task, in thread mode,
//      with no lock held, the wrapper gives the core back once TLS_SLICE_US has
//      passed. A scalar multiplication passes through it thousands of times.
//
// RESTARTABLE ECC (MBEDTLS_ECP_RESTARTABLE) WAS THE OTHER CANDIDATE, AND IS NOT
// ENOUGH. In Mbed TLS 3.6 it covers a TLS 1.2 client only for ECDHE-ECDSA suites:
// not ECDHE-RSA (most of the web), not X25519 (what servers pick for the key
// exchange), and no RSA signature at all. A dedicated async_context on core 1 only
// moves the multi-second hold to the other core, which runs every unpinned task.
//
//   3. Two loops are one call each and cannot be wrapped: modular exponentiation
//      (an RSA signature check on a certificate) and modular inverse (the end of
//      every scalar multiplication), both inside bignum_core.c.
//      os/patches/mbedtls-yield.patch calls mbedtls_rpc_crypto_point() from them,
//      placed by loop counter only, so the constant-time code stays so.
//
// os/host/tlsyield_test.cpp builds Mbed TLS the same way and fails if any of the
// handshake's operations stops passing these points. `ps -s` shows the longest
// stretch this task ran, and a handshake whose longest stretch passes
// TLS_REPORT_US says so in `log`.
//
// WHY CORE 0. The pump runs where the radio is (AFFINITY_CORE0, the core that
// brought cyw43 up), so its lwIP moments need no migration, and all of Mbed TLS's
// shared state stays on one core as before: the random number generator every TLS
// connection shares is used by the pump's handshake and by altcp_write on another
// connection, and on one cooperative core those can never be part-way through
// each other (the pump yields only inside the bignum wrappers, never inside the
// generator).
//
// ONLY WHILE NEEDED. The task is started by the first connect (altcp_tls's
// connect calls rpc_tls_need_pump) and ends once no handshake is under way, so a
// board that is not handshaking pays nothing for it.
//
// DEVICE-UNCONFIRMED where this comment says so below; the measured figures are in
// CHANGELOG.md.

#include "task.h"
#include "netown.h"
#include "logring.h"
#include "out.h"
#include "tlsq.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "mbedtls/bignum.h"

extern "C" int altcp_tls_pump_turn(void);       // os/patches/altcp-tls-task.patch
extern "C" int altcp_tls_pump_idle(void);

// How long the pump computes before it gives the core back. Short against the
// 100 ms the console and SSH should never wait; long against a context switch,
// which is a few microseconds, so the handshake is barely slower for it.
#define TLS_SLICE_US   10000u
// A handshake whose longest stretch passed this says so in the log.
#define TLS_REPORT_US  50000u

// Measured with a 6 KB stack on a Pico W (DEVICE-UNCONFIRMED: see CHANGELOG for the
// high-water mark this was sized from).
#if PICO_RP2040
#define PUMP_STACK  6144
#else
#define PUMP_STACK  8192
#endif

static volatile int  g_pump_pid;     // 0: not running
static volatile bool g_work;         // lwIP's callbacks say there is a turn to take

// The turn in progress, written only by the pump.
static bool     g_in_turn;
static uint32_t g_resumed_us;        // when the pump last got the core back
static uint32_t g_turn_cpu, g_turn_longest, g_turn_yields;

// For `ps -s`.
struct TlsStats {
    uint32_t count, failed;
    uint32_t worst_us;               // longest stretch without yielding, any handshake
    char     worst_host[40];
    uint32_t last_ms, last_cpu_us, last_longest_us, last_yields, last_turns;
    int      last_ret;
    char     last_host[40];
    uint32_t stack_used, stack_size;
    bool     log_pending;
};
static TlsStats g_stats;

static inline bool is_pump(void) { return g_pump_pid && task_self() == g_pump_pid; }

static inline void stretch_end(uint32_t now) {
    uint32_t d = now - g_resumed_us;
    g_turn_cpu += d;
    if (d > g_turn_longest) g_turn_longest = d;
}

// The yield point inside the arithmetic. Runs thousands of times a handshake, on
// every task that does bignum maths (SSH, the Bluetooth link), so the cheap tests
// come first and everything else returns at once.
static void crypto_point(void) {
    if (!g_in_turn || !is_pump()) return;
    uint32_t now = time_us_32();
    bool locked = task_crit_active() || net_op_held();
    if (!tlsq_yield_now(true, __get_current_exception() != 0, locked, now, g_resumed_us, TLS_SLICE_US))
        return;
    stretch_end(now);
    g_turn_yields++;
    task_yield();
    g_resumed_us = time_us_32();
}

// The hook os/patches/mbedtls-yield.patch puts in bignum_core.c's two loops.
extern "C" void mbedtls_rpc_crypto_point(void) { crypto_point(); }

extern "C" int __real_mbedtls_mpi_mul_mpi(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *B);
extern "C" int __wrap_mbedtls_mpi_mul_mpi(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *B) {
    crypto_point();
    return __real_mbedtls_mpi_mul_mpi(X, A, B);
}
extern "C" int __real_mbedtls_mpi_exp_mod(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *E,
                                          const mbedtls_mpi *N, mbedtls_mpi *prec_RR);
extern "C" int __wrap_mbedtls_mpi_exp_mod(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *E,
                                          const mbedtls_mpi *N, mbedtls_mpi *prec_RR) {
    crypto_point();
    int r = __real_mbedtls_mpi_exp_mod(X, A, E, N, prec_RR);
    crypto_point();
    return r;
}
// RSA's public operation (a signature check) comes this way: rsa.c, mbedtls_rsa_public.
extern "C" int __real_mbedtls_mpi_exp_mod_unsafe(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *E,
                                                 const mbedtls_mpi *N, mbedtls_mpi *prec_RR);
extern "C" int __wrap_mbedtls_mpi_exp_mod_unsafe(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *E,
                                                 const mbedtls_mpi *N, mbedtls_mpi *prec_RR) {
    crypto_point();
    int r = __real_mbedtls_mpi_exp_mod_unsafe(X, A, E, N, prec_RR);
    crypto_point();
    return r;
}
extern "C" int __real_mbedtls_mpi_inv_mod(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *N);
extern "C" int __wrap_mbedtls_mpi_inv_mod(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *N) {
    crypto_point();
    return __real_mbedtls_mpi_inv_mod(X, A, N);
}

// --- what the patched TLS layer calls -------------------------------------------

// The network for one moment of the pump's: the operation lock (which also puts
// the caller on the radio's core), then lwIP's. With the radio down there is no
// driver to lock, and lwIP must not be entered at all (AGENTS.md, Networking).
extern "C" int rpc_tls_lock(void) {
    net_op_acquire();
    if (!net_core_ok()) return -1;
    if (!net_radio_is_up()) return 0;
    cyw43_arch_lwip_begin();
    return 1;
}

extern "C" void rpc_tls_unlock(int how) {
    if (how == 1) cyw43_arch_lwip_end();
    net_op_release();
}

// From lwIP's callbacks: an interrupt. One store.
extern "C" void rpc_tls_kick(void) { g_work = true; }

extern "C" void rpc_tls_retry_wait(void) { task_sleep_ms(5); }

extern "C" uint32_t rpc_tls_now_ms(void) { return task_now_ms(); }

extern "C" void rpc_tls_turn_begin(void) {
    g_turn_cpu = g_turn_longest = g_turn_yields = 0;
    g_resumed_us = time_us_32();
    g_in_turn = true;
}

extern "C" void rpc_tls_turn_end(uint32_t *cpu_us, uint32_t *longest_us, uint32_t *yields) {
    stretch_end(time_us_32());
    g_in_turn = false;
    *cpu_us = g_turn_cpu;
    *longest_us = g_turn_longest;
    *yields = g_turn_yields;
}

// Under lwIP's lock, or with the connection gone: plain stores, no lock, no log.
extern "C" void rpc_tls_handshake_over(const char *host, int ret, uint32_t ms, uint32_t cpu_us,
                                       uint32_t longest_us, uint32_t yields, uint32_t turns) {
    TlsStats &s = g_stats;
    s.count++;
    if (ret) s.failed++;
    snprintf(s.last_host, sizeof s.last_host, "%s", host ? host : "?");
    s.last_ms = ms; s.last_cpu_us = cpu_us; s.last_longest_us = longest_us;
    s.last_yields = yields; s.last_turns = turns; s.last_ret = ret;
    if (longest_us > s.worst_us) {
        s.worst_us = longest_us;
        snprintf(s.worst_host, sizeof s.worst_host, "%s", s.last_host);
    }
    if (longest_us >= TLS_REPORT_US) s.log_pending = true;
}

static int pump_main(void *) {
    // Nobody's foreground command: the console's Ctrl+C is not for this.
    task_shell()->intr_detached = true;
    g_pump_pid = task_self();
    for (;;) {
        // A kernel task. Ended part-way, it would leave a handshake nobody runs
        // until the next connection starts another pump.
        task_clear_stop();
        g_work = false;
        int r = altcp_tls_pump_turn();
        if (g_stats.log_pending) {
            g_stats.log_pending = false;
            log_addf(LOG_K_WARN, "tls: %s handshake ran %lu ms without yielding (%lu ms of crypto, %lu yields)",
                     g_stats.last_host, (unsigned long)(g_stats.last_longest_us / 1000u),
                     (unsigned long)(g_stats.last_cpu_us / 1000u), (unsigned long)g_stats.last_yields);
        }
        if (r == 1) { task_yield(); continue; }          // between turns too
        if (r == 2) { task_sleep_ms(10); continue; }     // lwIP had no room to write
        // Nothing to do now (0), or the radio is down (-1). Stop if nothing is
        // under way; a connection mid-handshake keeps the pump waiting for it.
        int how = rpc_tls_lock();
        bool idle = how >= 0 && altcp_tls_pump_idle();
        if (idle) {
            const TaskInfo *me = task_current();
            if (me && me->stack_used > g_stats.stack_used) g_stats.stack_used = me->stack_used;
            if (me) g_stats.stack_size = me->stack_size;
            g_pump_pid = 0;
        }
        rpc_tls_unlock(how);
        if (idle) return 0;
        // Waiting on the server. lwIP's callback sets g_work; 4 ms is a few
        // milliseconds on a flight that takes tens, and few wakes for the shell.
        for (int i = 0; i < 50 && !g_work; i++) task_sleep_ms(4);
    }
}

// From altcp_tls's connect: task context, the network and lwIP's lock held.
// task_spawn takes only the scheduler's spinlock and the heap's, so this cannot
// yield inside lwIP's lock.
extern "C" int rpc_tls_need_pump(void) {
    if (g_pump_pid) return 1;
    if (__get_current_exception()) return 0;
    int pid = task_spawn("tls", "(kernel)", pump_main, nullptr, PUMP_STACK, AFFINITY_CORE0);
    if (pid < 0) return 0;
    g_pump_pid = pid;
    return 1;
}

// `ps -s`: what the handshakes cost, and the stretch that matters.
void tls_pump_report(void) {
    const TlsStats &s = g_stats;
    if (!s.count) return;
    out_multi("  TLS handshakes (run by the 'tls' task, yielding every %u ms): %lu, %lu failed",
              (unsigned)(TLS_SLICE_US / 1000u), (unsigned long)s.count, (unsigned long)s.failed);
    out_multi("    longest without yielding %lu.%lu ms (%s)",
              (unsigned long)(s.worst_us / 1000u), (unsigned long)((s.worst_us / 100u) % 10u), s.worst_host);
    out_multi("    last: %s, %lu ms, %lu ms of it computing, %lu yields, %lu turns%s",
              s.last_host, (unsigned long)s.last_ms, (unsigned long)(s.last_cpu_us / 1000u),
              (unsigned long)s.last_yields, (unsigned long)s.last_turns, s.last_ret ? ", failed" : "");
    if (s.stack_size)
        out_multi("    stack: %lu of %lu bytes at most", (unsigned long)s.stack_used, (unsigned long)s.stack_size);
}
