// RPC Fetch (fetch, rpcfetch, neofetch, picofetch): the ASCII-art system summary.
//
//   fetch                 once
//   fetch -w [secs]       redrawn in place every few seconds (2 by default) until a key
//   fetch <colour>        another accent: cyan blue magenta green yellow red white
//
// v1 shipped this as the `picofetch` package and it was the first thing anyone
// screenshotted. A SYSTEM PACKAGE since build 946 (PACKAGES.md, "System
// packages"): part of the OS, published with every firmware release and
// installed with it, but out of the firmware's slot (3 KB of it) and loaded only
// while it runs. Its version is the firmware build it came with.
//
// The logo is the same RPC mark the boot banner draws, in the same gradient, so
// the two look like they came from the same place.
#include "rpc_app.h"

#include <stdio.h>
#include <string.h>

#ifndef RPC_SYS_VER
#define RPC_SYS_VER "0"
#endif
RPC_APP_VER_FLAGS("fetch", RPC_SYS_VER, RPC_APP_F_ON_DEMAND);

#define C_HEADER "\033[95m"
#define C_CYAN   "\033[96m"
#define C_GRAY   "\033[90m"
#define C_WARN   "\033[93m"
#define C_WHITE  "\033[97m"
#define C_RESET  "\033[0m"

// A compact RPC mark, slanted like v1's PicoFetch logo: each row starts one
// column left of the one above, which sets the letters in italics. The boot
// banner's logo is 39 columns wide, which leaves no room for a data column beside
// it on an 80-column terminal; this one is 32 with its slant. Same charset and
// same seven rows, so it reads as the same mark rather than a different one.
static const char *const kArt[] = {
    "      :::::::   :::::::   ::::::",
    "     :+:   :+: :+:   :+: :+:",
    "    +:+   +:+ +:+   +:+ +:+",
    "   +#++:++:  +#++:++:  +#+",
    "  +#+  +#+  +#+       +#+",
    " #+#   #+# #+#       #+#   #+#",
    "###    ## ###        ########",
};
#define ART_ROWS  (sizeof(kArt) / sizeof(kArt[0]))
#define ART_WIDTH 33

// The boot banner's gradient, so the two marks match.
static const char *const kGradient[] = {
    "\033[96m", "\033[36m", "\033[36m", "\033[94m",
    "\033[34m", "\033[95m", "\033[35m",
};

// An accent replaces the gradient with one colour pair: bright for the top of
// the mark and the labels, plain for the bottom. v1's `fetch <colour>`.
struct Accent { const char *name; const char *hi; const char *lo; };
static const Accent kAccents[] = {
    {"cyan", "\033[96m", "\033[36m"},   {"blue", "\033[94m", "\033[34m"},
    {"magenta", "\033[95m", "\033[35m"}, {"green", "\033[92m", "\033[32m"},
    {"yellow", "\033[93m", "\033[33m"},  {"red", "\033[91m", "\033[31m"},
    {"white", "\033[97m", "\033[37m"},
};

#define ROWS_MAX  16
#define TASKS_MAX 32
struct Row { const char *key; char val[96]; };
// What one picture needs, from fw_malloc: a package command runs on a 3 KB stack.
struct FetchMem { Row rows[ROWS_MAX]; FwTaskInfo tasks[TASKS_MAX]; };

static void bar(char *out, unsigned cap, uint32_t used, uint32_t total) {
    // Ten cells, filled proportionally. Blocks rather than '#' because the
    // terminal this is read on is the same one that draws the boot gradient.
    const int cells = 10;
    int filled = total ? (int)((uint64_t)used * cells / total) : 0;
    if (filled > cells) filled = cells;
    int n = snprintf(out, cap, "[");
    for (int i = 0; i < cells && n < (int)cap - 8; i++)
        n += snprintf(out + n, cap - n, "%s", i < filled ? "█" : "░");
    snprintf(out + n, cap - n, "] %u%%", (unsigned)(total ? (uint64_t)used * 100 / total : 0));
}

static void draw_fetch(FetchMem *m, const Accent *ac, uint32_t every) {
    Row *rows = m->rows;
    uint32_t n = 0;
    auto add = [&](const char *key, const char *fmt, auto... args) {
        if (n >= ROWS_MAX) return;
        rows[n].key = key;
        snprintf(rows[n].val, sizeof(rows[n].val), fmt, args...);
        n++;
    };

    FwSysInfo si;
    memset(&si, 0, sizeof(si));
    si.size = sizeof(si);
    fw_sys_info(&si, sizeof(si));
    char host[40];
    if (!fw_reg_get("System.Device_ID", host, sizeof(host)) || !host[0]) snprintf(host, sizeof(host), "vela");
    char board[24] = "?";
    fw_board(board, sizeof(board));

    // The chip, by the board: an RP2040 board's package can run on an RP2350,
    // so the build target does not say. Set by the build where it knows better
    // (the ESP32-S3, where this is compiled into the firmware).
#if defined(RPC_ARCH) && defined(RPC_CPU)
    const char *arch = RPC_ARCH, *cores = RPC_CPU;
#else
    bool rp2040 = !strcmp(board, "pico") || !strcmp(board, "pico_w");
    const char *arch = rp2040 ? "RP2040" : "RP2350";
    const char *cores = rp2040 ? "2x Cortex-M0+" : "2x Cortex-M33";
#endif

    add("OS",     "RPCortex %s %s", si.os, si.codename);
    add("Host",   "%s (%s)", board, arch);
    add("Kernel", "C++ native  -  GCC %s", __VERSION__);

    uint32_t s = si.uptime_s;
    unsigned h = (unsigned)(s / 3600), mi = (unsigned)((s / 60) % 60);
    if (h) add("Uptime", "%uh %um", h, mi);
    else   add("Uptime", "%um %us", mi, (unsigned)(s % 60));

    add("Shell",  "rpcsh  -  %u commands", (unsigned)si.commands);
    // How busy it is now: a quarter of a second sampled, as `ps` does (the
    // first call starts the window, the second reads it).
    (void)fw_cpu_percent();
    fw_task_sleep_ms(250);
    unsigned busy = (unsigned)fw_cpu_percent();
    unsigned ncores = (unsigned)fw_cores();
    add("CPU",    "%s @ %u MHz  (%u core%s in use)  %u%% busy", cores,
        (unsigned)(fw_clock_hz() / 1000000), ncores, ncores == 1 ? "" : "s", busy);
    add("Tasks",  "%u running", (unsigned)fw_task_list(m->tasks, TASKS_MAX));

    uint32_t total = fw_heap_total(), free_b = fw_heap_free();
    char b[56];
    bar(b, sizeof(b), total - free_b, total);
    add("Memory", "%u / %u KB  %s", (unsigned)((total - free_b) / 1024), (unsigned)(total / 1024), b);

    // Swap: what is in it (page files and the swap file packages use) against
    // what it can hold now, and how often something was found there.
    {
        FwSwapStats sw;
        memset(&sw, 0, sizeof(sw));
        fw_swap_stats(&sw, sizeof(sw));
        add("Swap", "%u KB of %u KB, %u hits", (unsigned)sw.used_kb, (unsigned)sw.size_kb,
            (unsigned)(sw.hits + sw.page_ins));
    }

    FwStorageRoot root;
    memset(&root, 0, sizeof(root));
    fw_storage_roots(&root, 1);
    bar(b, sizeof(b), root.total_kb - root.free_kb, root.total_kb);
    add("Disk",   "%u / %u KB  %s", (unsigned)(root.total_kb - root.free_kb), (unsigned)root.total_kb, b);
    // And how busy the flash has been over the last second (`iostat`). A row of
    // its own: at the end of the Disk line it pushed an 80-column screen over.
    {
        FwStorageIo io;
        memset(&io, 0, sizeof(io));
        fw_storage_io(&io, 1);
        // Whole KB/s, so the row stays inside 80 columns beside the logo.
        add("Disk IO", "%u%%  read %u KB/s  write %u KB/s", (unsigned)((io.busy_permille + 5) / 10),
            (unsigned)((io.read_bps + 512) / 1024), (unsigned)((io.write_bps + 512) / 1024));
    }

    {
        int src = fw_power_source();
        const char *what = src == FW_POWER_USB ? "USB" : src == FW_POWER_BATTERY ? "battery" : "not known yet";
        unsigned cur = (unsigned)(fw_clock_hz() / 1000000);
        if (si.base_mhz && cur < si.base_mhz) add("Power", "%s  (idle: clock at %u of %u MHz)", what, cur, (unsigned)si.base_mhz);
        else                                  add("Power", "%s", what);
    }
    char ssid[40] = "";
    if (fw_net_connected() && fw_net_ssid(ssid, sizeof(ssid)) > 0) add("Network", "%s", ssid);
    else                                                           add("Network", "offline");

    add("Users",  "%u account%s", (unsigned)si.users, si.users == 1 ? "" : "s");

    // --- draw ---------------------------------------------------------------
    // Art on the left, data on the right, both padded to a fixed column so the
    // block stays rectangular whichever side runs out of rows first.
    fw_printf("\n");
    uint32_t lines = ART_ROWS > n + 1 ? ART_ROWS : n + 1;
    for (uint32_t i = 0; i < lines; i++) {
        const char *col = ac ? (i < 4 ? ac->hi : ac->lo) : kGradient[i % 7];
        if (i < ART_ROWS) fw_printf("  %s%-*s%s ", col, ART_WIDTH, kArt[i], C_RESET);
        else              fw_printf("  %-*s ", ART_WIDTH, "");

        if (i == 0) {
            // The header line: user@host, then a rule as wide as it is.
            const char *hc = ac ? ac->hi : C_CYAN;
            fw_printf("%s%s%s@%s%s%s\n", hc, si.user, C_RESET, hc, host, C_RESET);
        } else if (i - 1 < n) {
            const Row &r = rows[i - 1];
            fw_printf("%s%-8s%s %s\n", ac ? ac->hi : C_HEADER, r.key, C_RESET, r.val);
        } else {
            fw_printf("\n");
        }
    }
    if (every) fw_printf("  %sRPC Fetch, every %us. Any key stops it.%s\n", C_GRAY, (unsigned)every, C_RESET);
    fw_printf("\n");
}

static int cmd_fetch(int argc, char **argv) {
    const Accent *ac = nullptr;
    uint32_t every = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help") || !strcmp(argv[i], "help")) {
            fw_printf("RPC Fetch: what this device is and how it is doing.\n");
            fw_printf("  fetch                once\n");
            fw_printf("  fetch -w [secs]      redrawn every few seconds (2 by default) until a key\n");
            fw_printf("  fetch <colour>       cyan blue magenta green yellow red white\n");
            return 0;
        }
        if (!strcmp(argv[i], "-w") || !strcmp(argv[i], "--watch") || !strcmp(argv[i], "watch")) {
            every = 2;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') {
                uint32_t v = 0;
                for (const char *p = argv[++i]; *p >= '0' && *p <= '9'; p++) v = v * 10 + (uint32_t)(*p - '0');
                every = v < 1 ? 1 : v > 3600 ? 3600 : v;
            }
            continue;
        }
        bool found = false;
        for (const Accent &a : kAccents) if (!strcmp(argv[i], a.name)) { ac = &a; found = true; }
        if (!found) {
            fw_printf("%s[%s?%s] %sfetch: '%s' is not an option or a colour. 'fetch -h' lists them.\n",
                      C_WARN, C_WHITE, C_WARN, C_RESET, argv[i]);
            return 1;
        }
    }
    FetchMem *m = (FetchMem *)fw_malloc(sizeof(FetchMem));
    if (!m) { fw_printf("fetch: not enough memory.\n"); return 1; }
    if (!every) { draw_fetch(m, ac, 0); fw_free(m); return 0; }

    // Watch: redrawn in place, until Ctrl+C or any key.
    while (fw_key_get() >= 0) {}
    while (true) {
        fw_printf("\033[2J\033[H");
        draw_fetch(m, ac, every);
        bool stop = false;
        for (uint32_t i = 0; i < every * 10 && !stop; i++) {
            fw_task_sleep_ms(100);
            if (fw_task_should_stop() || fw_key_get() >= 0) stop = true;
        }
        if (stop) break;
    }
    fw_free(m);
    return 0;
}

extern "C" int app_main(int arg) {
    (void)arg;
    rpc_register_command("fetch", "RPC Fetch: system summary with the logo", cmd_fetch);
    return 0;
}
