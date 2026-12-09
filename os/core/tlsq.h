// Who may touch a TLS connection's state while its handshake runs, and who frees it.
//
// The handshake used to run inside lwIP's receive callback, which on a W board is an
// interrupt on core 0: a full one held that core for 1.6 to 3.6 s on a Pico W, with
// nothing else running there, the USB console and SSH included. It runs in a task
// now (shell/tlspump.cpp), the "pump", with nothing held while it computes and a
// yield every few milliseconds inside the arithmetic. lwIP's callbacks only queue the
// bytes and say there is work.
//
// That opens a window the interrupt never had: the connection can go (a reset from
// the server, a timeout, Ctrl+C, the radio going down) while the pump is part-way
// through a step with no lock held. Freeing its state then would pull the mbedTLS
// context out from under the step. So each state carries a node, and these rules
// decide who frees it:
//
//   - a connection being torn down while the pump has it (BUSY) is only marked DEAD;
//     the pump frees it when its turn ends;
//   - one torn down while merely waiting (QUEUED) leaves the queue and is freed by
//     whoever tore it down;
//   - work arriving for a connection the pump has already started on queues it
//     again, so the pump comes back to it rather than missing the bytes.
//
// Every call is made under lwIP's lock (cyw43_arch_lwip_begin, or lwIP's own
// callbacks, which run under it). Nothing here takes a lock, allocates or frees:
// it is the bookkeeping only, so a host test can play every interleaving.
//
// C, because lwIP's TLS layer (os/patches/altcp-tls-task.patch) is C.
#ifndef RPC_TLSQ_H
#define RPC_TLSQ_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    TLSQ_QUEUED = 1u,      // in the queue, waiting for the pump
    TLSQ_BUSY   = 2u,      // the pump is in a step on it, with no lock held
    TLSQ_DEAD   = 4u,      // the connection has gone; the pump frees the state
    TLSQ_LIVE   = 8u,      // a handshake not yet over: keeps the pump running
};

typedef struct TlsQNode {
    struct TlsQNode *next;
    uint8_t flags;
} TlsQNode;

typedef struct TlsQ {
    TlsQNode *head, *tail;
    uint32_t live;         // nodes with TLSQ_LIVE
    uint32_t busy;         // nodes with TLSQ_BUSY (0 or 1: there is one pump)
} TlsQ;

// A handshake exists for this node (the connection was set up). Counted, so the
// pump stays until it is over.
void tlsq_open(TlsQ *q, TlsQNode *n);

// There is work for it: bytes arrived, the connection opened, output can move.
// Queued once however often it is asked. False for a dead node (nothing queued).
bool tlsq_kick(TlsQ *q, TlsQNode *n);

// The pump's next node, now BUSY and out of the queue; null when none waits.
TlsQNode *tlsq_take(TlsQ *q);

// The pump's turn on `n` is over. True means the connection went during it: the
// pump must free the state now and touch nothing else of it.
bool tlsq_turn_done(TlsQ *q, TlsQNode *n);

// Its handshake is over, finished or failed: it no longer keeps the pump running.
void tlsq_finished(TlsQ *q, TlsQNode *n);

// The connection is going. True: free the state now. False: the pump is in a step
// on it and frees it when that turn ends (tlsq_turn_done says so).
bool tlsq_teardown(TlsQ *q, TlsQNode *n);

// Nothing queued, nothing in a step, no handshake under way: the pump may stop.
bool tlsq_idle(const TlsQ *q);

// --- when the pump gives the core back -------------------------------------------
//
// Called from the bignum layer (shell/tlspump.cpp wraps mbedtls_mpi_mul_mpi and two
// others) many thousands of times a handshake, so it is arithmetic only.
//
// Yield only on the pump task, only in thread mode, only with no lock of any kind
// held, and only once `slice_us` has passed since it last got the core back. The
// lock rule is the one that matters: a yield inside cyw43's lock lets another task
// on the same core walk straight in (the lock is the core's, not the task's), and a
// yield inside an RpcLock is a preemption the owner never agreed to.
bool tlsq_yield_now(bool is_pump, bool in_exception, bool holds_lock,
                    uint32_t now_us, uint32_t resumed_us, uint32_t slice_us);

#ifdef __cplusplus
}
#endif

#endif  // RPC_TLSQ_H
