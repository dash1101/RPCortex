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
#include "apps.h"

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

void tls_pump_report(void) __attribute__((weak));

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
    uint32_t sms = 0, spc = 0, slr = 0, sisr = 0, sexc = 0; bool scrit = false;
    bb_hold_live(&sms, &spc, &slr, &scrit, &sisr, &sexc);
    if (sms >= 100)
        out_multi("  Core 0's longest hold seen by the tick: %lu ms at pc 0x%08lx, lr 0x%08lx%s",
                  (unsigned long)sms, (unsigned long)spc, (unsigned long)slr,
                  scrit ? " (a lock held)" : "");
    // Time a task did not take: an interrupt handler ran over it (the radio's
    // lwIP work on a W board). The task named above only had the core.
    if (sms >= 100 && sisr)
        out_multi("    of which about %lu ms in interrupt handler %lu (exception number), not the task",
                  (unsigned long)sisr, (unsigned long)sexc);
    // TLS handshakes, which used to be the interrupt above (shell/tlspump.cpp; only
    // in images that speak TLS on a radio of their own, hence weak).
    if (tls_pump_report) tls_pump_report();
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

void ps_register(void) {
    static const Command cmds[] = {
        {"ps",   "list running tasks  (-l for paths)", cmd_ps,   nullptr},
        {"kill", "stop a task",                         cmd_kill, nullptr},
    };
    for (const auto &c : cmds) cmd_register(&c);
    cmd_alias("tasks", "ps");
    cmd_alias("jobs",  "ps");
}
