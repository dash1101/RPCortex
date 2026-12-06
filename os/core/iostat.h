// How busy the storage is: the disk-activity figure, not the free space.
//
// Every operation the storage layer sends to a device is timed where it happens
// (loader-spike/firmware/storage.cpp for the flash: littlefs's read, program and
// erase, and the package slot and update writes that share them; sdcard_rp2.cpp
// for the card's blocks) and added up here. What comes out is what a disk
// activity light or Windows' "active time" says: of the last second, how much
// was spent with the device working, and how much was read and written.
//
// ONE WINDOW FOR EVERYBODY. A reader does not reset anything: iostat, htop,
// sysmon and the tab bar all asking at once get the same answer. The counters
// are cumulative, and a small ring of snapshots taken at fixed quarter-second
// boundaries says where they stood a second ago. The ring is moved on by
// whoever comes along (an operation finishing, or a reader), so it costs
// nothing while nothing happens and needs no task of its own.
//
// What it costs an operation: two reads of the microsecond timer and a few
// additions under the cross-core lock. The flash's cheapest operation is a
// littlefs read of up to 1 KB out of memory-mapped flash; an erase is ~36 ms.
#ifndef RPC_IOSTAT_H
#define RPC_IOSTAT_H

#include <stdint.h>

enum IoDev  { IO_FLASH = 0, IO_SD = 1, IO_DEVS };
enum IoKind { IO_READ = 0, IO_WRITE, IO_ERASE };

#define IO_BUCKET_US  250000u     // a snapshot every quarter second...
#define IO_BUCKETS    4u          // ...and four of them make the window

// Where the counters stood at the start of a bucket. 32 bits each: only ever
// subtracted from a later value, so they may wrap.
struct IoSnap {
    uint32_t busy_us;
    uint32_t rd_bytes, wr_bytes;
    uint32_t ops;
};

// One device's accounting. Pure: every function takes the time it is called
// at, so the host tests drive the clock.
struct IoAcct {
    IoSnap   now;                       // running totals (wrapping)
    // Since boot, for "how much altogether". KB so they do not wrap in a life.
    uint32_t rd_kb_total, wr_kb_total;
    uint32_t rd_rem, wr_rem;            // the bytes not yet a whole KB
    uint32_t reads, writes, erases;
    uint64_t busy_us_total;
    // The ring: snap[(head - k) % N1] is where things stood k buckets ago.
    IoSnap   snap[IO_BUCKETS + 1];
    uint8_t  head;
    uint8_t  filled;                    // buckets recorded so far, up to N+1
    uint32_t last_us;                   // when the ring was last moved on
    uint32_t into_us;                   // how far into the current bucket
    bool     started;
};

struct IoRates {
    uint32_t window_ms;      // what the figures below are over (about 1000)
    uint32_t busy_permille;  // of that window, how much the device was working
    uint32_t read_bps;       // bytes per second
    uint32_t write_bps;
    uint32_t ops_ps;         // operations per second (reads + writes + erases)
};

// --- the pure part ----------------------------------------------------------------

void ioacct_init(IoAcct *a);
// An operation of `kind` moving `bytes` (an erase: the bytes erased) took
// `dur_us` and finished at `now_us`.
void ioacct_note(IoAcct *a, IoKind kind, uint32_t bytes, uint32_t dur_us, uint32_t now_us);
// The last second, as of `now_us`.
void ioacct_rates(IoAcct *a, uint32_t now_us, IoRates *out);

// --- the device -------------------------------------------------------------------

// Bracket an operation: t = iostat_start(); <the operation>; iostat_done(...).
uint32_t iostat_start(void);
void     iostat_done(IoDev dev, IoKind kind, uint32_t bytes, uint32_t start_us);

// The last second for one device, and the totals since boot. A copy, taken
// under the lock, so it is consistent.
void iostat_rates(IoDev dev, IoRates *out);
void iostat_totals(IoDev dev, IoAcct *out);

// "12.3 KB/s", "980 B/s", "1.4 MB/s" into out.
void iostat_fmt_rate(uint32_t bps, char *out, uint32_t cap);

#endif  // RPC_IOSTAT_H
