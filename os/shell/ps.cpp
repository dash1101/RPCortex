// The task manager — ps, kill, jobs.
//
// v1 never had this and it was missed: when a background service misbehaved
// there was no way to see it, let alone stop it. Everything that runs here is a
// task with a pid, a name, a path, a stack and a CPU figure, so it can all be
// listed and all be stopped.

#include "command.h"
#include "help.h"
#include "out.h"
#include "task.h"
#include "kernel.h"   // heap_free
#include "fmt.h"
#include "ident.h"
#include "latency.h"
#include "blackbox.h"
#include "interrupt.h"
#include "iostat.h"
#include "apps.h"
#include "swap.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static const char *state_text(TaskState s) {
    switch (s) {
        case TASK_READY:    return "ready";
        case TASK_RUNNING:  return "run";
        case TASK_SLEEPING: return "sleep";
        case TASK_BLOCKED:  return "block";
        case TASK_DONE:     return "done";
        default:            return "-";
    }
}

static const char *state_colour(TaskState s) {
    switch (s) {
        case TASK_RUNNING:  return C_CYAN;
        case TASK_DONE:     return C_GRAY;
        case TASK_BLOCKED:  return C_WARN;
        default:            return C_RESET;
    }
}

static void print_ms(char *out, unsigned cap, uint32_t us) {
    snprintf(out, cap, "%lu.%lu ms", (unsigned long)(us / 1000u), (unsigned long)((us / 100u) % 10u));
}

// ps -s: what held a core longest without yielding, and who waited longest for
// one (core/latency.h). `ps -s reset` starts the measurement again.
static int ps_stalls(int argc, char **argv) {
    if (argc >= 3 && !strcmp(argv[2], "reset")) {
        task_latency_reset();
        bb_hold_live_reset();
        out_ok("Stall records cleared.");
        return 0;
    }
    char a[16];
    out_multi("  Longest without yielding (each task once; core, uptime, what it was doing):");
    if (!lat_at(LAT_SLICE, 0)) out_multi("    none over %u ms", (unsigned)(LAT_MIN_US / 1000u));
    for (unsigned i = 0; i < LAT_KEEP; i++) {
        const LatEvent *e = lat_at(LAT_SLICE, i);
        if (!e) break;
        print_ms(a, sizeof(a), e->us);
        out_multi("    %10s  %-12s core %u  at %lus  %s", a, e->who, (unsigned)e->core,
                  (unsigned long)(e->at_ms / 1000u), e->what);
    }
    out_multi("  Longest waits to run (who held that core just before):");
    if (!lat_at(LAT_WAIT, 0)) out_multi("    none over %u ms", (unsigned)(LAT_MIN_US / 1000u));
    for (unsigned i = 0; i < LAT_KEEP; i++) {
        const LatEvent *e = lat_at(LAT_WAIT, i);
        if (!e) break;
        print_ms(a, sizeof(a), e->us);
        out_multi("    %10s  %-12s core %u  at %lus  after %s  %s", a, e->who, (unsigned)e->core,
                  (unsigned long)(e->at_ms / 1000u), e->other, e->what);
    }
    // Core 0, sampled by the preemption tick every 100 ms: where the code was
    // while the core was held. `addr2line -e rpcortex_v2.elf <pc> <lr>` names it.
    uint32_t sms = 0, spc = 0, slr = 0; bool scrit = false;
    bb_hold_live(&sms, &spc, &slr, &scrit);
    if (sms >= 100)
        out_multi("  Core 0's longest hold seen by the tick: %lu ms at pc 0x%08lx, lr 0x%08lx%s",
                  (unsigned long)sms, (unsigned long)spc, (unsigned long)slr,
                  scrit ? " (a lock held)" : "");
    out_multi("  Per task, the longest slice and the longest wait:");
    for (uint32_t i = 0; i < task_count(); i++) {
        const TaskInfo *t = task_at(i);
        if (!t) break;
        char b[16];
        print_ms(a, sizeof(a), t->max_slice_us);
        print_ms(b, sizeof(b), t->max_wait_us);
        out_multi("    %-4d %-12s slice %10s   wait %10s", t->pid, t->name, a, b);
    }
    return 0;
}

static int cmd_ps(int argc, char **argv) {
    if (argc >= 2 && (!strcmp(argv[1], "-s") || !strcmp(argv[1], "--stalls")))
        return ps_stalls(argc, argv);
    bool wide = (argc >= 2 && (!strcmp(argv[1], "-l") || !strcmp(argv[1], "--long")));

    // CPU% is an estimate: each task's share of one core over a quarter of a
    // second, measured here. The total under the list covers the same window,
    // so the column and the total agree. TIME is CPU used since the task began.
    enum { SAMPLE_MS = 250, MAX_SAMPLED = 32 };
    struct { int pid; uint32_t cpu_ms; } before[MAX_SAMPLED];
    uint32_t nb = 0;
    for (uint32_t i = 0; i < task_count() && nb < MAX_SAMPLED; i++) {
        const TaskInfo *t = task_at(i);
        if (!t) break;
        before[nb].pid = t->pid;
        before[nb].cpu_ms = t->cpu_ms;
        nb++;
    }
    (void)task_cpu_percent();                 // start the total's window here too
    uint32_t t0 = task_now_ms();
    task_sleep_ms(SAMPLE_MS);
    uint32_t window = task_now_ms() - t0;
    if (!window) window = 1;

    out_multi("  %-4s %-12s %-6s %-4s %-11s %5s %-8s %s",
              "PID", "NAME", "STATE", "CORE", "STACK", "CPU%", "TIME", wide ? "PATH" : "");
    out_multi("  %s------------------------------------------------------------------%s",
              C_GRAY, C_RESET);

    uint32_t shown = 0;
    for (uint32_t i = 0; i < task_count(); i++) {
        const TaskInfo *t = task_at(i);
        if (!t) break;
        shown++;

        // Stack as used/total, which is the number that predicts an overflow.
        // A task with no measurable stack is the adopted boot context, whose
        // stack belongs to the C runtime rather than to the scheduler.
        char stack[16];
        if (t->stack_size) {
            char used[8], total[8];
            fmt_size(t->stack_used, used, sizeof(used));
            fmt_size(t->stack_size, total, sizeof(total));
            snprintf(stack, sizeof(stack), "%s/%s", used, total);
        } else {
            snprintf(stack, sizeof(stack), "-");
        }

        char cpu[12];
        if (t->cpu_ms >= 1000) snprintf(cpu, sizeof(cpu), "%u.%us",
                                        (unsigned)(t->cpu_ms / 1000),
                                        (unsigned)((t->cpu_ms % 1000) / 100));
        else                   snprintf(cpu, sizeof(cpu), "%ums", (unsigned)t->cpu_ms);

        // A task that started during the window counts from zero. pid 1 is the
        // idle task: its time is the time nothing else wanted the core.
        uint32_t was = 0;
        for (uint32_t j = 0; j < nb; j++) if (before[j].pid == t->pid) { was = before[j].cpu_ms; break; }
        uint32_t d = t->cpu_ms >= was ? t->cpu_ms - was : 0;
        uint32_t pct10 = t->pid == 1 ? 0 : (uint32_t)((uint64_t)d * 1000 / window);
        if (pct10 > 1000) pct10 = 1000;
        char pct[8];
        snprintf(pct, sizeof(pct), "%u.%u", (unsigned)(pct10 / 10), (unsigned)(pct10 % 10));

        out_multi("  %s%-4d%s %-12s %s%-6s%s %-4u %-11s %5s %-8s %s",
                  C_CYAN, t->pid, C_RESET,
                  t->name,
                  state_colour(t->state), state_text(t->state), C_RESET,
                  (unsigned)t->core,
                  stack, pct, cpu,
                  wide ? t->path : "");

        // A stack over 80% used is about to be a memory-corruption bug rather
        // than a crash, so it is worth saying before it happens.
        if (t->stack_size && t->stack_used * 100 / t->stack_size >= 80)
            out_warn("  pid %d is using %u%% of its stack.", t->pid,
                     (unsigned)(t->stack_used * 100 / t->stack_size));
    }

    // How busy the machine is, under the list rather than in it: it is a
    // property of the device, not of any one task. Sampled since the last time
    // anything asked, so running `ps` twice a second gives a live figure.
    out_multi("  %s%u task%s  \u00b7  CPU %u%% (over %u ms)  \u00b7  %lu KB free%s",
              C_GRAY, (unsigned)shown, shown == 1 ? "" : "s",
              (unsigned)task_cpu_percent(), (unsigned)window,
              (unsigned long)(heap_free() / 1024), C_RESET);
    return 0;
}

static int cmd_kill(int argc, char **argv) {
    if (argc < 2) { help_usage("kill"); return 1; }
    int bad = 0;
    for (int i = 1; i < argc; i++) {
        char *end = nullptr;
        long pid = strtol(argv[i], &end, 10);
        if (end == argv[i] || *end) { out_err("Not a pid: %s", argv[i]); bad++; continue; }

        const TaskInfo *t = task_find((int)pid);
        if (!t) { out_err("No task with pid %ld.", pid); bad++; continue; }

        // An ordinary account stops only what is its own. Over SSH that means
        // the tasks of its own logins; at the console, the ones that follow
        // the console. Anything else — the SSH server, another person's
        // session, a service — is an admin's to stop.
        if (!ident_may_stop((int)pid)) {
            out_err("pid %ld is not yours to stop. An admin can.", pid);
            bad++;
            continue;
        }

        // A finished task is reaped rather than killed — same command, since
        // "get rid of this line in ps" is the same intent either way.
        if (t->state == TASK_DONE) {
            task_reap((int)pid);
            out_ok("Cleared finished task %ld.", pid);
            continue;
        }
        if (!task_kill((int)pid)) {
            // Named by what each is, not by number: the shell is not pid 1
            // (that is init, the boot task), and it said so for the wrong one.
            const char *why = pid == task_shell_pid() ? "  It is the shell." :
                              pid == 1                ? "  It is init, the task the system starts on." : "";
            out_err("Cannot stop pid %ld.%s", pid, why);
            bad++;
            continue;
        }
        // Cooperative: it stops at its next yield point, where it is not holding
        // a lock or part-way through a flash write. Saying so is better than
        // implying it is already gone.
        out_ok("Asked '%s' (pid %ld) to stop.", t->name, pid);
    }
    return bad ? 1 : 0;
}

// --- top -------------------------------------------------------------------------
//
// ps that keeps itself up to date: memory, what holds it, disk activity and the
// busiest tasks, redrawn in place in the normal screen. No package and no
// full-screen terminal, so it costs no memory beyond its stack and runs where
// htop cannot (beside tailnet on a Pico 2 W, at a serial console, inside tabs).
//
//   top              every 2 s until Ctrl+C
//   top <secs>       every secs
//   top -n 1         once (what a pipe, a script or `rpc exec` gets anyway)

enum { TOP_TASKS = 32, TOP_SHOW = 12 };

struct TopRow { int pid; char name[16]; char state[8]; uint8_t core; uint32_t pct10; uint32_t stack_used, stack_size; };

static void kb(char *out, unsigned cap, uint32_t bytes) {
    if (bytes >= 1024 * 1024) snprintf(out, cap, "%u.%u MB", (unsigned)(bytes >> 20), (unsigned)(((bytes >> 10) % 1024) * 10 / 1024));
    else snprintf(out, cap, "%u KB", (unsigned)((bytes + 512) / 1024));
}

// One frame. Returns how many lines it printed, for the next frame to go back over.
static int top_frame(uint32_t window_ms, const uint32_t *before_ms, const int *before_pid, uint32_t nb,
                     bool redraw) {
    const char *el = redraw ? "\033[K" : "";
    int lines = 0;
    char a[16], b[16], c[16], d[16];

    uint32_t total = heap_total(), free_b = heap_free(), largest = heap_largest(), cn = 0;
    uint32_t cached = apps_cache_bytes(&cn);
    kb(a, sizeof a, total - free_b); kb(b, sizeof b, total); kb(c, sizeof c, free_b); kb(d, sizeof d, largest);
    char cs[32] = "";
    if (cached) { char e[16]; kb(e, sizeof e, cached); snprintf(cs, sizeof cs, "  \u00b7  cached %s", e); }
    out_multi("  %sMem%s   %s of %s used  ·  %s free  ·  largest %s%s%s",
              C_CYAN, C_RESET, a, b, c, d, cs, el);
    lines++;

    {
        // Swap, when there is any: what is in it, what it can hold, and what
        // Swap.Auto has moved out of RAM. One line, so a board without swap
        // loses nothing on screen.
        SwapTotals sw;
        swap_totals(&sw);
        if (sw.size_bytes || sw.paged_bytes || sw.page_outs) {
            kb(a, sizeof a, sw.used_bytes); kb(b, sizeof b, sw.size_bytes);
            out_multi("  %sSwap%s  %s of %s  \u00b7  %u hits  \u00b7  paged out %u, back in %u%s",
                      C_CYAN, C_RESET, a, b, (unsigned)sw.hits, (unsigned)sw.page_outs,
                      (unsigned)sw.page_ins, el);
            lines++;
        }
    }

    IoRates r;
    iostat_rates(IO_FLASH, &r);
    char rd[20], wr[20];
    iostat_fmt_rate(r.read_bps, rd, sizeof rd);
    iostat_fmt_rate(r.write_bps, wr, sizeof wr);
    out_multi("  %sDisk%s  flash %u.%u%% busy  ·  read %s  ·  write %s  ·  CPU %u%%%s",
              C_CYAN, C_RESET, (unsigned)(r.busy_permille / 10), (unsigned)(r.busy_permille % 10), rd, wr,
              (unsigned)task_cpu_percent(), el);
    lines++;

    // What holds memory beyond the OS: the loaded packages, biggest first.
    char pk[160] = "";
    {
        const char *nm[8]; uint32_t by[8]; bool use[8]; uint32_t n = 0;
        const char *name; uint32_t bytes; bool in_use;
        for (uint32_t i = 0; n < 8 && apps_loaded_at(i, &name, &bytes, &in_use); i++) {
            uint32_t j = n++;
            while (j && by[j - 1] < bytes) { nm[j] = nm[j - 1]; by[j] = by[j - 1]; use[j] = use[j - 1]; j--; }
            nm[j] = name; by[j] = bytes; use[j] = in_use;
        }
        for (uint32_t i = 0; i < n; i++) {
            size_t l = strlen(pk);
            kb(a, sizeof a, by[i]);
            snprintf(pk + l, sizeof pk - l, "%s%s %s%s", i ? "  ·  " : "", nm[i], a, use[i] ? "" : " (idle)");
        }
    }
    out_multi("  %sPkgs%s  %s%s", C_CYAN, C_RESET, pk[0] ? pk : "none loaded", el);
    lines++;

    // Tasks, busiest first.
    TopRow rows[TOP_TASKS];
    uint32_t n = 0;
    for (uint32_t i = 0; i < task_count() && n < TOP_TASKS; i++) {
        const TaskInfo *t = task_at(i);
        if (!t) break;
        TopRow &w = rows[n++];
        w.pid = t->pid;
        snprintf(w.name, sizeof w.name, "%s", t->name);
        snprintf(w.state, sizeof w.state, "%s", state_text(t->state));
        w.core = (uint8_t)t->core;
        w.stack_used = t->stack_used; w.stack_size = t->stack_size;
        uint32_t was = 0;
        for (uint32_t j = 0; j < nb; j++) if (before_pid[j] == t->pid) { was = before_ms[j]; break; }
        uint32_t dt = t->cpu_ms >= was ? t->cpu_ms - was : 0;
        w.pct10 = t->pid == 1 ? 0 : (uint32_t)((uint64_t)dt * 1000 / (window_ms ? window_ms : 1));
        if (w.pct10 > 1000) w.pct10 = 1000;
    }
    for (uint32_t i = 1; i < n; i++) {                   // insertion sort: at most 32
        TopRow k = rows[i]; uint32_t j = i;
        while (j && rows[j - 1].pct10 < k.pct10) { rows[j] = rows[j - 1]; j--; }
        rows[j] = k;
    }
    out_multi("  %s%-4s %-14s %-6s %-4s %6s  %-11s%s%s", C_GRAY, "PID", "NAME", "STATE", "CORE", "CPU%",
              "STACK", C_RESET, el);
    lines++;
    for (uint32_t i = 0; i < n && i < TOP_SHOW; i++) {
        const TopRow &w = rows[i];
        char st[40] = "-";
        if (w.stack_size) { fmt_size(w.stack_used, a, sizeof a); fmt_size(w.stack_size, b, sizeof b); snprintf(st, sizeof st, "%s/%s", a, b); }
        out_multi("  %s%-4d%s %-14s %-6s %-4u %3u.%u  %-11s%s", C_CYAN, w.pid, C_RESET, w.name, w.state,
                  (unsigned)w.core, (unsigned)(w.pct10 / 10), (unsigned)(w.pct10 % 10), st, el);
        lines++;
    }
    if (n > TOP_SHOW) { out_multi("  %s... %u more ('ps' lists them all)%s%s", C_GRAY, (unsigned)(n - TOP_SHOW), C_RESET, el); lines++; }
    return lines;
}

static int cmd_top(int argc, char **argv) {
    uint32_t secs = 2;
    bool once = !out_to_screen();          // a pipe, a script, rpc exec: one frame
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-n") && i + 1 < argc) { once = atoi(argv[++i]) <= 1; }
        else if (argv[i][0] >= '0' && argv[i][0] <= '9') { secs = (uint32_t)atoi(argv[i]); if (!secs) secs = 1; }
        else { help_usage("top"); return 1; }
    }
    int prev = 0;
    for (;;) {
        int pid[TOP_TASKS]; uint32_t ms[TOP_TASKS], nb = 0;
        for (uint32_t i = 0; i < task_count() && nb < TOP_TASKS; i++) {
            const TaskInfo *t = task_at(i);
            if (!t) break;
            pid[nb] = t->pid; ms[nb] = t->cpu_ms; nb++;
        }
        (void)task_cpu_percent();
        uint32_t t0 = task_now_ms();
        // The first frame samples a quarter second so it appears at once; later
        // frames sample the whole interval, so a short burst is not missed.
        uint32_t wait = prev ? secs * 1000u : 250u;
        while (task_now_ms() - t0 < wait) {
            if (intr_check()) { if (prev) out_write("\033[J", 3); return 0; }
            task_sleep_ms(50);
        }
        if (prev) {
            char up[16];
            int n = snprintf(up, sizeof up, "\033[%dA\r", prev);
            out_write(up, (uint32_t)n);
        }
        prev = top_frame(task_now_ms() - t0, ms, pid, nb, !once);
        if (!once) out_write("\033[J", 3);
        if (once) return 0;
    }
}

void ps_register(void) {
    static const Command cmds[] = {
        {"ps",   "list running tasks  (-l for paths)", cmd_ps,   nullptr},
        {"kill", "stop a task",                         cmd_kill, nullptr},
        {"top",  "memory, packages, disk and the busiest tasks, kept up to date", cmd_top, nullptr},
    };
    for (const auto &c : cmds) cmd_register(&c);
    cmd_alias("tasks", "ps");
    cmd_alias("jobs",  "ps");
}
