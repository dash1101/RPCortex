// top: memory, what holds it, disk activity and the busiest tasks, redrawn in
// place in the normal screen.
//
//   top              every 2 s until Ctrl+C
//   top <secs>       every secs
//   top -n 1         once (what a pipe, a script or `rpc exec` gets anyway)
//
// A SYSTEM PACKAGE (PACKAGES.md, "System packages"): part of the OS, published
// with every firmware release and installed with it, but kept out of the
// firmware's slot and loaded only while it runs. Its version is the firmware
// build it came with. It was built into the shell (ps.cpp) until build 946;
// the output is the same.
//
// No full screen, so it costs no memory beyond its stack and one block while it
// runs, and works where htop cannot (beside tailnet on a Pico 2 W, at a serial
// console, inside tabs).
#include "rpc_app.h"

#include <stdio.h>
#include <string.h>

#ifndef RPC_SYS_VER
#define RPC_SYS_VER "0"
#endif
RPC_APP_VER_FLAGS("top", RPC_SYS_VER, RPC_APP_F_ON_DEMAND);

#define C_CYAN  "\033[96m"
#define C_GRAY  "\033[90m"
#define C_RESET "\033[0m"

enum { TOP_TASKS = 32, TOP_SHOW = 12, TOP_PKGS = 8 };

struct TopRow { int pid; char name[16]; char state; uint8_t core; uint32_t pct10; uint32_t stack_used, stack_size; };

// Everything a frame needs, in one block from fw_malloc: a package command runs on
// a 3 KB stack.
struct TopMem {
    FwTaskInfo before[TOP_TASKS];
    FwTaskInfo now[TOP_TASKS];
    TopRow     rows[TOP_TASKS];
    FwPkgInfo  pkgs[TOP_PKGS];
    int        nbefore;
};

static unsigned to_uint(const char *s, bool *ok) {
    unsigned v = 0;
    *ok = *s != 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') { *ok = false; return 0; }
        v = v * 10 + (unsigned)(*s - '0');
    }
    return v;
}

static void kb(char *out, unsigned cap, uint32_t bytes) {
    if (bytes >= 1024 * 1024) snprintf(out, cap, "%u.%u MB", (unsigned)(bytes >> 20), (unsigned)(((bytes >> 10) % 1024) * 10 / 1024));
    else snprintf(out, cap, "%u KB", (unsigned)((bytes + 512) / 1024));
}

// "512B", "1.5K", "12K", as `ls` and `ps` print a size (core/fmt.cpp, fmt_size).
static void size_text(uint32_t bytes, char *out, unsigned cap) {
    if (bytes < 1024) { snprintf(out, cap, "%uB", (unsigned)bytes); return; }
    if (bytes < 1048576u) {
        if (bytes >= 10u * 1024u) snprintf(out, cap, "%uK", (unsigned)((bytes + 512) / 1024));
        else { uint32_t t = (bytes * 10 + 512) / 1024; snprintf(out, cap, "%u.%uK", (unsigned)(t / 10), (unsigned)(t % 10)); }
        return;
    }
    uint32_t t = (uint32_t)(((uint64_t)bytes * 10 + 524288) / 1048576u);
    snprintf(out, cap, "%u.%uM", (unsigned)(t / 10), (unsigned)(t % 10));
}

// iostat's rate (core/iostat.cpp, iostat_fmt_rate): "512 B/s", "1.5 KB/s", "2.0 MB/s".
static void rate_text(uint32_t bps, char *out, unsigned cap) {
    if (bps < 1024) snprintf(out, cap, "%u B/s", (unsigned)bps);
    else if (bps < 1024u * 1024u)
        snprintf(out, cap, "%u.%u KB/s", (unsigned)(bps / 1024), (unsigned)(bps % 1024 * 10 / 1024));
    else
        snprintf(out, cap, "%u.%u MB/s", (unsigned)(bps / (1024u * 1024u)),
                 (unsigned)(bps % (1024u * 1024u) * 10 / (1024u * 1024u)));
}

static const char *state_text(char s) {
    switch (s) {
        case 'r': return "ready";
        case 'R': return "run";
        case 'S': return "sleep";
        case 'B': return "block";
        case 'D': return "done";
        default:  return "-";
    }
}

// One frame. Returns how many lines it printed, for the next frame to go back over.
static int top_frame(TopMem *m, uint32_t window_ms, bool redraw) {
    const char *el = redraw ? "\033[K" : "";
    int lines = 0;
    char a[16], b[16], c[16], d[16];

    FwSysInfo si;
    memset(&si, 0, sizeof(si));
    si.size = sizeof(si);
    fw_sys_info(&si, sizeof(si));
    uint32_t total = fw_heap_total(), free_b = fw_heap_free(), largest = fw_heap_largest();
    kb(a, sizeof a, total - free_b); kb(b, sizeof b, total); kb(c, sizeof c, free_b); kb(d, sizeof d, largest);
    char cs[32] = "";
    if (si.cached) { char e[16]; kb(e, sizeof e, si.cached); snprintf(cs, sizeof cs, "  ·  cached %s", e); }
    fw_printf("  %sMem%s   %s of %s used  ·  %s free  ·  largest %s%s%s\n",
              C_CYAN, C_RESET, a, b, c, d, cs, el);
    lines++;

    // Swap, when there is any: what is in it, what it can hold, and what
    // Swap.Auto has moved out of RAM. One line, so a board without swap loses
    // nothing on screen.
    FwSwapStats sw;
    memset(&sw, 0, sizeof(sw));
    if (fw_swap_stats(&sw, sizeof(sw)) > 0 && (sw.size_kb || sw.paged_kb || sw.page_outs)) {
        kb(a, sizeof a, sw.used_kb * 1024u); kb(b, sizeof b, sw.size_kb * 1024u);
        fw_printf("  %sSwap%s  %s of %s  ·  %u hits  ·  paged out %u, back in %u%s\n",
                  C_CYAN, C_RESET, a, b, (unsigned)sw.hits, (unsigned)sw.page_outs,
                  (unsigned)sw.page_ins, el);
        lines++;
    }

    FwStorageIo io[2];
    memset(io, 0, sizeof(io));
    fw_storage_io(io, 2);
    char rd[20], wr[20];
    rate_text(io[0].read_bps, rd, sizeof rd);
    rate_text(io[0].write_bps, wr, sizeof wr);
    fw_printf("  %sDisk%s  flash %u.%u%% busy  ·  read %s  ·  write %s  ·  CPU %u%%%s\n",
              C_CYAN, C_RESET, (unsigned)(io[0].busy_permille / 10), (unsigned)(io[0].busy_permille % 10), rd, wr,
              (unsigned)fw_cpu_percent(), el);
    lines++;

    // What holds memory beyond the OS: the loaded packages, biggest first.
    char pk[160] = "";
    {
        int n = fw_pkg_loaded(m->pkgs, TOP_PKGS);
        for (int i = 1; i < n; i++) {
            FwPkgInfo k = m->pkgs[i]; int j = i;
            while (j && m->pkgs[j - 1].bytes < k.bytes) { m->pkgs[j] = m->pkgs[j - 1]; j--; }
            m->pkgs[j] = k;
        }
        for (int i = 0; i < n; i++) {
            size_t l = strlen(pk);
            kb(a, sizeof a, m->pkgs[i].bytes);
            snprintf(pk + l, sizeof pk - l, "%s%s %s%s", i ? "  ·  " : "", m->pkgs[i].name, a,
                     m->pkgs[i].in_use ? "" : " (idle)");
        }
    }
    fw_printf("  %sPkgs%s  %s%s\n", C_CYAN, C_RESET, pk[0] ? pk : "none loaded", el);
    lines++;

    // Tasks, busiest first.
    int nt = fw_task_list(m->now, TOP_TASKS);
    uint32_t n = 0;
    for (int i = 0; i < nt; i++) {
        const FwTaskInfo &t = m->now[i];
        TopRow &w = m->rows[n++];
        w.pid = t.pid;
        snprintf(w.name, sizeof w.name, "%s", t.name);
        w.state = t.state;
        w.core = t.core;
        w.stack_used = t.stack_used; w.stack_size = t.stack_size;
        uint32_t was = 0;
        for (int j = 0; j < m->nbefore; j++) if (m->before[j].pid == t.pid) { was = m->before[j].cpu_ms; break; }
        uint32_t dt = t.cpu_ms >= was ? t.cpu_ms - was : 0;
        w.pct10 = t.pid == 1 ? 0 : (uint32_t)((uint64_t)dt * 1000 / (window_ms ? window_ms : 1));
        if (w.pct10 > 1000) w.pct10 = 1000;
    }
    for (uint32_t i = 1; i < n; i++) {                   // insertion sort: at most 32
        TopRow k = m->rows[i]; uint32_t j = i;
        while (j && m->rows[j - 1].pct10 < k.pct10) { m->rows[j] = m->rows[j - 1]; j--; }
        m->rows[j] = k;
    }
    fw_printf("  %s%-4s %-14s %-6s %-4s %6s  %-11s%s%s\n", C_GRAY, "PID", "NAME", "STATE", "CORE", "CPU%",
              "STACK", C_RESET, el);
    lines++;
    for (uint32_t i = 0; i < n && i < TOP_SHOW; i++) {
        const TopRow &w = m->rows[i];
        char st[40] = "-";
        if (w.stack_size) { size_text(w.stack_used, a, sizeof a); size_text(w.stack_size, b, sizeof b); snprintf(st, sizeof st, "%s/%s", a, b); }
        fw_printf("  %s%-4d%s %-14s %-6s %-4u %3u.%u  %-11s%s\n", C_CYAN, w.pid, C_RESET, w.name, state_text(w.state),
                  (unsigned)w.core, (unsigned)(w.pct10 / 10), (unsigned)(w.pct10 % 10), st, el);
        lines++;
    }
    if (n > TOP_SHOW) { fw_printf("  %s... %u more ('ps' lists them all)%s%s\n", C_GRAY, (unsigned)(n - TOP_SHOW), C_RESET, el); lines++; }
    return lines;
}

static int usage(void) {
    fw_printf("  top              every 2 s until Ctrl+C\n");
    fw_printf("  top <secs>       every secs\n");
    fw_printf("  top -n 1         once\n");
    return 1;
}

static int cmd_top(int argc, char **argv) {
    uint32_t secs = 2;
    FwSysInfo si;
    memset(&si, 0, sizeof(si));
    si.size = sizeof(si);
    fw_sys_info(&si, sizeof(si));
    bool once = !si.screen;                // a pipe, a script, rpc exec: one frame
    for (int i = 1; i < argc; i++) {
        bool ok = false;
        if (!strcmp(argv[i], "-n") && i + 1 < argc) { once = to_uint(argv[++i], &ok) <= 1; }
        else if (argv[i][0] >= '0' && argv[i][0] <= '9') { secs = to_uint(argv[i], &ok); if (!secs) secs = 1; }
        else return usage();
    }
    TopMem *m = (TopMem *)fw_malloc(sizeof(TopMem));
    if (!m) { fw_printf("top: not enough memory.\n"); return 1; }
    memset(m, 0, sizeof(*m));
    int prev = 0;
    for (;;) {
        m->nbefore = fw_task_list(m->before, TOP_TASKS);
        (void)fw_cpu_percent();
        uint32_t t0 = fw_millis();
        // The first frame samples a quarter second so it appears at once; later
        // frames sample the whole interval, so a short burst is not missed.
        uint32_t wait = prev ? secs * 1000u : 250u;
        while (fw_millis() - t0 < wait) {
            if (fw_task_should_stop()) { if (prev) fw_printf("\033[J"); fw_free(m); return 0; }
            fw_task_sleep_ms(50);
        }
        if (prev) fw_printf("\033[%dA\r", prev);
        prev = top_frame(m, fw_millis() - t0, !once);
        if (!once) fw_printf("\033[J");
        if (once) break;
    }
    fw_free(m);
    return 0;
}

extern "C" int app_main(int arg) {
    (void)arg;
    rpc_register_command("top", "memory, packages, disk and the busiest tasks, kept up to date", cmd_top);
    return 0;
}
