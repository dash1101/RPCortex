// logdump — read the log ring.
//
// v1 had this in its recovery set and it earned its place: when something goes
// wrong on a device with no screen, the question is always "what happened just
// before", and scrollback does not survive a reboot.

#include "command.h"
#include "out.h"
#include "logring.h"
#include "crashlog.h"
#include "blackbox.h"
#include "storage.h"
#include "path.h"
#include "fsguard.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *fs_cwd(void);

static const char *kind_colour(uint8_t k) {
    switch (k) {
        case LOG_K_ERR:  return C_FAIL;
        case LOG_K_WARN: return C_WARN;
        case LOG_K_BOOT: return C_GRAY;
        case LOG_K_OK:   return C_CYAN;
        default:         return C_HEADER;
    }
}

// One line, formatted the same way whether it is going to the console or a file.
static int format_line(const LogLine *l, char *out, uint32_t cap, bool colour) {
    unsigned s  = (unsigned)(l->at_ms / 1000);
    unsigned ms = (unsigned)(l->at_ms % 1000);
    if (colour)
        return snprintf(out, cap, "  %s%4u.%03u%s  %s[%s]%s %s",
                        C_GRAY, s, ms, C_RESET,
                        kind_colour(l->kind), log_kind_tag(l->kind), C_RESET, l->text);
    return snprintf(out, cap, "%4u.%03u  [%s] %s", s, ms, log_kind_tag(l->kind), l->text);
}

// `logdump save` and the crash report each build their text in a buffer of
// CRASHLOG_MAX bytes, taken from the heap for the length of the call. It used to be
// a static: 7 KB reserved for good on a board where the heap is 285 KB and a TLS
// handshake needs about 45 KB of it, to serve something that runs once a boot at
// most. A failed allocation is reported, not fatal.

// Write the previous run's black box and the log ring to CRASHLOG_PATH, keeping
// the report before it as CRASHLOG_OLD. Called once at boot, after the
// filesystem is mounted and /os exists, and before anything can push the
// previous run's lines out of the ring. Returns false if nothing could be
// written; that is logged but never stops the boot.
//
// The text it writes is host-tested (crashlog_test). The rotate-then-write ran
// against real littlefs on the emulator's flash model, across two crashes in a
// row. DEVICE-UNCONFIRMED: it has not run on a board's flash.
bool crashlog_save(const BlackBox *bb) {
    char *blob = (char *)malloc(CRASHLOG_MAX);
    if (!blob) {
        log_addf(LOG_K_WARN, "[Crash] no memory to build the report in");
        return false;
    }
    size_t n = crashlog_format(blob, CRASHLOG_MAX, bb);
    bool is_dir = false;
    uint32_t sz = 0;
    if (storage_stat(CRASHLOG_PATH, &is_dir, &sz) && !is_dir) {
        storage_remove(CRASHLOG_OLD);                 // fine if there was none
        if (!storage_rename(CRASHLOG_PATH, CRASHLOG_OLD))
            storage_remove(CRASHLOG_PATH);            // better to lose the old than the new
    }
    bool wrote = storage_write_file(CRASHLOG_PATH, (const uint8_t *)blob, (uint32_t)n);
    free(blob);
    if (!wrote) {
        log_addf(LOG_K_WARN, "[Crash] could not write %s", CRASHLOG_PATH);
        return false;
    }
    log_addf(LOG_K_INFO, "[Crash] report saved to %s", CRASHLOG_PATH);
    return true;
}

static int cmd_logdump(int argc, char **argv) {
    // logdump save [file] — write it out while there is somewhere to write it.
    if (argc >= 2 && !strcmp(argv[1], "save")) {
        const char *name = (argc >= 3) ? argv[2] : "log.txt";
        char path[128];
        path_resolve(fs_cwd(), name, path, sizeof(path));
        if (!fs_allow_change(path)) return 1;

        // Built in one buffer and written once: appending per line would take
        // the filesystem lock dozens of times and interleave with anything else
        // writing.
        char *blob = (char *)malloc(CRASHLOG_MAX);
        if (!blob) { out_err("Not enough memory to build the log in (%u bytes in one piece).", (unsigned)CRASHLOG_MAX); return 1; }
        uint32_t n = 0;
        for (uint32_t i = 0; i < log_count(); i++) {
            const LogLine *l = log_at(i);
            if (!l) break;
            n += (uint32_t)format_line(l, blob + n, CRASHLOG_MAX - n - 2, false);
            if (n + 2 >= CRASHLOG_MAX) break;
            blob[n++] = '\n';
        }
        bool wrote = storage_write_file(path, (const uint8_t *)blob, n);
        free(blob);
        if (!wrote) {
            out_err("Could not write %s.", path);
            return 1;
        }
        out_ok("Wrote %u line%s to %s.", (unsigned)log_count(),
               log_count() == 1 ? "" : "s", path);
        return 0;
    }

    if (argc >= 2 && !strcmp(argv[1], "clear")) {
        log_clear();
        out_ok("Log cleared.");
        return 0;
    }

    if (!log_count()) { out_multi("  (nothing logged yet)"); return 0; }

    if (log_dropped())
        // Printed, not logged: as a warning it went into the ring it describes,
        // so every logdump pushed one more line out and the count kept rising.
        out_multi("  %u earlier line%s dropped — the ring holds %u.",
                 (unsigned)log_dropped(), log_dropped() == 1 ? "" : "s",
                 (unsigned)LOG_LINES);

    char line[LOG_LINE_MAX + 64];
    for (uint32_t i = 0; i < log_count(); i++) {
        const LogLine *l = log_at(i);
        if (!l) break;
        format_line(l, line, sizeof(line), true);
        out_multi("%s", line);
    }
    out_multi("  %s%u line%s%s", C_GRAY, (unsigned)log_count(),
              log_count() == 1 ? "" : "s", C_RESET);
    return 0;
}

void log_register(void) {
    static const Command c{"logdump", "the log; it survives a restart", cmd_logdump, nullptr};
    cmd_register(&c);
    cmd_alias("log",  "logdump");
    cmd_alias("dmesg", "logdump");
}
