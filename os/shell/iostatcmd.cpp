// iostat: how busy the storage is.
//
//   iostat              the last second, for the flash and (on an image with
//                       one) the SD card
//   iostat <secs>       again every <secs> seconds until Ctrl+C
//   iostat -t           and the totals since boot
//
// Not how full a device is (`df` says that) but how much of the last second it
// spent working: the figure a disk activity light, or Windows' "active time",
// shows. Every operation is timed where it reaches the device (core/iostat.h),
// so this includes littlefs's own housekeeping, the package slot and update
// writes, and the swap file, as well as what commands asked for.
#include "command.h"
#include "out.h"
#include "iostat.h"
#include "interrupt.h"
#include "task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(RPC_HAS_SD) && RPC_HAS_SD
#include "sdcard.h"
#define IOSTAT_DEVS 2
#else
#define IOSTAT_DEVS 1
#endif

static const char *const kDevName[2] = {"flash", "sd"};

static void row(int dev) {
    IoRates r;
    iostat_rates((IoDev)dev, &r);
    char rd[20], wr[20];
    iostat_fmt_rate(r.read_bps, rd, sizeof(rd));
    iostat_fmt_rate(r.write_bps, wr, sizeof(wr));
    const char *note = "";
#if defined(RPC_HAS_SD) && RPC_HAS_SD
    if (dev == IO_SD && !sd_present()) note = "  (no card)";
#endif
    // Busy to a tenth below 10%, where a whole number would read 0 for a device
    // that is plainly doing something.
    char busy[12];
    if (r.busy_permille < 100) snprintf(busy, sizeof(busy), "%u.%u%%", (unsigned)(r.busy_permille / 10),
                                        (unsigned)(r.busy_permille % 10));
    else snprintf(busy, sizeof(busy), "%u%%", (unsigned)((r.busy_permille + 5) / 10));
    const char *c = r.busy_permille >= 500 ? C_FAIL : r.busy_permille >= 100 ? C_WARN : "";
    out_multi("  %-6s %s%6s%s  %11s  %11s  %6u%s", kDevName[dev], c, busy, c[0] ? C_RESET : "", rd, wr,
              (unsigned)r.ops_ps, note);
}

static void totals(int dev) {
    IoAcct t;
    iostat_totals((IoDev)dev, &t);
    uint32_t busy_s10 = (uint32_t)(t.busy_us_total / 100000u);
    out_multi("  %-6s read %lu KB in %lu, wrote %lu KB in %lu, %lu erases; busy %lu.%lu s since boot",
              kDevName[dev], (unsigned long)t.rd_kb_total, (unsigned long)t.reads,
              (unsigned long)t.wr_kb_total, (unsigned long)t.writes, (unsigned long)t.erases,
              (unsigned long)(busy_s10 / 10), (unsigned long)(busy_s10 % 10));
}

static void report(bool with_totals) {
    out_multi("  %sdevice   busy         read        write   ops/s%s", C_GRAY, C_RESET);
    for (int d = 0; d < IOSTAT_DEVS; d++) row(d);
    if (with_totals) {
        out_blank();
        for (int d = 0; d < IOSTAT_DEVS; d++) totals(d);
    }
}

static int cmd_iostat(int argc, char **argv) {
    bool with_totals = false;
    unsigned every = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-t")) { with_totals = true; continue; }
        char *end = nullptr;
        long v = strtol(argv[i], &end, 10);
        if (end && !*end && v >= 1 && v <= 3600) { every = (unsigned)v; continue; }
        out_warn("Usage: iostat [-t] [seconds]");
        return 1;
    }
    report(with_totals);
    if (!every) return 0;
    for (;;) {
        // In small steps, so Ctrl+C is answered at once rather than at the next report.
        uint32_t until = task_now_ms() + every * 1000u;
        while ((int32_t)(until - task_now_ms()) > 0) {
            if (intr_check()) return 0;
            task_sleep_ms(50);
        }
        out_blank();
        report(with_totals);
    }
}

void iostat_register(void) {
    static const Command c{"iostat", "iostat [-t] [secs]  -- how busy the flash and SD card are", cmd_iostat, nullptr};
    cmd_register(&c);
}
