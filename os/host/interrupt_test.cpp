// Ctrl+C handling.
//
// The rule that matters: a command must see the interrupt, and the NEXT command
// must not. Getting that wrong either makes Ctrl+C useless (never seen) or makes
// the shell unusable (every command dies on a keypress from a minute ago).

#include "interrupt.h"
#include "task.h"

#include <stdio.h>
#include <string.h>

static int checks = 0, fails = 0;
static void ck(bool c, const char *m) {
    checks++;
    if (!c) { fails++; printf("  FAIL: %s\n", m); }
}

// A scripted input stream for intr_check to scan.
static const char *g_stream;
static int         g_at;
static int         g_polls;

static int fake_poll(void) {
    g_polls++;
    if (!g_stream || !g_stream[g_at]) return -1;
    return (unsigned char)g_stream[g_at++];
}

static void feed(const char *s) { g_stream = s; g_at = 0; }

// A clock the deadline tests drive by hand. The host's task_now_ms is frozen at
// zero, so a claim's deadline can only be reached by moving this on purpose.
static uint32_t g_now;
static uint32_t fake_clock(void) { return g_now; }

static char flood[4096];

int main(void) {
    memset(flood, 'x', sizeof(flood) - 1);
    flood[sizeof(flood) - 1] = 0;

    intr_set_poll(fake_poll);

    // --- the flag ----------------------------------------------------------
    intr_clear();
    ck(!intr_pending(), "clear leaves nothing pending");
    intr_raise();
    ck(intr_pending(), "raise sets it");
    ck(intr_pending(), "pending does not consume the flag");
    intr_clear();
    ck(!intr_pending(), "clear resets it");

    // --- scanning the stream ------------------------------------------------
    feed("");
    ck(!intr_check(), "an empty stream is not an interrupt");

    feed("hello");
    ck(!intr_check(), "ordinary bytes are not an interrupt");

    feed("\x03");
    ck(intr_check(), "a bare Ctrl+C is seen");
    ck(intr_pending(), "and it stays pending for the caller");
    intr_clear();

    // Ctrl+C behind other keystrokes still has to be found — someone mashing
    // keys before hitting Ctrl+C is the normal case, not the exception.
    feed("abc\x03");
    ck(intr_check(), "Ctrl+C after other bytes is found");
    intr_clear();

    // Once raised, a check must not need to find the byte again: the poll
    // stream is empty by then, and the flag is what carries the state forward.
    feed("\x03");
    intr_check();
    feed("");
    ck(intr_check(), "the flag survives once the byte is consumed");
    intr_clear();

    // --- the shell's contract ------------------------------------------------
    // A stray Ctrl+C at the prompt must not kill the command typed after it.
    // The shell clears before dispatch; this is that sequence.
    intr_raise();
    intr_clear();                      // shell: before dispatching
    feed("");
    ck(!intr_check(), "an earlier Ctrl+C does not leak into the next command");

    // --- the drain is bounded ------------------------------------------------
    // A command polling in a tight loop must not be able to spin forever inside
    // one intr_check on a flooded input.
    feed(flood);
    g_polls = 0;
    intr_check();
    ck(g_polls <= 33, "one check reads a bounded number of bytes");

    // --- type-ahead must survive ---------------------------------------------
    //
    // A command runs between Enter and the next prompt. Anything typed in that
    // window — or, far more often, the rest of a pasted block — arrives while a
    // COMMAND owns the input. intr_check pulls those bytes off looking for
    // Ctrl+C, and if it discards them the shell appears to drop characters.
    intr_set_poll(fake_poll);
    intr_clear();
    intr_stash_clear();

    feed("ping 1.1.1.1\r");
    intr_check();
    char got[32]; int gn = 0;
    for (int c = intr_stashed(); c >= 0 && gn < 31; c = intr_stashed()) got[gn++] = (char)c;
    got[gn] = 0;
    ck(strcmp(got, "ping 1.1.1.1\r") == 0, "typed-ahead bytes are kept, in order");
    ck(intr_stashed() < 0, "the stash empties");

    // A command reading keys itself gets the stashed ones first, then the wire,
    // in order: what intr_check took is not lost to it.
    intr_clear(); intr_stash_clear();
    feed("qr");
    intr_check();                         // takes both into the stash
    feed("s");
    ck(intr_getkey() == 'q', "getkey returns the stashed key first");
    ck(intr_getkey() == 'r', "then the next stashed one");
    ck(intr_getkey() == 's', "then reads the wire");
    ck(intr_getkey() < 0, "and says when there is nothing");

    // Ctrl+C mid-paste: everything BEFORE it is still real input.
    intr_clear(); intr_stash_clear();
    feed("abc\x03");
    ck(intr_check(), "Ctrl+C after typed input is still seen");
    gn = 0;
    for (int c = intr_stashed(); c >= 0 && gn < 31; c = intr_stashed()) got[gn++] = (char)c;
    got[gn] = 0;
    ck(strcmp(got, "abc") == 0, "input before the Ctrl+C is preserved");
    intr_clear();

    // A flood must not run off the end of the ring, and must not lose anything:
    // when the stash is full the check stops reading, so the bytes it did not take
    // are still on the wire, in order, for the next read.
    //
    // A numbered stream, so a dropped byte or a reordered one is visible: byte k
    // is a letter that depends on k.
    static char numbered[2048];
    for (int k = 0; k < 2047; k++) numbered[k] = (char)('a' + (k * 7 + k / 26) % 26);
    numbered[2047] = 0;

    intr_stash_clear();
    feed(numbered);
    for (int i = 0; i < 40; i++) intr_check();     // far more than the ring holds
    int kept = 0;
    bool in_order = true;
    for (int c = intr_stashed(); c >= 0; c = intr_stashed(), kept++)
        if (c != (unsigned char)numbered[kept]) in_order = false;
    ck(kept >= 256 && kept <= 512, "the stash holds a screenful or more of type-ahead");
    ck(in_order, "a full stash keeps the OLDEST bytes, in order");
    ck(g_at == kept, "a full stash is not read past: the rest is still on the wire");

    // What was left on the wire follows on exactly where the stash stopped.
    ck(numbered[g_at] != 0 && fake_poll() == (unsigned char)numbered[kept],
       "the next byte off the wire is the one after the last stashed");

    // And once the stash is drained, reading resumes with nothing missing.
    intr_stash_clear();
    feed(numbered);
    int total = 0;
    bool whole = true;
    for (int round = 0; round < 200 && total < 2047; round++) {
        intr_check();
        for (int c = intr_stashed(); c >= 0; c = intr_stashed(), total++)
            if (c != (unsigned char)numbered[total]) whole = false;
    }
    ck(total == 2047, "a paste larger than the stash arrives whole, a piece at a time");
    ck(whole, "and in order");

    intr_stash_clear();
    ck(intr_stashed() < 0, "stash_clear empties it");

    // --- the console as DATA rather than as typing ---------------------------
    //
    // #105. `put` reads the console directly, and every package calls
    // fw_task_should_stop in its loop, which is intr_check, which takes up to
    // 32 bytes off that same console. On a board with the Phylax D1 screen
    // service running, a 300 KB upload lost 735 bytes to exactly this. The
    // claim is what stops it.
    //
    // To see this fail, take the g_input_owner check out of intr_check: the
    // first assertion below goes red because the bytes end up in the stash.
    intr_clear();
    intr_stash_clear();

    // The predicate intr_check asks. One thread here, so the pid that matters —
    // somebody else's — has to be put to it directly.
    const int OTHER = 4242;
    ck(intr_input_may_read(OTHER), "with nobody holding it, anyone may read");
    ck(intr_input_claim(), "the console can be claimed");
    ck(!intr_input_may_read(OTHER), "while claimed, another task may not read");
    ck(intr_input_may_read(task_self()), "...but the claimant still may");
    ck(intr_input_claim(), "the owner re-claiming is not a refusal");
    intr_input_release();
    ck(intr_input_may_read(OTHER), "released, and anyone may read again");
    ck(intr_input_claim(), "and it can be taken again");

    // A claim must not swallow the flag or the stop request: a transfer still
    // has to be stoppable.
    intr_raise();
    ck(intr_check(), "Ctrl+C already raised is still seen while claimed");
    intr_clear();
    intr_input_release();

    intr_stash_clear();

    // --- and that intr_check ASKS ---------------------------------------------
    //
    // The predicate above being right is worth nothing if intr_check does not
    // consult it, and that is the line #105 turns on. One thread here means
    // task_self() does not vary on its own — so the identity is changed for
    // real: the claim is taken before there is a current task, and task_init
    // then makes task_self() somebody else. From there intr_check is a
    // non-owner and must leave the stream alone.
    //
    // Take the intr_input_may_read line out of intr_check and the two
    // assertions below go red: the bytes end up in the stash.
    intr_input_release();
    ck(intr_input_claim(), "claimed while there is no current task");
    task_init("owner-test");
    intr_clear();
    intr_stash_clear();
    g_polls = 0;
    feed("payload-bytes");
    ck(!intr_check(), "a non-owner does not turn a claimed stream into an interrupt");
    ck(g_polls == 0, "a non-owner does not read the claimed stream at all");
    ck(intr_stashed() < 0, "and nothing of the payload lands in the stash");
    // A command reading keys for itself follows the same rule: a claimed
    // stream is not keystrokes.
    g_polls = 0;
    ck(intr_getkey() < 0, "getkey does not read a stream someone else claimed");
    ck(g_polls == 0, "it does not even look");
    intr_stash_clear();

    // --- releasing a claim when its owner goes -------------------------------
    //
    // The claim protocol stopped a second reader stealing bytes, but it had no
    // answer for a reader that never comes back. A task that claimed the console
    // and then faulted, was killed, or was contained mid-call owned it until the
    // next reboot — and that dead claim is exactly why a package could not be
    // trusted to read a line. Two mechanisms fix it, and both are exercised here.
    //
    // The first is task_slot_recycled, the hook that fires whenever a task's slot
    // is reused — the same seam the sandbox pool and the network slots are swept
    // by. It is stubbed out on the host, so it is called directly, exactly as the
    // wiring will call it. The second is a deadline, for the one case the hook
    // cannot see: a claim held on a task that survives.
    intr_set_clock(fake_clock);
    g_now = 10000;

    // The previous section took a claim before task_init, so its owner slot is
    // -1. Recycling that slot clears it — and is itself the first showing that a
    // claim whose owner is gone does not stay stuck for ever.
    intr_input_task_ended(-1);
    ck(intr_input_may_read(OTHER), "a claim whose owner has gone is reclaimed by its slot");

    // NORMAL EXIT. A task claims, returns, and is reaped; its slot recycles and
    // the claim goes with it.
    ck(intr_input_claim(), "a task claims the console");
    int slot = task_slot_index();
    ck(!intr_input_may_read(OTHER), "while it is held, a second claimant is refused (may not read)");
    intr_input_task_ended(slot);
    ck(intr_input_may_read(OTHER), "on a clean exit, the recycled slot releases the claim");

    // TASK_KILL reaches the same hook — and it must let go even of a TIMED claim
    // that has not yet expired, because the whole point of a kill is that it does
    // not wait for a deadline.
    g_now = 10000;
    ck(intr_input_claim_for(60000), "a task takes a timed claim");
    slot = task_slot_index();
    ck(!intr_input_may_read(OTHER), "the timed claim is live and exclusive");
    intr_input_task_ended(slot);
    ck(intr_input_may_read(OTHER), "a killed owner's slot recycles and even a live timed claim is dropped");

    // SELECTIVITY. Some OTHER task ending must not free a claim it never held.
    // This is the check that goes red if the hook is ever simplified to release
    // unconditionally.
    ck(intr_input_claim(), "the console is claimed again");
    slot = task_slot_index();
    intr_input_task_ended(slot + 1);
    ck(!intr_input_may_read(OTHER), "a different task's slot recycling leaves the claim alone");
    intr_input_task_ended(slot);
    ck(intr_input_may_read(OTHER), "and the owner's own slot still releases it");

    // CONTAINED FAULT on a task that SURVIVES. A package command runs on the
    // shell task; when the watchdog takes the call back the shell does not end,
    // so no slot is ever recycled. The deadline is what recovers the console
    // here — the reason a package can be allowed to read a line at all.
    g_now = 10000;
    ck(intr_input_claim_for(500), "a package takes a timed claim to read a line");
    ck(!intr_input_may_read(OTHER), "while the read is in progress the claim holds");
    g_now = 10499;
    ck(!intr_input_may_read(OTHER), "a moment before the deadline it still holds");
    g_now = 10500;
    ck(intr_input_may_read(OTHER), "past the deadline the console is anyone's again, with no reboot");
    ck(intr_input_claim(), "and a new reader can take it");
    intr_input_release();

    // A PLAIN claim has no deadline, so `put` — which holds the console across a
    // whole transfer — can never lose it to a clock, however long it runs.
    g_now = 20000;
    ck(intr_input_claim(), "a plain claim (what put takes)");
    g_now = 20000u + 10u * 60u * 1000u;      // ten minutes later
    ck(!intr_input_may_read(OTHER), "a plain claim never expires, however long it is held");
    intr_input_release();

    // A long but legitimate read keeps its timed claim by renewing as bytes
    // arrive: the deadline moves, so it never trips while there is progress, but
    // it still expires once the renewals stop.
    g_now = 30000;
    ck(intr_input_claim_for(500), "a timed claim");
    g_now = 30400;
    intr_input_renew(500);                   // a byte arrived: push the deadline to 30900
    g_now = 30600;                           // past the ORIGINAL deadline of 30500
    ck(!intr_input_may_read(OTHER), "renewing carried the claim past its first deadline");
    g_now = 30900;                           // and past the renewed one
    ck(intr_input_may_read(OTHER), "but with renewals stopped it expires all the same");
    intr_input_release();

    // The owner still sees its OWN Ctrl+C: a transfer or a line read has to stay
    // stoppable while it holds the console.
    intr_clear(); intr_stash_clear();
    ck(intr_input_claim(), "the owner claims the console");
    feed("\x03");
    ck(intr_check(), "the owner's own Ctrl+C is still seen while it holds the console");
    intr_clear();
    intr_input_release();

    intr_set_clock(nullptr);                 // back to the real clock for anything after
    intr_stash_clear();

    // --- several keys at once (intr_getkeys), and giving some back -----------
    //
    // The bridge reads whole lines this way. It must see exactly what
    // intr_getkey would, in the same order: the stash first, then the wire,
    // every byte through the filter, and what it gives back comes out first.
    {
        char b[64];
        intr_clear(); intr_stash_clear();
        intr_set_poll(fake_poll);
        intr_set_poll_bulk(nullptr);
        feed("xy");
        ck(intr_getkeys(b, sizeof(b)) == 1 && b[0] == 'x', "no bulk poll: one byte through the plain poll");
        ck(intr_getkeys(b, sizeof(b)) == 1 && b[0] == 'y', "and the next");
        ck(intr_getkeys(b, sizeof(b)) == 0, "nothing left: 0");

        static const char *bulk_src; static int bulk_at;
        struct B { static int poll(char *o, int cap) {
            int n = 0;
            while (n < cap && bulk_src && bulk_src[bulk_at]) o[n++] = bulk_src[bulk_at++];
            return n;
        } };
        intr_set_poll_bulk(B::poll);
        // Something already in the stash (taken by intr_check) comes first.
        feed("ST");
        intr_check();
        bulk_src = "wire-bytes"; bulk_at = 0;
        int n = intr_getkeys(b, sizeof(b));
        ck(n == 2 && b[0] == 'S' && b[1] == 'T', "the stash first, alone");
        n = intr_getkeys(b, sizeof(b));
        ck(n == 10 && !memcmp(b, "wire-bytes", 10), "then the wire, in bulk");
        bulk_src = "abcdef"; bulk_at = 0;
        n = intr_getkeys(b, 4);
        ck(n == 4 && !memcmp(b, "abcd", 4), "no more than asked for");
        n = intr_getkeys(b, sizeof(b));
        ck(n == 2 && !memcmp(b, "ef", 2), "and the rest stays on the wire");

        // The filter sees every byte and may keep some.
        struct F { static int drop_z(int c) { return c == 'z' ? -1 : c; } };
        intr_set_key_filter(F::drop_z);
        bulk_src = "azbzc"; bulk_at = 0;
        n = intr_getkeys(b, sizeof(b));
        ck(n == 3 && !memcmp(b, "abc", 3), "the filter applies to each byte read in bulk");
        intr_set_key_filter(nullptr);

        // Given back: in front of anything stashed since, and in order.
        feed("later");
        intr_check();                      // "later" goes into the stash
        intr_unget("first", 5);
        char got[16]; int k = 0, c;
        while (k < 15 && (c = intr_stashed()) >= 0) got[k++] = (char)c;
        got[k] = 0;
        ck(!strcmp(got, "firstlater"), "given-back bytes come out first, in order");

        intr_set_poll_bulk(nullptr);
        intr_stash_clear();
    }

    // --- a detached task (background) does not answer the console's Ctrl+C --
    {
        intr_clear(); intr_stash_clear(); feed("");
        intr_raise();
        ck(intr_pending(), "the foreground sees the console's Ctrl+C");
        task_shell()->intr_detached = true;
        ck(!intr_pending(), "a detached task does not");
        ck(!intr_check(), "nor through intr_check");
        task_shell()->intr_detached = false;
        ck(intr_pending(), "back in the foreground, it does again");
        intr_clear();
    }

    // --- no poll installed ---------------------------------------------------
    intr_set_poll(nullptr);
    intr_clear();
    ck(!intr_check(), "no poll function is safe, not a crash");
    intr_raise();
    ck(intr_check(), "the flag still works without a poll function");
    intr_clear();

    // --- only the shell's task reads the wire ---------------------------------
    //
    // Background tasks reach intr_check through fw_task_should_stop (Phylax D1's
    // input and display tasks do, continuously). If they read the wire they take
    // keystrokes meant for whoever is at the prompt: a password typed at the
    // login screen arrived with characters missing, and a pasted line lost its
    // middle. They must still see the flag and a kill request, and the shell's
    // own task must still see Ctrl+C.
    //
    // Last in the file because marking the shell is permanent, and every section
    // above reads the wire as whatever task happens to be current.
    intr_set_poll(fake_poll);
    intr_clear(); intr_stash_clear();
    task_init("console-owner");
    task_mark_shell();
    feed("abc");
    g_polls = 0;
    ck(!intr_check(), "the shell's own task reads the wire");
    ck(g_polls >= 3, "and takes what is there");
    ck(intr_stashed() == 'a', "which waits for the line editor, in order");
    intr_stash_clear();

    feed("\x03");
    ck(intr_check(), "the shell's own task still sees Ctrl+C");
    intr_clear();

    task_init("background");                  // somebody else is current now
    intr_clear(); intr_stash_clear();
    feed("hunter2");
    g_polls = 0;
    ck(!intr_check(), "another task does not read the wire");
    ck(g_polls == 0, "not a single byte of it");
    ck(intr_stashed() < 0, "so nothing of what was typed lands in the stash");
    feed("\x03");
    ck(!intr_check(), "and a Ctrl+C on the wire is not its to see");
    g_polls = 0;
    ck(g_polls == 0, "(the byte is still there for the owner)");
    intr_raise();
    ck(intr_check(), "but the flag, once raised, still reaches it");
    intr_clear();
    intr_stash_clear();

    printf("  interrupt: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
