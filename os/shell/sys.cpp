// System commands — the v1 sys_sys.py set, wording and layout preserved.
//
// These are the commands people type to find out whether the device is healthy,
// so their output is reproduced from v1 line for line: the same labels, the same
// 12-character label column, the same order. Someone who knows what `sysinfo`
// looks like on Vela should not have to re-learn it here.
//
// Where v1 reported something that has no v2 equivalent (the MicroPython build
// string) the line is replaced with the true equivalent rather than faked — a
// version field that lies is worse than one that is absent.

#include "command.h"
#include "help.h"
#include "apps.h"
#include "out.h"
#include "blackbox.h"
#include "phasetrace.h"
#include "persist.h"
#include "kernel.h"
#include "storage.h"
#include "session.h"
#include "registry.h"
#include "users.h"
#include "history.h"
#include "interrupt.h"
#include "clockcfg.h"
#include "logring.h"
#include "imagefeatures.h"
#include "radio.h"
#include "clockuse.h"
#include "lock.h"
#include "swap.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include "pico/stdlib.h"
#include "pico/aon_timer.h"
#include "hardware/clocks.h"
#include "hardware/watchdog.h"
#include "pico/bootrom.h"
#include "pico/multicore.h"

// The board's image kind, for the "Image" line. One string, one place.
#if defined(RPC_ARCH)
  // Set by the build (the ESP32 port).
#elif PICO_RP2040
  #define RPC_ARCH "RP2040"
#else
  #define RPC_ARCH "RP2350"
#endif

const char *fs_cwd(void);

// --- helpers ----------------------------------------------------------------

// The largest block malloc can actually hand out right now (kernel.h,
// heap_largest). This is v1's _largest_block, and it matters here for the same
// reason: free bytes are not the number that predicts whether the next
// allocation succeeds, and reporting only "free" is what made "plenty of memory"
// and "allocation failed" look like a contradiction on v1.
static uint32_t largest_block(void) { return heap_largest(); }

static unsigned cpu_mhz(void) { return clock_get_hz(clk_sys) / 1000000u; }

// --- commands ---------------------------------------------------------------

int shell_run_line_now(char *line);
uint32_t apps_memory_report(void);
uint32_t apps_cache_bytes(uint32_t *count);   // apps.cpp

// time <command>: run it and say how long it took, as the Unix one does. The
// shell has already split the line, so the words are joined back up and run with
// the full parser. A word that needs its quotes to stay one word (a space in it,
// or ; & | > <, which would otherwise start a second command) is quoted again,
// with whichever quote it does not contain; cmdline.cpp has no escapes, so a word
// holding both kinds is refused rather than run as something else. As in bash,
// `time a ; b` times only a. The figure goes on the status channel, so
// `time ls > f` puts only the listing in f.
static uint32_t pt_clock(void) { return time_us_32(); }
static int      pt_self(void)  { return task_self(); }

// The checkpoints a `time -v` collected, with the gap before each: the gap is
// the time the PREVIOUS stage took.
static void time_print_trace(uint64_t total_us) {
    uint32_t n = pt_count(), prev = 0;
    for (uint32_t i = 0; i < n; i++) {
        const PtEntry *e = pt_at(i);
        if (!e) break;
        uint32_t gap = e->t_us - prev;
        if (e->repeats > 1)
            out_multi("  %6lu.%01lu ms  +%5lu.%01lu  %s  (x%lu, to %lu.%01lu)",
                      (unsigned long)(e->t_us / 1000u), (unsigned long)((e->t_us / 100u) % 10u),
                      (unsigned long)(gap / 1000u), (unsigned long)((gap / 100u) % 10u), e->what,
                      (unsigned long)e->repeats,
                      (unsigned long)(e->last_us / 1000u), (unsigned long)((e->last_us / 100u) % 10u));
        else
            out_multi("  %6lu.%01lu ms  +%5lu.%01lu  %s",
                      (unsigned long)(e->t_us / 1000u), (unsigned long)((e->t_us / 100u) % 10u),
                      (unsigned long)(gap / 1000u), (unsigned long)((gap / 100u) % 10u), e->what);
        prev = e->last_us;
    }
    uint32_t tail = (uint32_t)total_us - prev;
    out_multi("  %6lu.%01lu ms  +%5lu.%01lu  (done)",
              (unsigned long)(total_us / 1000u), (unsigned long)((total_us / 100u) % 10u),
              (unsigned long)(tail / 1000u), (unsigned long)((tail / 100u) % 10u));
    if (pt_dropped()) out_multi("  (%lu more checkpoints did not fit)", (unsigned long)pt_dropped());
}

static int cmd_time(int argc, char **argv) {
    bool verbose = argc >= 2 && !strcmp(argv[1], "-v");
    int first = verbose ? 2 : 1;
    if (argc <= first) { help_usage("time"); return 1; }
    char line[200];
    uint32_t o = 0;
    for (int i = first; i < argc; i++) {
        const char *a = argv[i];
        bool plain = *a != 0 && !strpbrk(a, " ;&|><") && *a != '"' && *a != '\'';
        const char *q = "";
        if (!plain) {
            if (!strchr(a, '\'')) q = "'";
            else if (!strchr(a, '"')) q = "\"";
            else { out_err("time cannot pass on an argument with both kinds of quote in it."); return 1; }
        }
        int n = snprintf(line + o, sizeof(line) - o, "%s%s%s%s", i > first ? " " : "", q, a, q);
        if (n < 0 || (uint32_t)n >= sizeof(line) - o) { out_err("That line is too long to time."); return 1; }
        o += (uint32_t)n;
    }
    bool tracing = false;
    if (verbose) {
        static const PtHooks hooks{pt_clock, pt_self};
        pt_set_hooks(&hooks);
        tracing = pt_start();
        if (tracing) bb_set_phase_listener(pt_note);
        else out_warn("Another 'time -v' is running; timing this one without the detail.");
    }
    uint64_t t0 = time_us_64();
    int rc = shell_run_line_now(line);
    uint64_t us = time_us_64() - t0;
    if (tracing) {
        pt_stop();
        bb_set_phase_listener(nullptr);
        time_print_trace(us);
        pt_free();
    }
    out_info("real %lu.%03lu s", (unsigned long)(us / 1000000u), (unsigned long)((us / 1000u) % 1000u));
    return rc;
}

static int cmd_uptime(int, char **) {
    uint64_t total = time_us_64() / 1000000ull;
    unsigned s = (unsigned)(total % 60);
    unsigned m = (unsigned)((total / 60) % 60);
    unsigned h = (unsigned)(total / 3600);
    if (h)      out_multi("Uptime: %uh %um %us", h, m, s);
    else if (m) out_multi("Uptime: %um %us", m, s);
    else        out_multi("Uptime: %us", s);
    return 0;
}

// date — read or set the always-on clock. The calendar API works the same on
// RP2040 (RTC) and RP2350 (powman AON timer), so this is portable. The display
// offset comes from System.TZ_Offset, the same key v1 used.
static int cmd_date(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "set")) {
        if (argc < 3) { help_usage("date"); return 1; }
        struct tm t; memset(&t, 0, sizeof(t));
        int Y, Mo, D, H = 0, Mi = 0, S = 0;
        // siscanf, not sscanf: the integer-only scanf. Plain sscanf drags in
        // newlib's float-parsing engine and the mprec cluster (~12 KB of flash)
        // for a format that is all %d. The integer engine is already linked
        // (newlib's tzset uses it), so this is free. Do NOT revert to sscanf.
        if (siscanf(argv[2], "%d-%d-%d", &Y, &Mo, &D) != 3) {
            out_err("Bad format. Use: date set YYYY-MM-DD HH:MM:SS"); return 1;
        }
        if (argc >= 4) siscanf(argv[3], "%d:%d:%d", &H, &Mi, &S);
        t.tm_year = Y - 1900; t.tm_mon = Mo - 1; t.tm_mday = D;
        t.tm_hour = H; t.tm_min = Mi; t.tm_sec = S;
        t.tm_isdst = 0;
        if (!aon_timer_set_time_calendar(&t)) { out_err("Could not set the clock."); return 1; }
        // Until this happens the clock is RUNNING but not RIGHT (kboot seeds a
        // placeholder), so file timestamps are withheld. Setting it is what makes
        // them trustworthy, and therefore what turns them on.
        bool first = strcmp(reg_get("System.Clock_Set", "false"), "true") != 0;
        reg_set("System.Clock_Set", "true");
        clock_persist();        // remember it, so a cold boot comes up near here
        out_ok("Clock set.");
        if (first) out_multi("  File timestamps are recorded from now on.");
        return 0;
    }
    if (argc >= 2) { help_usage("date"); return 1; }

    struct tm t;
    if (!aon_timer_get_time_calendar(&t)) { out_err("Clock is not running."); return 1; }
    int off = (int)reg_get_int("System.TZ_Offset", 0);
    if (off) {
        // Re-normalise through the epoch so an offset can roll the date over.
        time_t e = mktime(&t) + (time_t)off * 3600;
        struct tm *l = gmtime(&e);
        if (l) t = *l;
        out_multi("%04d-%02d-%02d  %02d:%02d:%02d  (UTC%+d)",
                  t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                  t.tm_hour, t.tm_min, t.tm_sec, off);
    } else {
        out_multi("%04d-%02d-%02d  %02d:%02d:%02d",
                  t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                  t.tm_hour, t.tm_min, t.tm_sec);
    }
    return 0;
}

static int cmd_sysinfo(int, char **) {
    uint32_t free_ram  = heap_free();
    uint32_t total_ram = heap_total();

    out_info("=== RPCortex %s — System Info ===", RPC_OS_CODENAME);
    out_multi("  OS Version  : %s", RPC_OS_VERSION);
    out_multi("  Codename    : %s", RPC_OS_CODENAME);
    // The build baked into this image, as `ver` shows it. The registry key this
    // used to read defaults to "1" and nothing writes it, so every image said so.
    out_multi("  Build       : %s  (%s)", RPC_OS_BUILD, reg_get("System.Stage", "dev"));
    out_multi("  Image       : C++ native (%s)", RPC_ARCH);
    // What the image was built with, so "does this board have Bluetooth" has an
    // answer that does not depend on remembering how it was flashed.
    if (features_standard())
        out_multi("  Features    : %s", features_list());
    else
        out_multi("  Features    : %s  (custom image: %s)", features_list(), features_variant());
    const char *owner = reg_get("System.Owner", nullptr);
    if (owner && owner[0]) out_multi("  Owner       : %s", owner);
    out_multi("  Device ID   : %s", reg_get("System.Device_ID", "vela"));
    out_multi("  Active User : %s", session_user());
    out_multi("  Platform    : %s", PICO_BOARD);
    out_multi("  Compiler    : GCC %s", __VERSION__);
    out_multi("  CPU Freq    : %u MHz", cpu_mhz());
    out_multi("  Boot Clock  : %s", reg_get("Hardware.Boot_Clock", "not set"));
    out_multi("  Max Clock   : %s", reg_get("Hardware.Max_Clock", "unknown"));
    out_multi("  RAM Total   : %u KB", (unsigned)(total_ram / 1024));
    out_multi("  RAM Free    : %u KB  (%u%%)", (unsigned)(free_ram / 1024),
              (unsigned)(total_ram ? free_ram * 100 / total_ram : 0));
    out_multi("  Flash Free  : %u KB", (unsigned)(storage_free_bytes() / 1024));
    return 0;
}

uint32_t apps_pool_bytes(void);
uint32_t apps_pool_reclaim(void);

// Everything statically allocated: bss and initialised data together. The
// linker knows, so nothing here has to be kept in step by hand.
extern "C" char __bss_start__, __bss_end__, __data_start__, __end__;

static uint32_t static_ram(void) {
    uint32_t bss  = (uint32_t)(uintptr_t)(&__bss_end__ - &__bss_start__);
    uint32_t data = (uint32_t)(uintptr_t)(&__end__ - &__data_start__);
    return bss > data ? bss : data;    // __end__ covers bss on this layout
}

// The largest free blocks, biggest first: each one found is held while the next
// is looked for, then all are given back. What a package load needs is two
// pieces at once (its code and its data), so "largest block" alone does not say
// whether it will fit.
static void free_blocks(void) {
    void *held[6]; uint32_t size[6]; int n = 0;
    while (n < 6) {
        uint32_t b = largest_block();
        if (b < 1024) break;
        held[n] = malloc(b);
        if (!held[n]) break;
        size[n++] = b;
    }
    for (int i = n - 1; i >= 0; i--) free(held[i]);
    char line[96]; int o = snprintf(line, sizeof(line), "  Free blocks   :");
    for (int i = 0; i < n && o < (int)sizeof(line) - 10; i++)
        o += snprintf(line + o, sizeof(line) - (size_t)o, " %u", (unsigned)(size[i] / 1024));
    out_multi("%s KB%s", line, n == 6 ? " ..." : "");
}

static int cmd_meminfo(int argc, char **argv) {
    bool verbose = argc > 1 && (!strcmp(argv[1], "-v") || !strcmp(argv[1], "--blocks"));
    uint32_t free  = heap_free();
    uint32_t total = heap_total();
    uint32_t alloc = total - free;
    // Used is shown in BYTES below a kilobyte. At rest almost nothing is
    // allocated, so rounding to KB printed "0 KB (0%)", which reads as broken
    // rather than as idle.
    out_multi("  Total : %u KB", (unsigned)(total / 1024));
    if (alloc < 1024)
        out_multi("  Used  : %u B  (nothing allocated right now)", (unsigned)alloc);
    else
        out_multi("  Used  : %u KB  (%u%%)", (unsigned)(alloc / 1024),
                  (unsigned)(total ? alloc * 100 / total : 0));
    out_multi("  Free  : %u KB", (unsigned)(free / 1024));
    // Packages kept after use (shell/apps.cpp, core/pkgcache.h) are counted as
    // used above, and are given back the moment anything needs the room, so
    // they are said apart: otherwise they read as memory lost.
    uint32_t ncached = 0, cached = apps_cache_bytes(&ncached);
    if (cached)
        out_multi("  Cached: %u KB  (%u package%s kept after use; given back when needed)",
                  (unsigned)((cached + 1023) / 1024), (unsigned)ncached, ncached == 1 ? "" : "s");
    uint32_t big = largest_block();

    // No "fragmentation %" any more, and that is the point of this pass.
    //
    // It was reported as 100 minus largest-over-free, which on a perfectly
    // healthy device reads 52% — because 91 KB of live allocations sit spread
    // through a 315 KB arena and split what is left into a few pieces. Nothing
    // is wrong with that. The percentage was not measuring a problem, it was
    // measuring the ordinary shape of a working heap, and reporting it as a
    // percentage of anything invited exactly the reading v1 got wrong.
    //
    // What matters is whether the largest piece is big enough to be useful. So
    // that is the number, and the warning fires on an absolute floor rather
    // than on a ratio that is alarming by construction.
    out_multi("  Largest block : %u KB", (unsigned)(big / 1024));
    {
        // Swap (shell/swap.cpp): memory paged out by Swap.Auto, and the swap file
        // packages use. Not counted in Used above: it is not in RAM.
        SwapTotals sw;
        swap_totals(&sw);
        if (sw.paged_bytes || sw.file_on)
            out_multi("  Swap          : %u KB in use of %u KB  (%u KB paged out in %u block%s; %u out, %u back)",
                      (unsigned)((sw.used_bytes + 1023) / 1024), (unsigned)(sw.size_bytes / 1024),
                      (unsigned)((sw.paged_bytes + 1023) / 1024), (unsigned)sw.paged_blocks,
                      sw.paged_blocks == 1 ? "" : "s", (unsigned)sw.page_outs, (unsigned)sw.page_ins);
        else
            out_multi("  Swap          : nothing in it (Swap.Auto %s)%s", sw.auto_on ? "on" : "off",
                      sw.page_outs || sw.discards ? "; 'swap auto' says what it did" : "");
    }
    if (verbose) {
        free_blocks();
        // The heap's own account (heap_rp2.cpp): where the free space is. Small
        // blocks are placed from the bottom and large ones from the top, so free
        // space in "holes" on either side is the part that is in pieces.
        HeapInfo hi;
        if (heap_info(&hi)) {
            out_multi("  Free middle   : %u KB   holes below %u KB, above %u KB",
                      (unsigned)(hi.middle / 1024), (unsigned)(hi.low_holes / 1024),
                      (unsigned)(hi.high_holes / 1024));
            out_multi("  Blocks        : %u in use, %u free; from %u B up they come from the top",
                      (unsigned)hi.used_blocks, (unsigned)hi.free_blocks, (unsigned)hi.large_min);
            if (hi.movable || hi.moved_blocks)
                out_multi("  Movable       : %u (%u in use now); moved %u times, %u KB, since boot; "
                          "longest move %u us, all moves %u us",
                          (unsigned)hi.movable, (unsigned)hi.movable_locked,
                          (unsigned)hi.moved_blocks, (unsigned)(hi.moved_bytes / 1024),
                          (unsigned)hi.compact_worst_us, (unsigned)hi.compact_total_us);
            out_multi("  Compaction    : %u looks found nothing to move (longest %u us)",
                      (unsigned)hi.compact_idle_steps, (unsigned)hi.compact_idle_worst_us);
            out_multi("  Heap's own use: %u KB (its tables and a 4-byte header per block)",
                      (unsigned)((hi.overhead + 1023) / 1024));
        }
    }
    if (big < 32 * 1024)
        out_warn("The largest single block is under 32 KB. A large allocation "
                 "will fail even though there is free memory.");

    uint32_t pool = apps_pool_bytes();
    if (pool)
        out_multi("  For packages  : %u KB  (stacks and heaps held per task)",
                  (unsigned)(pool / 1024));

    // What never reaches the heap at all.
    //
    // "The OS uses 91 KB" is a fair thing to conclude from the line above and a
    // wrong one: the heap is what is left AFTER the statically allocated
    // buffers, and those are the larger number. Showing it stops the heap
    // figure from being read as the whole story.
    out_blank();
    out_multi("  Reserved before the heap : %u KB", (unsigned)(static_ram() / 1024));
    out_multi("  %sthe network buffers, Bluetooth, the editor and the log ring; "
              "fixed at build time, not allocated%s", C_GRAY, C_RESET);
    return 0;
}

static int cmd_ver(int, char **) {
    out_multi("RPCortex %s  (%s)", RPC_OS_VERSION, RPC_OS_CODENAME);
    // The COMMIT, baked at build time, not a registry key.
    //
    // This read System.Build, which defaults to "1" and which nothing ever
    // writes — so every image ever produced said "Build: 1" and two firmwares
    // could not be told apart. Eight different images went onto a board in one
    // night and `ver` reported the same thing for all of them, which makes
    // "what is this device running" unanswerable exactly when it matters.
    // Build NUMBER and commit both. The number is what rises between beta
    // builds and what the updater compares; the commit is what identifies an
    // image exactly, including the '+' that says it was built from a dirty
    // tree. Two images from the same commit count are not necessarily the same
    // image, which is the whole reason the sha stays.
    out_multi("Commit: %s  (%s)  [C++ native]", RPC_BUILD_ID,
              reg_get("System.Stage", "dev"));
    out_multi("GCC %s   Platform: %s (%s)", __VERSION__, PICO_BOARD, RPC_ARCH);
    // The features in this image, and whether it is the standard one a release
    // publishes. The first thing to ask about a board that cannot do something.
    if (features_standard())
        out_multi("Features: %s", features_list());
    else
        out_multi("Features: %s  (custom image: %s)", features_list(), features_variant());
    return 0;
}

static int cmd_clear(int, char **) { out_write("\x1b[2J\x1b[H", 7); return 0; }

static int cmd_freeup(int, char **) {
    // There is no GC to run. What CAN be reclaimed is the fragmentation malloc
    // itself can coalesce, so this reports honestly rather than pretending to
    // sweep: the number that matters is the largest run, not the total.
    // The package pool first: it is the one thing the OS holds that it can give
    // back on request, and it is fifteen kilobytes a task.
    uint32_t pooled = apps_pool_reclaim();
    if (pooled)
        out_multi("  Released %u KB that was being kept for packages.",
                  (unsigned)(pooled / 1024));
    // Then every package loaded and unused: each comes back when its command is
    // typed. One in use, or one that asked to stay, is left alone.
    uint32_t idle = 0, n = 0, b;
    while ((b = apps_evict_one()) != 0) { idle += b; n++; }
    if (n)
        out_multi("  Unloaded %u idle package%s (%u KB); they load again when used.",
                  (unsigned)n, n == 1 ? "" : "s", (unsigned)((idle + 1023) / 1024));

    uint32_t before = largest_block();
    uint32_t free   = heap_free();
    out_ok("Heap: %u KB free, largest run %u KB.",
           (unsigned)(free / 1024), (unsigned)(before / 1024));
    // What is holding the rest that can be given back: packages that stay loaded.
    // A package that loads when used comes back by itself; one that stays loaded
    // comes back at the next restart.
    out_multi("  Packages in memory:");
    uint32_t held = apps_memory_report();
    if (!held) out_multi("  (none)");
    else       out_multi("  'unload <name>' frees one (it loads again when used, or at the next restart).");
    if (before < 16 * 1024)
        out_warn("Largest run is under 16 KB — reboot to defragment.");
    return 0;
}

static int cmd_which(int argc, char **argv) {
    if (argc < 2) { help_usage("which"); return 1; }
    const char *t = cmd_alias_target(argv[1]);
    if (t) {
        out_multi("  %s = %s  (alias)", argv[1], t);
        return 0;
    }
    const Command *c = cmd_find(argv[1]);
    if (!c) {
        // A package's command that loads when it is used is not in the table until then.
        const char *cmd, *help, *pkg;
        for (uint32_t i = 0; apps_demand_at(i, &cmd, &help, &pkg); i++)
            if (!strcmp(cmd, argv[1])) {
                out_multi("  %s : package command (%s, loads when used)", argv[1], pkg);
                return 0;
            }
        out_warn("'%s': not found.", argv[1]);
        return 1;
    }
    out_multi("  %s : %s", c->name, c->owner ? "package command" : "built-in command");
    return 0;
}

static int cmd_history(int, char **) {
    // The history of the terminal it is typed at: a remote login's own, or
    // the console's. Never another session's.
    const TaskTerm *t = task_shell()->term;
    const HistRing *r = (t && t->hist) ? t->hist : nullptr;
    int n = r ? r->count : hist_count();
    if (!n) { out_multi("  (no history yet)"); return 0; }
    // 0 is the most recent; print oldest-first with 1-based numbers so the
    // listing reads like v1's.
    for (int i = n - 1; i >= 0; i--)
        out_multi("  %4d  %s", n - i, r ? hist_ring_get(r, i) : hist_get(i));
    return 0;
}

// Fractional seconds -> milliseconds, without strtod. Plain strtod pulls in
// newlib's floating-point string parser and the whole multi-precision mprec
// cluster — about 12 KB of flash — for one command that only needs millisecond
// resolution. cc1101.cpp's frequency parser made exactly this call for exactly
// this reason. Millisecond resolution, so digits past the third are ignored;
// the whole part saturates and then clamps at an hour (a day-long sleep is a
// hang, which is what the old `secs > 3600` guard was for). Returns false when
// there is no leading digit — the same rejection strtod's end-pointer gave.
static bool parse_secs_to_ms(const char *s, uint32_t *out_ms) {
    while (*s == ' ') s++;
    bool any = false;
    uint32_t whole = 0;
    while (*s >= '0' && *s <= '9') {
        any = true;
        if (whole < 100000u) whole = whole * 10u + (uint32_t)(*s - '0');  // saturate
        s++;
    }
    uint32_t frac = 0, scale = 1;
    if (*s == '.') {
        s++;
        for (int i = 0; i < 3 && *s >= '0' && *s <= '9'; i++) {
            frac = frac * 10u + (uint32_t)(*s - '0');
            scale *= 10u;
            s++;
            any = true;
        }
        while (*s >= '0' && *s <= '9') s++;   // sub-millisecond digits ignored
    }
    if (!any) return false;
    if (whole > 3600u) { *out_ms = 3600u * 1000u; return true; }  // clamp at an hour
    *out_ms = whole * 1000u + frac * (1000u / scale);
    return true;
}

static int cmd_sleep(int argc, char **argv) {
    if (argc < 2) { help_usage("sleep"); return 1; }
    uint32_t left = 0;
    if (!parse_secs_to_ms(argv[1], &left)) { out_warn("Invalid number: '%s'", argv[1]); return 1; }
    // Sliced so Ctrl+C interrupts a long sleep instead of waiting it out. A
    // task sleep, not the SDK's sleep_ms: that one waits on the core without
    // giving it to anything else, so `sleep 10` held its core for ten seconds
    // and every other task on it (USB, the radio, SSH) waited the same.
    while (left && !intr_check()) {
        uint32_t slice = left > 50 ? 50 : left;
        task_sleep_ms(slice);
        left -= slice;
    }
    return intr_pending() ? 130 : 0;
}

// env — the registry as a browsable listing, grouped by the prefix before the
// dot. v1 read the INI file and printed its sections; v2's registry is flat, so
// the prefix IS the section and grouping reproduces the same output.
static int cmd_env(int argc, char **argv) {
    char want[REG_KEY_MAX] = {0};
    if (argc >= 2) { snprintf(want, sizeof(want), "%s", argv[1]); }
    char shown[8][REG_KEY_MAX];
    uint32_t n_shown = 0;

    for (uint32_t i = 0; i < reg_count(); i++) {
        const char *k = reg_key_at(i);
        const char *dot = strchr(k, '.');
        char section[REG_KEY_MAX];
        uint32_t len = dot ? (uint32_t)(dot - k) : (uint32_t)strlen(k);
        if (len >= sizeof(section)) len = sizeof(section) - 1;
        memcpy(section, k, len); section[len] = 0;

        if (want[0] && strcasecmp(section, want) != 0) continue;

        bool seen = false;
        for (uint32_t s = 0; s < n_shown; s++)
            if (strcmp(shown[s], section) == 0) { seen = true; break; }
        if (!seen && n_shown < 8) {
            snprintf(shown[n_shown], REG_KEY_MAX, "%s", section);
            n_shown++;
            out_blank();
            out_multi("%s[%s]%s", C_CYAN, section, C_RESET);
        }
        out_multi("  %s = %s", dot ? dot + 1 : k, reg_get(k, ""));
    }
    if (!n_shown) { out_warn("No settings under '%s'.", want); return 1; }
    out_blank();
    return 0;
}

// Set the system clock. stdio's UART divisors were computed for the old clock, so
// it is brought up again afterwards (USB has its own clock; re-running its init
// is harmless). On the wireless boards the radio's bus is held still across the
// change (radio.h, radio_quiesce_begin): its PIO runs from this clock.
bool clock_set_mhz(unsigned mhz) {
    int q = radio_quiesce_begin();
    if (!q) return false;
    bool ok = set_sys_clock_khz(mhz * 1000, /*required*/false);
    if (ok) radio_clock_changed();
    radio_quiesce_end(q);
    if (ok) stdio_init_all();
    return ok;
}
static bool apply_clock_mhz(unsigned mhz) { return clock_set_mhz(mhz); }

static bool boot_clock_enabled(void) {
    return strcmp(reg_get("Hardware.Boot_Clock_On", "true"), "false") != 0;
}

// pulse — CPU clock management, v1's command and its layout. Setting the system
// clock is a real hardware change, so a rejected frequency says so rather than
// silently leaving the old one in place.
static int cmd_pulse(int argc, char **argv) {
    if (argc < 2 || !strcmp(argv[1], "status")) {
        if (argc < 2) out_info("=== pulse — CPU clock management ===");
        out_multi("  Current    : %u MHz", cpu_mhz());
        uint32_t bus = radio_bus_hz();
        if (bus) out_multi("  Radio bus  : %lu.%lu MHz", (unsigned long)(bus / 1000000),
                           (unsigned long)(bus % 1000000 / 100000));
        const char *bc = reg_get("Hardware.Boot_Clock", "");
        if (bc[0]) out_multi("  Boot Clock : %s MHz  (%s)", bc, boot_clock_enabled() ? "on" : "off");
        else       out_multi("  Boot Clock : not set");
        if (argc < 2) {
            out_multi("  Max Clock  : %s", reg_get("Hardware.Max_Clock", "unknown"));
            out_blank();
            out_multi("  pulse status          Show clock info");
            out_multi("  pulse set <MHz>       Set clock now         (e.g. pulse set 200)");
            out_multi("  pulse boot <MHz>      Set the boot clock    (e.g. pulse boot 150)");
            out_multi("  pulse boot on | off   Apply the stored boot clock at start, or not");
        }
        return 0;
    }
    if (!strcmp(argv[1], "set") && argc >= 3) {
        unsigned mhz;
        if (!clock_parse_mhz(argv[2], &mhz)) {
            out_err("Use a whole number of MHz, %d-%d.", CLOCK_MHZ_MIN, CLOCK_MHZ_MAX);
            return 1;
        }
        // The base too: the governor (power governor) lowers from here, never
        // above it, and puts the clock back here whenever anything needs it.
        if (!clock_set_base_mhz(mhz)) {
            out_err("%u MHz is not reachable from this crystal.", mhz);
            return 1;
        }
        out_ok("Clock set to %u MHz.", cpu_mhz());
        return 0;
    }
    if (!strcmp(argv[1], "boot") && argc >= 3) {
        if (!strcmp(argv[2], "off")) {
            reg_set("Hardware.Boot_Clock_On", "false");
            out_ok("Boot clock off. The device starts at its default clock.");
            return 0;
        }
        if (!strcmp(argv[2], "on")) {
            unsigned mhz;
            if (!clock_parse_mhz(reg_get("Hardware.Boot_Clock", ""), &mhz)) {
                out_err("No boot clock is stored. Use: pulse boot <MHz>");
                return 1;
            }
            reg_set("Hardware.Boot_Clock_On", "true");
            out_ok("Boot clock on. Applies %u MHz from the next start.", mhz);
            return 0;
        }
        unsigned mhz;
        if (!clock_parse_mhz(argv[2], &mhz)) {
            out_err("Use a whole number of MHz, %d-%d, or on | off.", CLOCK_MHZ_MIN, CLOCK_MHZ_MAX);
            return 1;
        }
        char val[8];
        snprintf(val, sizeof(val), "%u", mhz);
        reg_set("Hardware.Boot_Clock", val);
        reg_set("Hardware.Boot_Clock_On", "true");
        out_ok("Boot clock set to %u MHz and on. Applies from the next start.", mhz);
        if (mhz > 250)
            out_warn("Above 250 MHz is untested. If the device does not come up it skips the "
                     "boot clock on the next start, and 'pulse boot off' turns it off.");
        return 0;
    }
    help_usage("pulse");
    return 1;
}

// At start, after the registry is loaded and before anything depends on the
// clock (core 1, the radio, the card). `last_start_failed` is whether the run
// before this one ended in a reset nobody asked for: an overclock that hangs the
// board must not do it again on every start, so that start runs at the default
// clock and says why.
void sys_apply_boot_clock(bool last_start_failed) {
    unsigned mhz = 0;
    switch (clock_boot_plan(reg_get("Hardware.Boot_Clock", ""), boot_clock_enabled(),
                            last_start_failed, cpu_mhz(), &mhz)) {
    case BOOTCLK_NONE:
    case BOOTCLK_SAME:
        return;
    case BOOTCLK_BAD:
        out_warnp("pulse", "The stored boot clock '%s' is not a frequency, so it was ignored.",
                  reg_get("Hardware.Boot_Clock", ""));
        log_addf(LOG_K_WARN, "[pulse] stored boot clock is not a frequency; ignored");
        return;
    case BOOTCLK_AFTER_CRASH:
        out_warnp("pulse", "The boot clock of %u MHz was skipped: the last start did not finish. "
                  "'pulse boot off' turns it off.", mhz);
        log_addf(LOG_K_WARN, "[pulse] boot clock %u MHz skipped: the last start did not finish", mhz);
        return;
    case BOOTCLK_APPLY:
        if (!apply_clock_mhz(mhz)) {
            out_warnp("pulse", "%u MHz is not reachable from this crystal; staying at %u MHz.",
                      mhz, cpu_mhz());
            log_addf(LOG_K_WARN, "[pulse] boot clock %u MHz is not reachable", mhz);
            return;
        }
        out_infop("pulse", "Boot clock applied: %u MHz.", cpu_mhz());
        log_addf(LOG_K_INFO, "[pulse] boot clock applied: %u MHz", cpu_mhz());
        return;
    }
}

// Shared, because more than one command ends in a restart and the core-1 reset
// above it is the sort of detail a second copy would quietly omit.
void sshd_restart_notice(void);

// Be on core 0, moving there if need be. Everything that stops core 1 before a
// restart or a flash write has to be running on core 0 to do it: a command typed
// over SSH usually runs on core 1, and multicore_reset_core1() from there stopped
// the very task calling it. `reboot` over SSH then never restarted (the board
// stayed up, its SSH server stood down, nobody could log in), and `update` over
// SSH stopped part-way. False if the move could not be made.
bool sys_on_core0(void) {
    if (get_core_num() == 0) return true;
    return task_self() > 0 && task_migrate_to(0) && get_core_num() == 0;
}

void sys_reboot(void) {
    persist_flush();             // settings written behind (core/persist.h) go first
    sshd_restart_notice();       // SSH clients told and disconnected, not left hanging
    bb_note_clean_exit();        // on purpose, so the next boot does not report it
    kboot_expect_reboot();       // ...nor announce the watchdog that carries it out
    sleep_ms(120);
    // From core 0, so core 1 can be stopped. If the move fails, restart anyway: the
    // watchdog resets both cores, and a restart that does not happen is worse.
    if (!sys_on_core0()) { watchdog_reboot(0, 0, 0); while (1) {} }
    multicore_reset_core1();     // as above: do not reset around a live core 1
    watchdog_reboot(0, 0, 0);
    while (1) {}
}

static int cmd_reboot(int, char **) {
    out_info("Rebooting system...");
    clock_persist();            // a clean reboot loses the timer; save it first
    sys_reboot();
    while (1) {}
}

// bootloader — reboot into the ROM's USB mass-storage mode, the same state
// BOOTSEL-at-power-on produces. This is the v2 replacement for v1's `rawrepl`:
// on MicroPython the way to reflash was to drop out of the OS to the REPL so a
// host tool could talk to it, and here the equivalent is handing the USB port
// back to the bootrom so a .uf2 can be dragged on.
//
// The device disappears from the serial port the moment this runs, so it says
// what is about to happen first — a console that goes dead with no explanation
// reads as a crash.
static int cmd_bootloader(int, char **) {
    out_info("Rebooting into the bootloader...");
    out_multi("  The serial port will drop and an RPI-RP2 drive will appear.");
    out_multi("  Copy a .uf2 onto it, or power-cycle to come back.");
    persist_flush();        // settings written behind (core/persist.h)
    sleep_ms(400);          // let the message reach the terminal before USB goes

    // Stop core 1 first. The bootrom takes over the whole chip, and leaving a
    // second core executing from flash while it does means the reset does not
    // complete — the device sat there frozen instead of coming back as a drive.
    // The same applies to a plain reboot. From core 0 (sys_on_core0).
    if (!sys_on_core0()) { out_err("Could not move to core 0 to do it; nothing was changed."); return 1; }
    multicore_reset_core1();
    rom_reset_usb_boot(0, 0);
    while (1) {}
}

// A "soft" reboot on bare metal is still a reset; there is no interpreter to
// drop back into. It is kept as a separate command because muscle memory from v1
// reaches for it, and it is the restart that saves NOTHING first: `reboot` saves
// the clock, which writes the settings held in memory, and `rpc restore` needs a
// restart that keeps the files it has just put back. It is still a deliberate
// restart (sys_reboot marks it so): it used to be a bare watchdog reset, which
// the next boot reported as the device having hung, with a crash report.
static int cmd_sreboot(int, char **) {
    out_info("Restarting without saving...");
    sys_reboot();
    while (1) {}
}

// memfrag <KB> | memfrag off — break the heap into holes of about <KB> on
// purpose, to see what the OS does when memory is there but not in one piece.
//
// The situation that matters (a board an hour into use with 100 KB free and no
// 24 KB block) takes an hour to reach by accident. This reaches it in a second:
// the free heap is taken in <KB> blocks, one after another, and each is then
// shrunk in place to a 32-byte pin. The rest of each block goes back to the heap
// but cannot join its neighbour, because the next pin is in the way. So the free
// total barely moves and the largest block becomes <KB>. `off` frees the pins.
// Sudo, and a test aid only.
static void  **g_frag_pins;
static uint32_t g_frag_n;
static RpcLock  g_frag_lock;

static void frag_release(void) {
    for (uint32_t i = 0; i < g_frag_n; i++) free(g_frag_pins[i]);
    free(g_frag_pins);
    g_frag_pins = nullptr;
    g_frag_n = 0;
}

static int cmd_memfrag(int argc, char **argv) {
    LockGuard held(&g_frag_lock);
    if (argc < 2) { help_usage("memfrag"); return 1; }
    if (!strcmp(argv[1], "off")) {
        frag_release();
        out_ok("Released. Largest block %u KB.", (unsigned)(largest_block() / 1024));
        return 0;
    }
    uint32_t kb = (uint32_t)atoi(argv[1]);
    if (kb < 1 || kb > 256) { out_err("Between 1 and 256 KB."); return 1; }
    frag_release();
    const uint32_t cap = 1024;
    g_frag_pins = (void **)calloc(cap, sizeof(void *));
    if (!g_frag_pins) { out_err("No memory to start."); return 1; }
    // One block more than a hole, so the pin and the hole together are one block.
    const uint32_t step = kb * 1024u + 64u;
    while (g_frag_n < cap) {
        void *b = malloc(step);
        if (!b) break;
        g_frag_pins[g_frag_n++] = b;
    }
    uint32_t moved = 0;
    for (uint32_t i = 0; i < g_frag_n; i++) {
        // Shrinking never moves a block, in newlib's allocator or in core/rheap
        // (rheap_test checks it); if it ever did, the old pointer is no longer
        // ours, so keep whichever it returned.
        void *p = realloc(g_frag_pins[i], 32);
        if (p && p != g_frag_pins[i]) moved++;
        if (p) g_frag_pins[i] = p;
    }
    out_ok("%u holes of %u KB, pinned apart. Free %u KB, largest block %u KB. 'memfrag off' undoes it.",
           (unsigned)g_frag_n, (unsigned)kb, (unsigned)(heap_free() / 1024),
           (unsigned)(largest_block() / 1024));
    if (moved) out_warn("%u of them moved when shrunk; the holes may have joined.", (unsigned)moved);
    return 0;
}

void sys_register(void) {
    static const Command cmds[] = {
        {"uptime",  "time since boot",              cmd_uptime,  nullptr},
        {"date",    "show or set the date and time",     cmd_date,    nullptr, LEVEL_ADMIN},
        {"sysinfo", "system overview",              cmd_sysinfo, nullptr},
        {"meminfo", "RAM usage (-v: the largest free blocks)", cmd_meminfo, nullptr},
        {"ver",     "version and board",            cmd_ver,     nullptr},
        {"clear",   "clear the screen",             cmd_clear,   nullptr},
        {"freeup",  "give back memory nothing is using",    cmd_freeup,  nullptr},
        {"which",   "where a command comes from",              cmd_which,   nullptr},
        {"history", "recent commands",              cmd_history, nullptr},
        {"sleep",   "wait some seconds",              cmd_sleep,   nullptr},
        {"time",    "how long a command takes", cmd_time, nullptr},
        {"env",     "registry settings by section", cmd_env,     nullptr, LEVEL_ADMIN},
        {"pulse",   "CPU clock management",         cmd_pulse,   nullptr, LEVEL_ADMIN},
        {"reboot",  "restart the device",           cmd_reboot,  nullptr, LEVEL_ADMIN},
        {"sreboot", "restart without saving the clock first",           cmd_sreboot, nullptr, LEVEL_ADMIN},
        {"bootloader", "reboot into USB flashing mode", cmd_bootloader, nullptr, LEVEL_ADMIN},
        {"memfrag", "fragment the heap on purpose, to test ('off' undoes)", cmd_memfrag, nullptr, LEVEL_SYSTEM},
    };
    for (const auto &c : cmds) cmd_register(&c);

    cmd_alias("cls",       "clear");
    cmd_alias("version",   "ver");
    cmd_alias("uname",     "ver");
    cmd_alias("free",      "meminfo");
    cmd_alias("gc",        "freeup");
    cmd_alias("softreset", "sreboot");
    // v1's route out of the OS for reflashing was `rawrepl`; here it is the
    // bootrom. Same intent, so the same name reaches it.
    cmd_alias("rawrepl",  "bootloader");
    cmd_alias("bootsel",  "bootloader");
    cmd_alias("flash",    "bootloader");
}
