// The scheduler, on two real cores.
//
// Every other host test runs task_core_count() == 1, with the note that "the
// cross-core guard has nothing to guard". That is true, and it is also why a
// whole class of bug shipped undetected: the device runs two cores, and a
// single-core harness cannot see a task being scheduled onto both at once. The
// symptom was a hard fault with a nonsense PC whenever anything ran in the
// background, and twenty-eight green suites had nothing to say about it.
//
// This one runs the real reschedule() from two POSIX threads against one task
// table, with a real mutex behind lock_hw_enter, and asserts the single
// invariant the scheduler exists to keep:
//
//     no task is ever executing on more than one core at a time.
//
// WHAT IS AND IS NOT MODELLED
//
// The platform seam here does not switch stacks. It does not need to: the bug
// is in the bookkeeping, not the register save, and emulating Cortex-M stack
// switching across pthreads would test ucontext rather than task.cpp. What the
// seam does is what the device does — write the outgoing stack pointer, clear
// the outgoing `live` flag, then hand the core over — and it counts how many
// cores believe they are running each task while doing it. A core thread here
// is therefore a core that runs whatever the scheduler gives it, forever,
// which is exactly what core1_main does on the device.
//
// The one thing this CANNOT catch is a missing barrier. The clear of `live`
// must not become visible before the stack pointer is written, and x86 will
// not reorder those stores where Cortex-M33 will. The DMB in task_switch.S is
// there on the strength of the architecture, not of this test.
#include "task.h"
#include "lock.h"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <atomic>

static int g_checks, g_fails;
static void ck(bool cond, const char *what) {
    g_checks++;
    if (!cond) { printf("  FAIL: %s\n", what); g_fails++; }
}

// --- the platform seam, on two threads --------------------------------------

#define SLOT_MAX 32

// One slot per spawned context. The address of a slot is the opaque "stack
// pointer" the scheduler stores and hands back, which is what lets the seam map
// a switch back to the task it belongs to.
struct Slot {
    std::atomic<int> on_cpu;      // how many cores think they are running it
};
static Slot  g_slot[SLOT_MAX];
static int   g_slot_n;

// Violations are recorded rather than asserted on the spot: the failure happens
// on whichever core loses the race, and aborting there would lose the count.
static std::atomic<int> g_double_sched;

static int idx_of(const void *p) {
    const Slot *s = (const Slot *)p;
    if (!p || s < g_slot || s >= g_slot + SLOT_MAX) return -1;
    return (int)(s - g_slot);
}

extern "C" {

void *task_ctx_init(void *, TaskEntry) {
    if (g_slot_n >= SLOT_MAX) { fprintf(stderr, "  seam exhausted\n"); abort(); }
    int i = g_slot_n++;
    g_slot[i].on_cpu.store(0);
    return &g_slot[i];
}

// The device's sequence, with the window between the unlock and the stack-
// pointer store widened so two threads reliably overlap it. On hardware that
// window is a handful of instructions; here it has to be big enough that the
// scheduler on the other core gets a chance to look at the table while this
// task's saved context is still stale.
void task_ctx_switch(void **save_sp, void *to_sp, volatile bool *live_out) {
    int to = idx_of(to_sp);

    // Arriving. If anyone else still believes they are running this task, its
    // stack is about to be used by two cores at once.
    if (to >= 0 && g_slot[to].on_cpu.fetch_add(1) != 0)
        g_double_sched++;

    for (int i = 0; i < 8; i++) sched_yield();

    int from = idx_of(*save_sp);
    if (from >= 0) {
        *save_sp = &g_slot[from];        // the store the assembly does
        g_slot[from].on_cpu--;           // ...before advertising, so that a
    }                                    //    cleared flag implies a dropped claim
    // The scheduler context switching into a task parks itself, as the
    // assembly does: g_sched_sp[core] becomes non-null and something can come
    // back to it. Without this the harness never had a parked scheduler, and
    // the path that returns to one (a finished task, or one moved off the
    // core) could not be reached here at all.
    else if (save_sp) {
        static int sched_ctx;
        *save_sp = &sched_ctx;
    }
    if (live_out) *live_out = false;
}

// A real lock: the whole point is that two cores contend for it.
static pthread_mutex_t g_hw = PTHREAD_MUTEX_INITIALIZER;
void lock_hw_init(void) {}
void lock_hw_enter(void) { pthread_mutex_lock(&g_hw); }
void lock_hw_exit(void)  { pthread_mutex_unlock(&g_hw); }

static __thread unsigned t_core;
unsigned lock_hw_core(void)     { return t_core; }
uint32_t task_this_core(void)   { return t_core; }
uint32_t task_core_count(void)  { return 2; }

// A real clock, so sleeping tasks actually come due.
static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
uint32_t task_now_us(void) { return (uint32_t)now_us(); }
uint32_t task_now_ms(void) { return (uint32_t)(now_us() / 1000u); }

void task_watchdog_start(void) {}
void task_watchdog_feed(void)  {}
uint32_t task_main_stack_headroom(void) { return 1024 * 1024; }
uint32_t task_main_stack_size(void)     { return 1024 * 1024; }
void task_main_stack_paint(void) {}
uint32_t task_main_stack_used(void)     { return 0; }
void task_stack_overflow(const char *n, uint32_t) {
    fprintf(stderr, "  *** stack overflow reported for '%s' ***\n", n ? n : "?");
    abort();
}

// The protection seam. This harness models cores as threads and has no MPU, so
// there is nothing to program — but these sit on the context-switch path, and
// a missing definition here would mean the race harness was not exercising the
// same code the device runs. task_test.cpp is where their behaviour is checked.
void task_stack_guard_set(const void *, uint32_t) {}
void task_app_mem_apply(const TaskAppMem *) {}
void task_slot_recycled(int) {}

// No sandbox on the host, so a task is always on its own stack.
extern "C" bool sandbox_guard_stack(int, void **, unsigned *) { return false; }

// No interrupts to mask on the host, and no protection unit to race with.
extern "C" unsigned task_irq_save(void) { return 0; }
extern "C" void task_irq_restore(unsigned) {}

}  // extern "C"

// --- the cores --------------------------------------------------------------

static std::atomic<bool> g_stop;

// Tasks never run their own entry function — the seam does not switch stacks —
// so a core is simply something that keeps asking the scheduler for work. Both
// kinds of yield are exercised: a plain one, which parks the task READY, and a
// sleep, which parks it SLEEPING with a deadline. They open different windows.
static std::atomic<long> g_rounds;

static void run_core(unsigned core) {
    t_core = core;
    unsigned n = core * 7919 + 1;
    while (!g_stop.load()) {
        n = n * 1103515245u + 12345u;
        if ((n >> 16) % 4 == 0) task_sleep_ms(1);
        else                    task_yield();
        g_rounds++;
    }
}

static void *core1_main(void *) { run_core(1); return nullptr; }

// Phase 2: a sleeping task must not keep its core while others come due.
//
// The scheduler only reaches the sleep path when NOTHING else is runnable, so
// phase 1 never touches it — six busy workers mean pick() always finds someone.
// This phase runs ONE core with every task pinned to it and every task asleep,
// which is the only shape where the question arises at all.
//
// This is a SMOKE TEST for that path, not a proof of the handover. It is the
// only place in the suite the sleep path executes at all, so it is what stops a
// change there from going completely unexercised, and the double-schedule
// assertion below applies to it as much as to phase 1.
//
// It is deliberately not a performance assertion. Handing the core over does
// measure better — roughly 101 short sleeps against 53 when the handover is
// removed — but the ratio swings with the task mix, and every threshold tried
// either passed both ways or would be flaky on a loaded machine. A number that
// cannot fail honestly is worse than no number, so the bound below is loose and
// only catches the path breaking outright.
#define LONG_SLEEP_MS 500
#define SHORT_SLEEP_MS 20
static std::atomic<long> g_short_done;

static void run_core_staggered(void) {
    t_core = 0;
    while (!g_stop.load()) {
        // Exactly two tasks: the adopted one sleeps long, the other briefly.
        // Any more and somebody is always due, pick() never returns null, and
        // the sleep path this exists to exercise is never reached at all.
        if (task_self() == 1) {
            task_sleep_ms(LONG_SLEEP_MS);
        } else {
            task_sleep_ms(SHORT_SLEEP_MS);
            g_short_done++;
        }
    }
}

static int spin(void *) { return 0; }        // never reached; see above

int main(void) {
    printf("smp_test — the scheduler on two cores\n");

    t_core = 0;
    task_init("shell");

    // --- phase 2: sleepers must release the core ----------------------------
    //
    // Everything pinned to core 0, so the tasks genuinely contend for one core
    // rather than spreading out and never needing to hand anything over.
    task_spawn("sleeper", "(test)", spin, nullptr, TASK_STACK_MIN, AFFINITY_CORE0);

    pthread_t stopper2;
    pthread_create(&stopper2, nullptr, [](void *) -> void * {
        struct timespec ts = { 2, 0 };
        nanosleep(&ts, nullptr);
        g_stop.store(true);
        return nullptr;
    }, nullptr);
    run_core_staggered();
    pthread_join(stopper2, nullptr);

    long sd = g_short_done.load();
    printf("  %ld short sleeps completed while a long one was pending\n", sd);
    // Loose on purpose; see the note above the phase. This catches the sleep
    // path failing to complete sleeps at all, not the handover specifically.
    ck(sd > 20, "sleeps complete while another task holds a long deadline");
    ck(g_double_sched.load() == 0, "and still nothing is double-scheduled");


    g_stop.store(false);      // phase 2 left it set

    // AFFINITY_ANY throughout: a task that cannot migrate cannot be scheduled
    // onto two of them, so pinned tasks would make this test vacuous. On the
    // device these are the package, job and network tasks.
    int spawned = 0;
    for (int i = 0; i < 6; i++)
        if (task_spawn("worker", "(test)", spin, nullptr,
                       TASK_STACK_MIN, AFFINITY_ANY) > 0) spawned++;
    ck(spawned == 6, "six migratable tasks spawned");

    pthread_t c1;
    ck(pthread_create(&c1, nullptr, core1_main, nullptr) == 0, "second core started");

    // Core 0 runs the clock as well as its share of the work. Long enough that
    // a window of a few instructions, sampled by the other core continuously,
    // is hit many times over rather than once if lucky.
    pthread_t stopper;
    // Three seconds at least, then until the count is reached or 30 s have
    // gone. A fixed three seconds failed "the cores actually got work done" on a
    // build machine running several other builds at once (load average 15):
    // the test measured the machine, not the scheduler.
    pthread_create(&stopper, nullptr, [](void *) -> void * {
        struct timespec ts = { 0, 100 * 1000 * 1000 };
        for (int tenths = 0; tenths < 300; tenths++) {
            if (tenths >= 30 && g_rounds.load() > 10000) break;
            nanosleep(&ts, nullptr);
        }
        g_stop.store(true);
        return nullptr;
    }, nullptr);

    run_core(0);
    pthread_join(c1, nullptr);
    pthread_join(stopper, nullptr);

    long rounds = g_rounds.load();
    printf("  %ld scheduling rounds across two cores\n", rounds);
    ck(rounds > 10000, "the cores actually got work done");

    int dbl = g_double_sched.load();
    if (dbl) printf("  %d task(s) scheduled onto two cores at once\n", dbl);
    ck(dbl == 0, "no task ever ran on two cores at once");

    // Every worker got scheduled, repeatedly. Without this the test could pass
    // by never exercising anything — six tasks nobody ever picked up cannot be
    // picked up twice either.
    uint32_t busy = 0;
    for (uint32_t i = 0; i < task_count(); i++) {
        const TaskInfo *ti = task_at(i);
        if (ti && ti->switches > 100) busy++;
    }
    ck(busy >= 6, "every task was scheduled many times over");

    // --- phase 3: affinity actually gates who may pick a task ---------------
    //
    // What the network lock depends on. NOT task_migrate_to itself: this
    // harness models a core as a thread, so a task cannot move between them
    // and migrate_to would either return instantly or spin, proving nothing.
    // Phase 4 drives the same steps by hand (set the affinity, yield, the other
    // core picks it up), which is where the move was found to fail.
    //
    // What IS testable is the mechanism underneath it: once a task's affinity
    // says core 0, the other core must stop picking it up. Without that,
    // migrating is pointless because core 1 would take the task straight back.
    g_stop.store(false);
    int pinned = task_spawn("pinned", "(test)", spin, nullptr,
                            TASK_STACK_MIN, AFFINITY_ANY);
    ck(pinned > 0, "spawned a task to pin");
    ck(task_affinity(pinned) == AFFINITY_ANY, "it starts unpinned");

    ck(task_set_affinity(pinned, AFFINITY_CORE0), "its affinity can be changed");
    ck(task_affinity(pinned) == AFFINITY_CORE0, "and the change sticks");

    // Core 1 must now refuse it however long it looks. Driven from a real
    // second thread, because that is the core that must do the refusing.
    static std::atomic<int> stolen;
    stolen.store(0);
    static int pinned_pid;
    pinned_pid = pinned;
    pthread_t c1c;
    pthread_create(&c1c, nullptr, [](void *) -> void * {
        t_core = 1;
        for (int i = 0; i < 20000; i++) {
            task_yield();
            if (task_self() == pinned_pid) stolen++;
        }
        return nullptr;
    }, nullptr);
    pthread_join(c1c, nullptr);
    ck(stolen.load() == 0, "core 1 never picks up a task pinned to core 0");

    ck(task_set_affinity(pinned, AFFINITY_ANY), "and it can be unpinned again");

    // --- phase 4: a task told to move really leaves an idle core ------------
    //
    // task_migrate_to's mechanism, end to end on the scheduler's side: set the
    // affinity to the other core, yield, and the other core picks it up. The
    // case that broke was the quiet one: nothing else runnable on the core the
    // task was leaving, so reschedule "carried on" with it right there, every
    // time, and the move never happened. On the device that was every SSH
    // session on core 1 after a reboot, unable to use the network at all.
    //
    // Everything else is pinned to core 0 for this, so core 1 has exactly one
    // task it may run.
    static int others[64], others_aff[64];
    int n_others = 0;
    for (uint32_t i = 0; i < task_count() && n_others < 64; i++) {
        const TaskInfo *ti = task_at(i);
        if (!ti || ti->pid <= 0) continue;
        others[n_others] = ti->pid;
        others_aff[n_others] = (int)task_affinity(ti->pid);
        task_set_affinity(ti->pid, AFFINITY_CORE0);
        n_others++;
    }
    static int mover_pid;
    mover_pid = task_spawn("mover", "(test)", spin, nullptr, TASK_STACK_MIN, AFFINITY_CORE1);
    ck(mover_pid > 0, "spawned a task on core 1");

    static std::atomic<int> picked1, left1;
    picked1.store(0); left1.store(0);
    pthread_t m1;
    pthread_create(&m1, nullptr, [](void *) -> void * {
        t_core = 1;
        for (int i = 0; i < 20000 && task_self() != mover_pid; i++) task_yield();
        picked1.store(task_self() == mover_pid);
        if (!picked1.load()) return nullptr;
        // Now running as the mover, on core 1, with nothing else core 1 may run.
        task_set_affinity(mover_pid, AFFINITY_CORE0);
        for (int i = 0; i < 200 && task_self() == mover_pid; i++) task_yield();
        left1.store(task_self() != mover_pid);
        return nullptr;
    }, nullptr);
    pthread_join(m1, nullptr);
    ck(picked1.load() == 1, "core 1 picks up the one task it may run");
    ck(left1.load() == 1, "told to move to core 0, it leaves core 1 although core 1 has nothing else");

    static std::atomic<int> got0;
    got0.store(0);
    pthread_t m0;
    pthread_create(&m0, nullptr, [](void *) -> void * {
        t_core = 0;
        for (int i = 0; i < 20000 && task_self() != mover_pid; i++) task_yield();
        got0.store(task_self() == mover_pid);
        return nullptr;
    }, nullptr);
    pthread_join(m0, nullptr);
    ck(got0.load() == 1, "and core 0 then takes it, which is the move completed");
    ck(g_double_sched.load() == 0, "without it ever being on both cores");

    for (int i = 0; i < n_others; i++)
        task_set_affinity(others[i], (TaskAffinity)others_aff[i]);

    printf("\n  %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
