// The TLS handshake pump's bookkeeping (core/tlsq.h).
//
// Each case is an interleaving that can happen on a board: the pump part-way
// through a step with no lock held while lwIP's callbacks, a task's close or the
// radio going down act on the same connection. The thing never to get wrong is
// who frees the state: freed under the pump it is a use-after-free inside mbedTLS,
// never freed it is a leak per failed handshake.
#include "tlsq.h"

#include <stdio.h>
#include <string.h>

static int checks = 0, fails = 0;
static void ok(bool c, const char *what) {
    checks++;
    if (!c) { printf("    FAIL %s\n", what); fails++; }
}

int main(void) {
    printf("  tlsq\n");

    // --- the ordinary handshake --------------------------------------------------
    {
        TlsQ q; memset(&q, 0, sizeof q);
        TlsQNode a; memset(&a, 0, sizeof a);
        ok(tlsq_idle(&q), "an empty queue is idle");
        tlsq_open(&q, &a);
        ok(!tlsq_idle(&q), "a handshake under way keeps the pump, even with nothing queued yet");
        ok(tlsq_take(&q) == nullptr, "nothing to take before the connection opens");
        ok(tlsq_kick(&q, &a), "the connection opened: queued");
        ok(tlsq_kick(&q, &a), "asked again before the pump came");
        TlsQNode *n = tlsq_take(&q);
        ok(n == &a, "the pump takes it");
        ok(tlsq_take(&q) == nullptr, "queued once, however often it was asked");
        ok(!tlsq_turn_done(&q, &a), "a turn on a live connection does not free it");
        ok(tlsq_kick(&q, &a), "the server's reply arrives");
        ok(tlsq_take(&q) == &a, "and the pump comes back to it");
        ok(!tlsq_turn_done(&q, &a), "second turn over");
        tlsq_finished(&q, &a);
        ok(tlsq_idle(&q), "handshake over: the pump may go");
        ok(tlsq_teardown(&q, &a), "closed later, outside any turn: freed by whoever closes it");
        ok(tlsq_idle(&q), "still idle after the close");
    }

    // --- bytes arrive WHILE the pump is computing -------------------------------
    //
    // The step read what was there and went off to verify a signature; the next
    // flight lands meanwhile. It must be queued again, or the handshake waits for
    // bytes it already has until the caller's timeout.
    {
        TlsQ q; memset(&q, 0, sizeof q);
        TlsQNode a; memset(&a, 0, sizeof a);
        tlsq_open(&q, &a);
        tlsq_kick(&q, &a);
        ok(tlsq_take(&q) == &a, "the pump has it");
        ok(tlsq_kick(&q, &a), "bytes arrive mid-step: queued for another turn");
        ok(!tlsq_turn_done(&q, &a), "the turn ends");
        ok(tlsq_take(&q) == &a, "and the pump runs it again");
        tlsq_turn_done(&q, &a);
        tlsq_finished(&q, &a);
        ok(tlsq_idle(&q), "then idle");
    }

    // --- the connection goes WHILE the pump is computing -------------------------
    //
    // A reset from the server (lwIP's error callback), a read timeout or Ctrl+C
    // (the caller closes), or the radio going down (every connection closed first).
    // The state belongs to the pump until its turn ends.
    {
        TlsQ q; memset(&q, 0, sizeof q);
        TlsQNode a; memset(&a, 0, sizeof a);
        tlsq_open(&q, &a);
        tlsq_kick(&q, &a);
        ok(tlsq_take(&q) == &a, "the pump has it");
        ok(!tlsq_teardown(&q, &a), "closed mid-step: NOT freed by the closer");
        ok(!tlsq_kick(&q, &a), "work for a dead connection is refused");
        ok(tlsq_take(&q) == nullptr, "and nothing was queued");
        ok(!tlsq_idle(&q), "the pump still has a state to free");
        ok(tlsq_turn_done(&q, &a), "the pump's turn ends: it frees the state");
        ok(tlsq_idle(&q), "then nothing is left");
    }

    // --- closed mid-step, after work had been queued for it again ----------------
    {
        TlsQ q; memset(&q, 0, sizeof q);
        TlsQNode a; memset(&a, 0, sizeof a);
        tlsq_open(&q, &a);
        tlsq_kick(&q, &a);
        tlsq_take(&q);
        tlsq_kick(&q, &a);                          // bytes arrived mid-step
        ok(!tlsq_teardown(&q, &a), "then the connection was reset: still the pump's");
        ok(tlsq_take(&q) == nullptr, "and it left the queue: never run again");
        ok(tlsq_turn_done(&q, &a), "the pump frees it");
        ok(tlsq_idle(&q), "idle");
    }

    // --- closed while waiting in the queue -------------------------------------
    {
        TlsQ q; memset(&q, 0, sizeof q);
        TlsQNode a, b, c;
        memset(&a, 0, sizeof a); memset(&b, 0, sizeof b); memset(&c, 0, sizeof c);
        tlsq_open(&q, &a); tlsq_open(&q, &b); tlsq_open(&q, &c);
        tlsq_kick(&q, &a); tlsq_kick(&q, &b); tlsq_kick(&q, &c);
        ok(tlsq_teardown(&q, &b), "the middle one closed while it waited: freed now");
        ok(tlsq_take(&q) == &a, "the queue still runs in order");
        tlsq_turn_done(&q, &a);
        ok(tlsq_take(&q) == &c, "past the one that went");
        tlsq_turn_done(&q, &c);
        ok(tlsq_take(&q) == nullptr, "and the closed one never comes out");
        ok(tlsq_teardown(&q, &c), "the last of the queue closed: freed");
        ok(tlsq_kick(&q, &a), "the first is still usable");
        ok(tlsq_take(&q) == &a, "queued alone");
        tlsq_turn_done(&q, &a);
        tlsq_finished(&q, &a);
        ok(tlsq_teardown(&q, &a), "closed after its handshake");
        ok(tlsq_idle(&q), "nothing live, nothing queued");
        ok(q.head == nullptr && q.tail == nullptr, "the list is empty, both ends");
    }

    // --- a failed handshake --------------------------------------------------------
    //
    // The pump's turn ends with an error: the glue marks it finished and closes the
    // connection itself, under the lock, outside the step, so the close frees it.
    {
        TlsQ q; memset(&q, 0, sizeof q);
        TlsQNode a; memset(&a, 0, sizeof a);
        tlsq_open(&q, &a);
        tlsq_kick(&q, &a);
        tlsq_take(&q);
        ok(!tlsq_turn_done(&q, &a), "turn over");
        tlsq_finished(&q, &a);
        ok(tlsq_teardown(&q, &a), "the pump's own close frees it at once");
        ok(tlsq_idle(&q), "idle");
    }

    // --- finished counted once ----------------------------------------------------
    {
        TlsQ q; memset(&q, 0, sizeof q);
        TlsQNode a, b; memset(&a, 0, sizeof a); memset(&b, 0, sizeof b);
        tlsq_open(&q, &a); tlsq_open(&q, &b);
        tlsq_finished(&q, &a);
        tlsq_finished(&q, &a);
        ok(!tlsq_idle(&q), "a second finish of one handshake does not count the other's");
        ok(tlsq_teardown(&q, &b), "the other closes before it ever ran");
        ok(tlsq_idle(&q), "a close before the end stops counting it too");
        ok(q.live == 0, "and the count is exactly zero");
    }

    // --- the radio is down at the end of a turn ------------------------------------
    //
    // Every connection is closed before the radio goes, so a live one that the pump
    // still had is queued again for when the radio returns; it is not lost.
    {
        TlsQ q; memset(&q, 0, sizeof q);
        TlsQNode a; memset(&a, 0, sizeof a);
        tlsq_open(&q, &a);
        tlsq_kick(&q, &a);
        tlsq_take(&q);
        ok(!tlsq_turn_done(&q, &a), "turn over, still live");
        ok(tlsq_kick(&q, &a), "queued again");
        ok(tlsq_take(&q) == &a, "and run again later");
    }

    // --- when to give the core back -------------------------------------------------
    {
        const uint32_t S = 10000;
        ok(!tlsq_yield_now(true, false, false, 5000, 0, S), "inside the slice: keep going");
        ok(tlsq_yield_now(true, false, false, 10000, 0, S), "slice used: yield");
        ok(!tlsq_yield_now(false, false, false, 50000, 0, S), "never on a task that is not the pump");
        ok(!tlsq_yield_now(true, true, false, 50000, 0, S), "never from an interrupt");
        ok(!tlsq_yield_now(true, false, true, 50000, 0, S), "never with a lock held");
        ok(tlsq_yield_now(true, false, false, 5000, 0xFFFFE000u, S),
           "across the 32-bit wrap of the microsecond clock");
        ok(!tlsq_yield_now(true, false, false, 0xFFFFF100u, 0xFFFFF000u, S), "just after a resume near the wrap");
    }

    printf("  %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
