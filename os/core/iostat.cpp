#include "iostat.h"
#include "task.h"
#include "lock.h"

#include <stdio.h>
#include <string.h>

#define N1 (IO_BUCKETS + 1)

void ioacct_init(IoAcct *a) { memset(a, 0, sizeof(*a)); }

// Bring the ring up to `now_us`: one snapshot per bucket boundary crossed. Each
// one records the running totals as they are NOW, which is exact: nothing is
// counted until it finishes, and this runs before the operation finishing now
// is added, so nothing finished between the last call and this one.
static void roll(IoAcct *a, uint32_t now_us) {
    if (!a->started) {
        a->started = true;
        a->last_us = now_us;
        a->into_us = 0;
        a->head = 0;
        a->snap[0] = a->now;
        a->filled = 1;
        return;
    }
    // A difference of two wrapping counters: right across the 71-minute wrap of
    // the microsecond timer, as long as calls are less than that apart. A longer
    // silence can come out short by whole wraps; the ring is then refreshed with
    // totals that have not moved since, which is what a silence looks like anyway.
    uint32_t elapsed = now_us - a->last_us;
    a->last_us = now_us;
    uint32_t into = a->into_us + elapsed;
    if (into < a->into_us || into >= N1 * IO_BUCKET_US) {
        // Longer than the whole ring: every snapshot is "now".
        for (uint32_t i = 0; i < N1; i++) a->snap[i] = a->now;
        a->filled = N1;
        a->into_us = into % IO_BUCKET_US;
        return;
    }
    while (into >= IO_BUCKET_US) {
        into -= IO_BUCKET_US;
        a->head = (uint8_t)((a->head + 1) % N1);
        a->snap[a->head] = a->now;
        if (a->filled < N1) a->filled++;
    }
    a->into_us = into;
}

void ioacct_note(IoAcct *a, IoKind kind, uint32_t bytes, uint32_t dur_us, uint32_t now_us) {
    roll(a, now_us);
    a->now.busy_us += dur_us;
    a->busy_us_total += dur_us;
    a->now.ops++;
    switch (kind) {
        case IO_READ:
            a->now.rd_bytes += bytes;
            a->reads++;
            a->rd_rem += bytes;
            a->rd_kb_total += a->rd_rem / 1024;
            a->rd_rem %= 1024;
            break;
        case IO_WRITE:
            a->now.wr_bytes += bytes;
            a->writes++;
            a->wr_rem += bytes;
            a->wr_kb_total += a->wr_rem / 1024;
            a->wr_rem %= 1024;
            break;
        case IO_ERASE:
            // Not data moved, but the slowest thing a flash does and most of
            // what a write costs it: busy time and an operation, no bytes.
            a->erases++;
            break;
    }
}

void ioacct_rates(IoAcct *a, uint32_t now_us, IoRates *out) {
    memset(out, 0, sizeof(*out));
    roll(a, now_us);
    // The oldest snapshot still in the ring, up to IO_BUCKETS back: a window of
    // one second and up to a bucket more, because the current bucket has begun.
    uint32_t back = a->filled ? (uint32_t)a->filled - 1 : 0;
    if (back > IO_BUCKETS) back = IO_BUCKETS;
    const IoSnap &old = a->snap[(a->head + N1 - back) % N1];
    uint64_t win_us = (uint64_t)back * IO_BUCKET_US + a->into_us;
    // Just started: too short a window to divide by meaningfully.
    if (win_us < 1000) win_us = 1000;
    out->window_ms = (uint32_t)(win_us / 1000);
    uint32_t busy = a->now.busy_us - old.busy_us;
    uint64_t pm = (uint64_t)busy * 1000u / win_us;
    // An operation is counted when it ends, so one that began before the window
    // can put more busy time in it than the window holds.
    out->busy_permille = pm > 1000 ? 1000u : (uint32_t)pm;
    out->read_bps  = (uint32_t)((uint64_t)(a->now.rd_bytes - old.rd_bytes) * 1000000u / win_us);
    out->write_bps = (uint32_t)((uint64_t)(a->now.wr_bytes - old.wr_bytes) * 1000000u / win_us);
    out->ops_ps    = (uint32_t)((uint64_t)(a->now.ops - old.ops) * 1000000u / win_us);
}

// --- the device ----------------------------------------------------------------

static IoAcct g_io[IO_DEVS];

uint32_t iostat_start(void) { return task_now_us(); }

void iostat_done(IoDev dev, IoKind kind, uint32_t bytes, uint32_t start_us) {
    if ((unsigned)dev >= IO_DEVS) return;
    uint32_t end = task_now_us();
    // The hardware lock, not a task lock: this runs inside the filesystem lock,
    // from either core, and must never yield. A handful of additions.
    lock_hw_enter();
    ioacct_note(&g_io[dev], kind, bytes, end - start_us, end);
    lock_hw_exit();
}

void iostat_rates(IoDev dev, IoRates *out) {
    if ((unsigned)dev >= IO_DEVS) { memset(out, 0, sizeof(*out)); return; }
    uint32_t now = task_now_us();
    lock_hw_enter();
    ioacct_rates(&g_io[dev], now, out);
    lock_hw_exit();
}

void iostat_totals(IoDev dev, IoAcct *out) {
    if ((unsigned)dev >= IO_DEVS) { memset(out, 0, sizeof(*out)); return; }
    lock_hw_enter();
    *out = g_io[dev];
    lock_hw_exit();
}

void iostat_fmt_rate(uint32_t bps, char *out, uint32_t cap) {
    if (bps < 1024) snprintf(out, cap, "%u B/s", (unsigned)bps);
    else if (bps < 1024u * 1024u)
        snprintf(out, cap, "%u.%u KB/s", (unsigned)(bps / 1024), (unsigned)(bps % 1024 * 10 / 1024));
    else
        snprintf(out, cap, "%u.%u MB/s", (unsigned)(bps / (1024u * 1024u)),
                 (unsigned)(bps % (1024u * 1024u) * 10 / (1024u * 1024u)));
}
