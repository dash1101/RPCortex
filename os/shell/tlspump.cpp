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
// WHOSE STACK. The interrupt the handshake used to run in borrowed whatever stack
// it landed on; a task of its own costs a stack out of the heap for as long as a
// handshake is under way, and on a Pico W with an SSH session open that was the
// margin a certificate check needed (github.com's P-384 check, then a full
// raw.githubusercontent.com one, ran out of memory). So the task that is waiting
// for the handshake takes its turns itself (tls_pump_help, from httptransport's
// and netpkg's waits) when its stack has INLINE_STACK left, moving to core 0 for
// the turn. Only a connection opened from a smaller stack (a package's) starts
// the 'tls' task (rpc_tls_need_pump), which ends once no handshake is under way.
// One turn runs at a time, whoever runs it.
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

// The pump's stack comes out of the heap for as long as a handshake is under way,
// and on a Pico W that is the margin a handshake has: 6 KB here was enough to make
// github.com's P-384 signature check run out of memory with one SSH session open.
// Measured on a Pico W (ps -s, "stack: ... at most"): 2776 bytes at most over
// ECDHE P-256 and X25519, ECDSA P-384 and RSA-4096 checks, with the interrupts
// that landed on it. An overflow is caught by the stack guard, not corruption.
// The Pico 2 W's figure is DEVICE-UNCONFIRMED, so it keeps more room.
#if PICO_RP2040
#define PUMP_STACK  4096
#else
#define PUMP_STACK  6144
#endif

// Stack a waiting task needs left to take a turn itself: a turn's own use, measured
// at 2724 bytes at most on a Pico W with the interrupts that landed on it, and a
// margin. `ps -s` shows the least an inline turn left.
#define INLINE_STACK 3840u

static volatile int  g_pump_pid;     // 0: not running
static volatile int  g_turn_pid;     // the task in a turn, pump or waiter; 0: none
static volatile bool g_work;         // lwIP's callbacks say there is a turn to take
static uint32_t g_inline_turns, g_inline_least = 0xffffffffu;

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

static inline bool in_my_turn(void) { return g_turn_pid && task_self() == g_turn_pid; }

// Where the longest stretch ever began and ended: the code that called the yield
// point (addr2line -e rpcortex_v2.elf names it), or 1 and 2 for the start and end
// of a turn. What `ps -s` shows, so a piece of a handshake that is still not cut
// can be found on a board rather than guessed at.
static uintptr_t g_resumed_at;
static uint32_t  g_worst_us;
static uintptr_t g_worst_from, g_worst_to;
#define AT_TURN_START 1u
#define AT_TURN_END   2u

static inline void stretch_end(uint32_t now, uintptr_t at) {
    uint32_t d = now - g_resumed_us;
    g_turn_cpu += d;
    if (d > g_turn_longest) g_turn_longest = d;
    if (d > g_worst_us) { g_worst_us = d; g_worst_from = g_resumed_at; g_worst_to = at; }
}

// The yield point inside the arithmetic. Runs thousands of times a handshake, on
// every task that does bignum maths (SSH, the Bluetooth link), so the cheap tests
// come first and everything else returns at once.
static void crypto_point(uintptr_t at) {
    if (!g_in_turn || !in_my_turn()) return;
    if (task_self() != g_pump_pid) {               // an inline turn: how deep it went
        uint32_t left = task_stack_left();
        if (left < g_inline_least) g_inline_least = left;
    }
    uint32_t now = time_us_32();
    bool locked = task_crit_active() || net_op_held();
    if (!tlsq_yield_now(true, __get_current_exception() != 0, locked, now, g_resumed_us, TLS_SLICE_US))
        return;
    stretch_end(now, at);
    g_turn_yields++;
    task_yield();
    g_resumed_us = time_us_32();
    g_resumed_at = at;
}
#define POINT() crypto_point((uintptr_t)__builtin_return_address(0))

// The hook os/patches/mbedtls-yield.patch puts in bignum_core.c's two loops.
extern "C" void mbedtls_rpc_crypto_point(void) { POINT(); }

extern "C" int __real_mbedtls_mpi_mul_mpi(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *B);
extern "C" int __wrap_mbedtls_mpi_mul_mpi(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *B) {
    POINT();
    return __real_mbedtls_mpi_mul_mpi(X, A, B);
}
extern "C" int __real_mbedtls_mpi_exp_mod(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *E,
                                          const mbedtls_mpi *N, mbedtls_mpi *prec_RR);
extern "C" int __wrap_mbedtls_mpi_exp_mod(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *E,
                                          const mbedtls_mpi *N, mbedtls_mpi *prec_RR) {
    POINT();
    int r = __real_mbedtls_mpi_exp_mod(X, A, E, N, prec_RR);
    POINT();
    return r;
}
// RSA's public operation (a signature check) comes this way: rsa.c, mbedtls_rsa_public.
extern "C" int __real_mbedtls_mpi_exp_mod_unsafe(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *E,
                                                 const mbedtls_mpi *N, mbedtls_mpi *prec_RR);
extern "C" int __wrap_mbedtls_mpi_exp_mod_unsafe(mbedtls_mpi *X, const mbedtls_mpi *A, const mbedtls_mpi *E,
                                                 const mbedtls_mpi *N, mbedtls_mpi *prec_RR) {
    POINT();
    int r = __real_mbedtls_mpi_exp_mod_unsafe(X, A, E, N, prec_RR);
    POINT();
    return r;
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
extern "C" uint32_t rpc_tls_now_us(void) { return time_us_32(); }

// After the handshake each record is decrypted where lwIP hands it over, in the
// radio's interrupt, in one call: up to 16 KB at a time. Timed, so ps -s says what
// that costs rather than leaving it to be found as an anonymous stall. Written from
// core 0's interrupt only (the radio's core), read by ps.
static volatile uint32_t g_rec_worst_us, g_rec_count;
extern "C" void rpc_tls_record_read(uint32_t us) {
    g_rec_count++;
    if (us > g_rec_worst_us) g_rec_worst_us = us;
}

extern "C" void rpc_tls_turn_begin(void) {
    g_turn_cpu = g_turn_longest = g_turn_yields = 0;
    g_resumed_us = time_us_32();
    g_resumed_at = AT_TURN_START;
    g_in_turn = true;
}

extern "C" void rpc_tls_turn_end(uint32_t *cpu_us, uint32_t *longest_us, uint32_t *yields) {
    stretch_end(time_us_32(), AT_TURN_END);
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

// One turn, by whoever takes it: on core 0, and only while no other is under way.
static int take_turn(void) {
    g_turn_pid = task_self();
    g_work = false;
    int r = altcp_tls_pump_turn();
    g_turn_pid = 0;
    if (r == 1) g_work = true;      // there may be another queued: look again
    if (g_stats.log_pending) {
        g_stats.log_pending = false;
        log_addf(LOG_K_WARN, "tls: %s handshake ran %lu ms without yielding (%lu ms of crypto, %lu yields)",
                 g_stats.last_host, (unsigned long)(g_stats.last_longest_us / 1000u),
                 (unsigned long)(g_stats.last_cpu_us / 1000u), (unsigned long)g_stats.last_yields);
    }
    return r;
}

static int pump_main(void *);

static bool start_pump(void) {
    if (g_pump_pid) return true;
    if (__get_current_exception()) return false;
    int pid = task_spawn("tls", "(kernel)", pump_main, nullptr, PUMP_STACK, AFFINITY_CORE0);
    if (pid < 0) return false;
    g_pump_pid = pid;
    return true;
}

static int pump_main(void *) {
    // Nobody's foreground command: the console's Ctrl+C is not for this.
    task_shell()->intr_detached = true;
    g_pump_pid = task_self();
    for (;;) {
        // A kernel task. Ended part-way, it would leave a handshake nobody runs
        // until the next connection starts another pump.
        task_clear_stop();
        if (g_turn_pid) { task_sleep_ms(4); continue; }  // a waiting task is taking one
        int r = take_turn();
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
// yield inside lwIP's lock. The connecting task waits for the handshake next, in
// a shallower frame than this one, so a stack with room here takes its own turns.
extern "C" int rpc_tls_need_pump(void) {
    if (g_pump_pid) return 1;
    if (__get_current_exception()) return 0;
    if (task_stack_left() >= INLINE_STACK) return 1;
    return start_pump() ? 1 : 0;
}

// From a task waiting for a handshake (httptransport, netpkg), with nothing held:
// take a turn on this task's own stack. True when one was taken, so the caller
// looks again at once rather than sleeping.
extern "C" bool tls_pump_help(void) {
    if (g_turn_pid || __get_current_exception() || net_op_held()) return false;
    if (task_stack_left() < INLINE_STACK) {
        // Not enough room after all: the pump's own stack, then.
        if (g_work) start_pump();
        return false;
    }
    if (!g_work && !g_pump_pid) {
        // Nothing has said there is work; a turn would find none. (With the pump
        // stopped, nothing else takes turns, so a missed kick must not strand one:
        // look anyway every so often.)
        static uint32_t s_look;
        if ((uint32_t)(task_now_ms() - s_look) < 50u) return false;
        s_look = task_now_ms();
    }
    // To core 0 for the turn, where the radio and the rest of Mbed TLS's shared
    // state live; back to where this task may run afterwards.
    int me = task_self();
    TaskAffinity was = task_affinity(me);
    bool moved = false;
    if (task_this_core() != 0) {
        if (!task_migrate_to(0)) return false;
        moved = true;
    }
    int r = 0;
    if (!g_turn_pid) {
        r = take_turn();
        if (r == 1 || r == 2) g_inline_turns++;
    }
    if (moved) task_set_affinity(me, was);
    return r == 1;
}

// `ps -s`: what the handshakes cost, and the stretch that matters.
void tls_pump_report(void) {
    const TlsStats &s = g_stats;
    if (!s.count) return;
    out_multi("  TLS handshakes (run by the 'tls' task, yielding every %u ms): %lu, %lu failed",
              (unsigned)(TLS_SLICE_US / 1000u), (unsigned long)s.count, (unsigned long)s.failed);
    out_multi("    longest without yielding %lu.%lu ms (%s)",
              (unsigned long)(s.worst_us / 1000u), (unsigned long)((s.worst_us / 100u) % 10u), s.worst_host);
    out_multi("    last: %s, %lu ms, %lu ms of it computing, longest %lu.%lu ms, %lu yields, %lu turns%s",
              s.last_host, (unsigned long)s.last_ms, (unsigned long)(s.last_cpu_us / 1000u),
              (unsigned long)(s.last_longest_us / 1000u), (unsigned long)((s.last_longest_us / 100u) % 10u),
              (unsigned long)s.last_yields, (unsigned long)s.last_turns, s.last_ret ? ", failed" : "");
    if (g_worst_us)
        out_multi("    that stretch ran from 0x%08lx to 0x%08lx (1: a turn's start, 2: its end)",
                  (unsigned long)g_worst_from, (unsigned long)g_worst_to);
    if (s.stack_size)
        out_multi("    the 'tls' task's stack: %lu of %lu bytes at most", (unsigned long)s.stack_used,
                  (unsigned long)s.stack_size);
    if (g_inline_turns)
        out_multi("    turns taken by the waiting task: %lu, its stack at least %lu bytes from full",
                  (unsigned long)g_inline_turns, (unsigned long)g_inline_least);
    if (g_rec_count)
        out_multi("    records decrypted in the radio's interrupt: %lu, the longest %lu.%lu ms",
                  (unsigned long)g_rec_count, (unsigned long)(g_rec_worst_us / 1000u),
                  (unsigned long)((g_rec_worst_us / 100u) % 10u));
}
