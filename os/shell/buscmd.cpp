// bus: the message bus (core/bus.h) at the shell.
//
//   bus                       its counters and every subscription: the pattern,
//                             who holds it, what waits in its queue, what it lost
//   bus pub <topic> <text>    publish the text (up to 64 bytes) on a topic
//   bus sub <pattern> [secs]  print what arrives until Ctrl+C, or for secs
//
// For trying a package that publishes or listens without writing a second one.
// Publishing from here is what any package may already do, so it needs nothing
// more. A subscription made here is held for the shell task that made it, in one
// of a few slots; a slot whose task has gone (killed part-way) gives its
// subscription back the next time `bus` runs.
#include "command.h"
#include "out.h"
#include "bus.h"
#include "interrupt.h"
#include "task.h"
#include "help.h"
#include "apps.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int api_bus_sub_as(const void *owner, const char *pattern);       // api.cpp
int api_bus_unsub_as(const void *owner, int id);
int api_bus_poll_as(const void *owner, int id, char *topic, void *buf, unsigned cap);
int api_bus_pub(const char *topic, const void *data, unsigned len);
int api_bus_list(BusSubInfo *out, int max, BusStats *st);
void api_bus_drop_owner(const void *owner);

// The shell's owners: one per task subscribed at the moment.
#define BUS_SHELL_SLOTS 4
struct ShellOwner { int pid; };
static ShellOwner g_owner[BUS_SHELL_SLOTS];

static bool task_gone(int pid) {
    const TaskInfo *t = task_find(pid);
    return !t || t->state == TASK_DONE;
}

// Give back what a task that has gone left subscribed.
static void sweep(void) {
    for (int i = 0; i < BUS_SHELL_SLOTS; i++)
        if (g_owner[i].pid && task_gone(g_owner[i].pid)) {
            api_bus_drop_owner(&g_owner[i]);
            g_owner[i].pid = 0;
        }
}

static ShellOwner *shell_slot(const void *owner) {
    for (int i = 0; i < BUS_SHELL_SLOTS; i++)
        if (owner == &g_owner[i]) return &g_owner[i];
    return nullptr;
}

static const char *err_text(int rc) {
    return rc == BUS_E_ARG ? "Not a topic: a-z 0-9 . _ - and single slashes, up to 24."
         : rc == BUS_E_FULL ? "All 12 subscriptions are in use." : "No memory for the queue.";
}

// A message as text when it is text, otherwise as hex.
static void show(const char *topic, const uint8_t *d, int n) {
    bool text = true;
    for (int i = 0; i < n; i++)
        if (d[i] < 0x20 || d[i] > 0x7e) { text = false; break; }
    if (text) { out_multi("%s%s%s  %.*s", C_GRAY, topic, C_RESET, n, (const char *)d); return; }
    char hex[BUS_MSG_MAX * 3 + 1];
    int h = 0;
    for (int i = 0; i < n; i++) h += snprintf(hex + h, sizeof(hex) - (size_t)h, i ? " %02x" : "%02x", d[i]);
    hex[h] = 0;
    out_multi("%s%s%s  [%d bytes] %s", C_GRAY, topic, C_RESET, n, hex);
}

static int list(void) {
    BusSubInfo l[BUS_SUBS_MAX];
    BusStats st;
    int n = api_bus_list(l, BUS_SUBS_MAX, &st);
    out_multi("  %lu published, %lu delivered, %lu dropped; %d of %d subscriptions in use",
              (unsigned long)st.published, (unsigned long)st.delivered, (unsigned long)st.dropped,
              n, BUS_SUBS_MAX);
    if (!n) return 0;
    out_multi("  %s id  pattern                   held by            waiting  lost%s", C_GRAY, C_RESET);
    for (int i = 0; i < n; i++) {
        char who[24];
        const ShellOwner *so = shell_slot(l[i].owner);
        const char *pkg = so ? nullptr : apps_name_of(l[i].owner);
        if (so) snprintf(who, sizeof(who), "shell, pid %d", so->pid);
        else snprintf(who, sizeof(who), "%s", pkg ? pkg : "(unloaded)");
        out_multi("  %3d  %-24s  %-18s %7u  %4lu", l[i].id, l[i].pattern, who, (unsigned)l[i].pending,
                  (unsigned long)l[i].dropped);
    }
    return 0;
}

static int pub(int argc, char **argv) {
    if (argc < 3) { help_usage("bus"); return 1; }
    char msg[BUS_MSG_MAX + 1];
    size_t n = 0;
    for (int i = 3; i < argc; i++) {
        size_t w = strlen(argv[i]) + (i > 3 ? 1 : 0);
        if (n + w > BUS_MSG_MAX) { out_err("Over %d bytes.", BUS_MSG_MAX); return 1; }
        if (i > 3) msg[n++] = ' ';
        memcpy(msg + n, argv[i], strlen(argv[i]));
        n += strlen(argv[i]);
    }
    int r = api_bus_pub(argv[2], msg, (unsigned)n);
    if (r < 0) { out_err("%s", err_text(r)); return 1; }
    out_ok("Published on %s; %d subscription%s took it.", argv[2], r, r == 1 ? "" : "s");
    return 0;
}

static int sub(int argc, char **argv) {
    if (argc < 3 || argc > 4) { help_usage("bus"); return 1; }
    unsigned secs = 0;
    if (argc == 4) {
        char *end = nullptr;
        long v = strtol(argv[3], &end, 10);
        if (!end || *end || v < 1 || v > 86400) { help_usage("bus"); return 1; }
        secs = (unsigned)v;
    }
    ShellOwner *me = nullptr;
    for (int i = 0; i < BUS_SHELL_SLOTS && !me; i++)
        if (!g_owner[i].pid) me = &g_owner[i];
    if (!me) { out_err("%d shells are listening already.", BUS_SHELL_SLOTS); return 1; }
    me->pid = task_self();
    int id = api_bus_sub_as(me, argv[2]);
    if (id < 0) { me->pid = 0; out_err("%s", err_text(id)); return 1; }
    out_info("Listening on %s. Ctrl+C stops.", argv[2]);
    uint32_t until = task_now_ms() + secs * 1000u;
    int got = 0;
    for (;;) {
        char topic[BUS_TOPIC_MAX + 1];
        uint8_t d[BUS_MSG_MAX];
        int n;
        while ((n = api_bus_poll_as(me, id, topic, d, sizeof(d))) >= 0) { show(topic, d, n); got++; }
        if (intr_check() || task_should_stop()) break;
        if (secs && (int32_t)(until - task_now_ms()) <= 0) break;
        task_sleep_ms(20);
    }
    api_bus_unsub_as(me, id);
    me->pid = 0;
    out_info("%d message%s.", got, got == 1 ? "" : "s");
    return 0;
}

static int cmd_bus(int argc, char **argv) {
    sweep();
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "list"))) return list();
    if (!strcmp(argv[1], "pub")) return pub(argc, argv);
    if (!strcmp(argv[1], "sub")) return sub(argc, argv);
    help_usage("bus");
    return 1;
}

void bus_register(void) {
    static const Command c{"bus", "The message bus: publish, listen, see who is subscribed", cmd_bus, nullptr};
    cmd_register(&c);
}
