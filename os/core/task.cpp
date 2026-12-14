#include "task.h"
#include "latency.h"
#include "lock.h"
#include "blackbox.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#if defined(ESP_PLATFORM)
#include "esp_heap_caps.h"
#endif

// A task's bookkeeping plus the two things TaskInfo does not expose: its saved
// stack pointer, and the block it was allocated from.
struct Task {
    TaskInfo info;
    void    *sp;            // saved stack pointer while not running
    // The stack, twice over. `stack` is where it actually begins — aligned, so
    // the hardware guard can be placed on it — and `stack_raw` is what malloc
    // returned and what must be given back. They differ by up to 31 bytes, and
    // freeing the wrong one corrupts the heap in a way that surfaces much later
    // somewhere else.
    //
    // Both are null for the adopted main task: it runs on the C startup stack,
    // which this scheduler neither allocated nor may release.
    void    *stack;
    void    *stack_raw;
    TaskFn   fn;
    void    *arg;
    uint32_t wake_at_ms;    // for TASK_SLEEPING
    uint32_t entered_ms;    // when it last got the core, for cpu_ms
    uint32_t entered_us;    // the same in microseconds, for its slice (core/latency.h)
    uint32_t ready_us;      // when it was last parked still runnable, for its wait
    uint32_t stop_at_ms;    // when it was first asked to stop (task_stop_ignored_ms)

    // True while this task's context is ON a core — from the moment a core
    // claims it until its stack pointer has actually been written away.
    //
    // `state` alone cannot express that. A task is marked READY (or SLEEPING,
    // deadline passed) while it is still physically executing, because the
    // state is set inside the scheduler lock but `sp` is not written until
    // task_ctx_switch runs, after the lock is released. In that window the
    // other core would pick it up and resume from the STALE sp left by its
    // previous park — a stack region long since overwritten. Restoring from it
    // pops rubbish into pc and lr, which was every hard fault seen while
    // anything ran in the background.
    //
    // runnable_on refuses a live task, so the window closes. Cleared inside
    // task_ctx_switch, immediately after the stack pointer is stored, because
    // that is the only moment that qualifies: from a task's own point of view
    // task_ctx_switch does not return until it is resumed, and by then the flag
    // has to be set again rather than cleared.
    volatile bool live;

    // How many locks this task is holding. "Do not force-exit me right now"
    // belongs to the TASK, not to the core it happens to be on: a task can take
    // a lock on one core, yield, and be resumed on the other, and a per-core
    // count would then be decremented on a core that never incremented it. The
    // first core's count sticks at non-zero forever, which quietly disables
    // preemption there for the rest of the boot.
    uint32_t crit;

    // The package this task is currently executing, described for the
    // protection hardware — or nothing, which is the usual case.
    //
    // Held BY VALUE rather than as a pointer to the loader's own record. The
    // record for a package that runs and exits lives on the caller's stack, and
    // the one for a resident package lives in a table entry that unloading
    // frees; a pointer to either would outlive its subject in exactly the
    // circumstances where a stale protection region does the most damage.
    // Twenty-four bytes a task is a cheap way not to have to think about it.
    TaskAppMem app_mem;
    bool       app_mem_set;
    // Where fw_malloc sends this task while it is inside a sandboxed package.
    // Owned by whoever set it; the scheduler only carries it.
    Arena     *arena;
    TaskShell  shell;
    // Finished, and what it held already given back by task_release_finished:
    // the slot stays only for its exit status and the figures ps shows.
    bool       released;
};

// Set by task_exit, cleared by the sweep that acts on it: is there a finished
// task whose memory may not have been given back yet?
static volatile bool g_finished_pending;

static bool     g_up;                // task_init has run
static Task     g_tasks[TASK_MAX];
static uint32_t g_used;              // highest slot ever used; slots are stable
static int      g_next_pid = 1;

// One "currently running" slot per core, so both cores can be inside the
// scheduler at once without agreeing on a single global.
#define MAX_CORES 2
static int      g_current[MAX_CORES] = { -1, -1 };
static void    *g_sched_sp[MAX_CORES];    // where the scheduler loop parked
// HOW MANY CORES, ASKED RATHER THAN REMEMBERED.
//
// This used to be latched in task_init. On this port task_core_count answers
// "has core 1 been launched", and main.cpp launches it well AFTER task_init —
// so the answer was cached as 1 for the life of the device, on a machine with
// two. The one caller that reads it is task_migrate_to, which therefore
// reported that there was nowhere else to go and refused every migration to
// core 1. That is the mechanism the network lock relies on to move a task to
// the core that owns the radio.
//
// Cheap enough to ask each time: one volatile read on this port, a constant
// elsewhere. A number that can change is not a number to cache.
static inline uint32_t cores(void) {
    uint32_t n = task_core_count();
    return n > MAX_CORES ? MAX_CORES : n;
}

// The stack is filled with this before use, so the high-water mark can be found
// by counting how much of it is still untouched. That is the only way to report
// stack usage honestly without instrumenting every call.
#define STACK_PAINT 0xA5A5A5A5u
// A distinct value at the very bottom, so an overflow is detectable even after
// the paint above it has legitimately been used.
#define STACK_GUARD 0xDEADBE57u

// Re-establish the hardware protection for whatever is now running on this
// core, and be called at EVERY point where execution resumes.
//
// The protection hardware belongs to the core, and a task does not: it parks on
// one and, 99 times in 100 on this chip, comes back on the other. So a guard
// installed when a task was created, or by the core that parked it, describes a
// stack that is not the one in use. That failure is completely silent — the
// guard still works, it just protects somebody else — which is why this is one
// function called from a handful of places rather than three lines copied to
// each of them.
//
// Null means the core's own scheduler context, which runs on the boot stack.
extern "C" bool sandbox_guard_stack(int slot, void **base, unsigned *size);

static void arm_protection(Task *t) {
    // ALL OF IT, OR NONE OF IT.
    //
    // Below this line a stack limit and five protection regions are programmed
    // one register at a time, and every intermediate state describes a machine
    // that does not exist: this task's stack guard against the last task's
    // regions, or four regions from one package and one from another. An
    // exception arriving inside that sequence is checked against whatever half
    // has landed.
    //
    // reschedule already masks around its call, for the narrower window between
    // the stack pointer changing and the regions following it. This is the same
    // rule applied one level down, so the three callers that are NOT the
    // scheduler — task_app_mem_set, task_app_mem_clear and the re-arm after a
    // package returns — get it too. The pairs nest: task_irq_save returns the
    // previous state and task_irq_restore only re-enables if it was enabled.
    unsigned irq = task_irq_save();

    // A task inside a package is running on the PACKAGE's stack, not its own.
    //
    // Arming the guard against the task's stack there is not a missing check,
    // it is a fault: the stack pointer is in a different allocation, and
    // whether it lands above or below the limit depends on where the heap put
    // the two. It faulted intermittently, moved with the heap layout, and
    // reported a stack overflow in a task with most of its stack unused.
    void *sb = nullptr;
    unsigned sbsz = 0;
    if (t && sandbox_guard_stack((int)(t - g_tasks), &sb, &sbsz))
        task_stack_guard_set(sb, sbsz);
    else if (t && t->stack) task_stack_guard_set(t->stack, t->info.stack_size);
    else                    task_stack_guard_set(nullptr, 0);
    task_app_mem_apply(t && t->app_mem_set ? &t->app_mem : nullptr);

    task_irq_restore(irq);
}

static Task *slot_of(int pid) {
    for (uint32_t i = 0; i < TASK_MAX; i++)
        if (g_tasks[i].info.state != TASK_FREE && g_tasks[i].info.pid == pid)
            return &g_tasks[i];
    return nullptr;
}

// The running task on this core.
//
// Memoised, because this is now on the hot path twice over: every lock acquire
// and release asks whether the current task is in a critical section, and a
// full-screen redraw takes the output lock hundreds of times. Without the memo
// each of those walked the whole table looking up a pid it had just looked up.
//
// Safe against the other core: the entry is per-core and validated against the
// pid before use, and the task a core is currently running cannot be freed or
// reused underneath it — it is live by definition.
static Task *cur(void) {
    unsigned c = task_this_core() % MAX_CORES;
    int pid = g_current[c];
    if (pid < 0) return nullptr;
    static Task *memo[MAX_CORES];
    Task *m = memo[c];
    if (m && m->info.pid == pid && m->info.state != TASK_FREE) return m;
    Task *t = slot_of(pid);
    memo[c] = t;
    return t;
}

// --- stack accounting -------------------------------------------------------

static void paint(void *base, uint32_t bytes) {
    uint32_t *p = (uint32_t *)base;
    for (uint32_t i = 0; i < bytes / 4; i++) p[i] = STACK_PAINT;
    for (uint32_t i = 0; i < TASK_GUARD_BYTES / 4; i++) p[i] = STACK_GUARD;
}

// True when the tripwire is intact. The stack grows DOWN, so the guard sits at
// the lowest addresses and is the first thing an overflow reaches.
static bool guard_ok(const Task *t) {
    if (!t->stack) return true;                  // the adopted boot stack
    // On RP2040 these bytes are the MPU's no-access window: reading them is the
    // fault, and an overflow into them has already faulted. See task.h.
    if (TASK_GUARD_IN_HARDWARE) return true;
    const uint32_t *p = (const uint32_t *)t->stack;
    for (uint32_t i = 0; i < TASK_GUARD_BYTES / 4; i++)
        if (p[i] != STACK_GUARD) return false;
    return true;
}

static uint32_t high_water(const Task *t) {
    if (!t->stack) return 0;                     // adopted main stack: unknown
    const uint32_t *p = (const uint32_t *)t->stack;
    const uint32_t words = t->info.stack_size / 4;
    // Start ABOVE the guard. Its words hold STACK_GUARD rather than STACK_PAINT,
    // so a scan that began at zero would stop on the very first word and report
    // the entire stack as used.
    const uint32_t first = TASK_GUARD_BYTES / 4;
    uint32_t untouched = 0;
    for (uint32_t i = first; i < words; i++) {
        if (p[i] != STACK_PAINT) break;
        untouched++;
    }
    return t->info.stack_size - TASK_GUARD_BYTES - untouched * 4;
}

// --- scheduling -------------------------------------------------------------

static bool affinity_allows(const Task *t, uint32_t core) {
    if (t->info.affinity == AFFINITY_ANY) return true;
    if (t->info.affinity == AFFINITY_CORE0) return core == 0;
    return core == 1;
}

static bool runnable_on(const Task *t, uint32_t core) {
    // Still on a core, whatever its state says. Picking it here would run one
    // stack on two cores at once; see the comment on Task::live.
    if (t->live) return false;
    if (t->info.state == TASK_READY) {
        // fallthrough to the affinity test
    } else if (t->info.state == TASK_SLEEPING) {
        if ((int32_t)(task_now_ms() - t->wake_at_ms) < 0) return false;
    } else {
        return false;
    }
    return affinity_allows(t, core);
}

// Round-robin from the slot after the current one, so a task that yields does
// not immediately get the core back while something else is waiting.
static Task *pick(uint32_t core, int after_pid) {
    int start = 0;
    for (uint32_t i = 0; i < TASK_MAX; i++)
        if (g_tasks[i].info.state != TASK_FREE && g_tasks[i].info.pid == after_pid) {
            start = (int)i + 1;
            break;
        }
    for (uint32_t n = 0; n < TASK_MAX; n++) {
        Task *t = &g_tasks[(start + n) % TASK_MAX];
        if (t->info.state == TASK_FREE) continue;
        if (runnable_on(t, core)) return t;
    }
    return nullptr;
}

// Is anything but the idle task (pid 1) ready to run on this core? The idle
// task asks before it sleeps: it is always runnable, so the scheduler hands it
// the core in turn even while other work is waiting, and a millisecond's sleep
// taken then is a millisecond stolen from that work. A package calling the ABI
// in a loop yields on every call, and lost a fifth of its speed to it.
bool task_others_runnable(void) {
    uint32_t core = task_this_core();
    lock_hw_enter();
    Task *t = pick(core, 1);
    bool any = t && t->info.pid != 1;
    lock_hw_exit();
    return any;
}

// The host has nothing to sleep; task_rp2.cpp has the real one.
__attribute__((weak)) void task_idle_wait_us(uint32_t, unsigned) {}

// How long an idle core may sleep before it looks again. Task deadlines are in
// whole milliseconds, so a millisecond adds no lateness that was not there.
#define IDLE_WAIT_US 1000

// --- how busy the machine is -------------------------------------------------
//
// Every task already accumulates cpu_ms; what was missing is a DENOMINATOR.
// Total run time against total elapsed time is not it — a device idle for an
// hour and then busy for a second reads as idle, which is exactly the question
// nobody is asking. What people mean by "CPU usage" is a recent window.
//
// So this samples: the total CPU consumed across every task, remembered with
// the wall clock at the moment it was read. The next reader gets the difference
// over the difference, which is a live figure rather than a lifetime average.
//
// The idle loops are what makes the number meaningful. A core with nothing to
// run parks in core1_main or the scheduler, and neither is a task — so the
// time it spends there belongs to no cpu_ms and the percentage falls, which is
// the behaviour wanted.
struct CpuSample { uint32_t busy_ms; uint32_t wall_ms; };
static CpuSample g_cpu_last;
static uint32_t   g_cpu_pct;

uint32_t task_busy_ms(void) {
    uint32_t busy = 0;
    // Not pid 1: the idle task. Its time is the time nothing else wanted the
    // core, asleep or spinning, and counting it read an idle board as a third
    // busy.
    for (uint32_t i = 0; i < TASK_MAX; i++)
        if (g_tasks[i].info.state != TASK_FREE && g_tasks[i].info.pid != 1)
            busy += g_tasks[i].info.cpu_ms;
    return busy;
}

uint32_t task_cpu_percent(void) {
    // Without the idle task, as task_busy_ms: counting it read an idle Pico 2 W
    // as 39% busy, while every task listed under that total showed under 2%.
    uint32_t busy = task_busy_ms();

    uint32_t wall = task_now_ms();
    // A busy task that ended takes its time out of the sum, which would make
    // this negative (and, unsigned, a 100% reading). Count the window from here.
    uint32_t d_busy = busy >= g_cpu_last.busy_ms ? busy - g_cpu_last.busy_ms : 0;
    uint32_t d_wall = wall - g_cpu_last.wall_ms;

    // Too short a window is noise, not a reading — two samples a few
    // milliseconds apart land on whatever happened to be running. Below a
    // tenth of a second the previous answer is better than a fresh bad one.
    if (d_wall < 100) return g_cpu_last.busy_ms ? g_cpu_pct : 0;

    g_cpu_last.busy_ms = busy;
    g_cpu_last.wall_ms = wall;

    // Per CORE. Two cores each fully busy is 100%, not 200% — the figure people
    // read off a task manager is "how much of this machine is in use".
    uint32_t cores = task_core_count();
    if (!cores) cores = 1;
    uint32_t pct = (uint32_t)((uint64_t)d_busy * 100u / ((uint64_t)d_wall * cores));
    if (pct > 100) pct = 100;          // rounding, and a sample that straddles a switch
    g_cpu_pct = pct;
    return pct;
}

// --- lifecycle --------------------------------------------------------------

void task_init(const char *name) {
    memset(g_tasks, 0, sizeof(g_tasks));
    for (int i = 0; i < MAX_CORES; i++) g_current[i] = -1;

    g_up = true;

    Task &t = g_tasks[0];
    t.info.pid      = g_next_pid++;
    t.info.state    = TASK_RUNNING;
    t.info.affinity = AFFINITY_CORE0;      // it owns the terminal
    t.info.core     = 0;
    t.stack         = nullptr;             // the C startup stack; not ours to free
    // Its size IS known — the linker placed it — so the guard and `ps` can both
    // report something real for the task that runs every command.
    t.info.stack_size = task_main_stack_size();
    t.entered_ms    = task_now_ms();
    t.entered_us    = task_now_us();
    t.live          = true;                // it is running: this call is on its stack
    t.crit          = 0;
    snprintf(t.info.name, sizeof(t.info.name), "%s", name ? name : "init");
    snprintf(t.info.path, sizeof(t.info.path), "%s", "(kernel)");
    g_used = 1;
    g_current[0] = t.info.pid;

    // pid 1 runs on the C startup stack, which the platform locates from the
    // linker. Guarding it matters more than guarding any other: it is the task
    // the shell runs in, so every command and every package entry point is
    // somewhere on it.
    arm_protection(&t);
}

// Every task starts here rather than at fn directly, so a task that simply
// returns is cleaned up the same way as one that calls task_exit. Without this
// a returning task would run off the end of its stack into nothing.
static void task_trampoline(void) {
    Task *t = cur();
    // A brand-new task did not come back from a context switch, so nothing has
    // armed its guard yet. This is the other half of the rule in
    // arm_protection: every place execution resumes, including the first time.
    //
    // It arrives here with interrupts masked, because whichever task switched
    // to it masked them and this context never had a switch of its own to
    // unmask after. So it completes the pair.
    arm_protection(t);
    // A brand-new task arrives with interrupts masked, because whichever
    // context switched to it masked them and this one had no switch of its own
    // to restore after. Unmasking is right here: a task always begins with them
    // enabled.
    task_irq_restore(0);
    int rc = t->fn ? t->fn(t->arg) : 0;
    task_exit(rc);
}

int task_spawn(const char *name, const char *path, TaskFn fn, void *arg,
               uint32_t stack_bytes, TaskAffinity affinity) {
    if (!fn) return -1;
    if (stack_bytes < TASK_STACK_MIN) stack_bytes = TASK_STACK_MIN;
    stack_bytes = (stack_bytes + 7u) & ~7u;      // AAPCS wants 8-byte alignment

    // Claim a slot under the guard so two cores cannot take the same one. The
    // allocation happens after, outside it: malloc can be slow and the guard
    // masks interrupts.
    void *freeing  = nullptr;    // a reclaimed stack, released after the guard
    int   recycled = -1;         // the slot whose owner has gone, likewise

    lock_hw_enter();
    Task *t = nullptr;
    for (uint32_t i = 0; i < TASK_MAX; i++)
        if (g_tasks[i].info.state == TASK_FREE) {
            t = &g_tasks[i];
            t->info.state = TASK_BLOCKED;      // reserved; not yet runnable
            break;
        }

    // Nothing free. Take back the oldest FINISHED task before giving up.
    //
    // A task that has exited keeps its slot so its exit status can still be
    // read, and the only thing that ever released one was somebody running
    // `ps`. So a device doing background work simply ran out: twelve slots,
    // two per run of a diagnostic, and after four runs nothing could spawn
    // again — with the stacks held too, so it leaked memory on the way.
    //
    // Oldest first, by pid, so a status that was just set survives longest and
    // the reclaimed one is the least likely to still be wanted.
    if (!t) {
        Task *oldest = nullptr;
        for (uint32_t i = 0; i < TASK_MAX; i++) {
            Task *c = &g_tasks[i];
            if (c->info.state != TASK_DONE) continue;
            if (!oldest || c->info.pid < oldest->info.pid) oldest = c;
        }
        if (oldest) {
            oldest->stack = nullptr;
            oldest->info.state = TASK_BLOCKED;   // straight to reserved
            oldest->live = false;
            oldest->crit = 0;
            oldest->app_mem_set = false;
            oldest->arena = nullptr;
            // Taken out of the slot here, released below. Nothing that can wait
            // on another lock runs while this one is held.
            freeing    = oldest->stack_raw;
            recycled   = (int)(oldest - g_tasks);
            oldest->stack_raw = nullptr;
            t = oldest;
        }
    }
    lock_hw_exit();

    // OUTSIDE THE GUARD, for the reason the allocation below is.
    //
    // lock_hw_enter is a hardware spinlock held with interrupts masked, and it
    // is not recursive. free() takes the allocator's lock, and the recycle hook
    // reaches the sandbox pool, which has a lock of its own — so doing either
    // one inside meant a core could sit spinning on a lock whose holder needs
    // this one, or on this one while already holding it. The second is not a
    // race: it hangs every time the path is taken, with interrupts off, and the
    // watchdog reboots the board with no fault to report.
    //
    // Safe to do after the release because the slot is already reserved
    // (TASK_BLOCKED) — no other core can claim it in between.
    if (freeing)      free(freeing);
    if (recycled >= 0) task_slot_recycled(recycled);

    if (!t) return -1;

    // Room for the alignment on top of the stack itself. The hardware guard has
    // to sit on a TASK_STACK_ALIGN boundary and malloc only promises eight, so
    // the slack is asked for here and the usable stack starts at the first
    // boundary inside it. Rounding the other way would put the guard below the
    // block, in whatever the heap handed out previously.
    //
    // Done in uintptr_t rather than through the 32-bit region helpers: this
    // file also compiles for the host test, where a pointer does not fit in
    // thirty-two bits and truncating one produces an address that is not a
    // stack at all.
#if defined(ESP_PLATFORM)
    // On the ESP32 this block is not what the task runs on: task_esp32.cpp gives
    // every task a FreeRTOS stack in the chip's own RAM, and this one is only
    // bookkeeping (ESP32.md, step 4). From the PSRAM, then, where it costs the
    // scarce RAM nothing: in the chip's own RAM it was 8 KB of every task, and
    // an SSH login beside an HTTPS download left no room for the next task.
    void *raw = heap_caps_malloc(stack_bytes + TASK_STACK_ALIGN, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!raw) raw = malloc(stack_bytes + TASK_STACK_ALIGN);
#else
    void *raw = malloc(stack_bytes + TASK_STACK_ALIGN);
#endif
    if (!raw) { t->info.state = TASK_FREE; return -1; }
    uintptr_t aligned = ((uintptr_t)raw + (TASK_STACK_ALIGN - 1))
                        & ~(uintptr_t)(TASK_STACK_ALIGN - 1);
    void *stack = (void *)aligned;
    paint(stack, stack_bytes);

    // The pid under the lock too: two cores spawning at once could otherwise
    // read the same counter and hand out one pid twice, after which slot_of
    // finds the wrong task for one of them - its sandbox, its arena and all.
    lock_hw_enter();
    int pid = g_next_pid++;
    lock_hw_exit();
    memset(&t->info, 0, sizeof(t->info));
    t->info.pid        = pid;
    t->info.affinity   = affinity;
    t->info.stack_size = stack_bytes;
    snprintf(t->info.name, sizeof(t->info.name), "%s", name ? name : "task");
    snprintf(t->info.path, sizeof(t->info.path), "%s", path ? path : "-");

    t->stack     = stack;
    t->stack_raw = raw;
    t->fn        = fn;
    t->arg       = arg;
    t->app_mem_set = false;
    t->arena = nullptr;
    memset(&t->shell, 0, sizeof(t->shell));   // a reused slot must not inherit stdin
    // ...but it DOES inherit who it acts for, from the task starting it. A job
    // started from a remote login runs as that login's user, in its directory,
    // in its interrupt domain; one started from a task that follows the console
    // goes on following the console. Copied, never pointed at: the login can
    // end while the job runs on. The terminal is deliberately left behind.
    //
    // And whether it runs with sudo. What a sudo'd command or a service starts
    // (a package's worker, a `bg` job) acts with that sudo, as a process started
    // by root is root. A task that becomes a new login drops it (ident_attach).
    if (Task *parent = cur()) {
        if (parent->shell.own_user) {
            t->shell.own_user = true;
            memcpy(t->shell.user, parent->shell.user, sizeof(t->shell.user));
            memcpy(t->shell.cwd, parent->shell.cwd, sizeof(t->shell.cwd));
        }
        t->shell.intr_dom = parent->shell.intr_dom;
        t->shell.intr_detached = parent->shell.intr_detached;
        t->shell.elevated = parent->shell.elevated;
        memcpy(t->shell.app, parent->shell.app, sizeof(t->shell.app));   // a package's worker is that package
    }
    t->live  = false;        // slots are reused; the memset above only clears info
    t->crit  = 0;
    t->released = false;

    t->sp    = task_ctx_init((uint8_t *)stack + stack_bytes, task_trampoline);
#if defined(ESP_PLATFORM)
    // The ESP32's context is a FreeRTOS task with its own stack in the chip's
    // RAM (task_esp32.cpp), which can run out where the RP2's cannot fail at
    // all. Then the spawn fails, as when the block above could not be had.
    if (!t->sp) {
        t->stack = t->stack_raw = nullptr;
        free(raw);
        t->info.state = TASK_FREE;
        return -1;
    }
#endif

    if ((uint32_t)(t - g_tasks) + 1 > g_used) g_used = (uint32_t)(t - g_tasks) + 1;
    // READY last, and only once everything it needs is in place — the instant
    // this is set, the other core may pick it up and run it.
    t->ready_us = task_now_us();
    t->info.state = TASK_READY;
    return t->info.pid;
}

// The heart of it: park the current task and run the next runnable one.
//
// The selection has to be atomic ACROSS CORES. Without that, both cores can run
// pick() at the same instant, choose the same READY task, and start executing it
// on two cores at once — one task, one stack, two CPUs. Marking the chosen task
// RUNNING before releasing the guard is what prevents it, because pick only ever
// considers READY and SLEEPING.
//
// The guard is NOT held across the context switch. It cannot be: the switch
// leaves on one stack and returns on another, so the matching release would run
// in a different context from the acquire. Everything that needs protecting is
// done before then.
//
// That last paragraph is exactly why marking the NEXT task is not sufficient on
// its own. The task being parked is advertised inside the guard but its stack
// pointer is not written until the switch, after the release — so for a short
// window it is claimable by the other core while its saved sp is still the
// stale one from its previous park. `live` covers that window; see the comment
// on the field. Reasoning about `next` and forgetting `me` is the bug this
// scheduler shipped with.
static void reschedule(TaskState park_as) {
    // Nothing to schedule before task_init has run. This is reachable for real:
    // intr_check yields, and it is called from code that also runs during boot,
    // before the scheduler exists. Falling through would reach the "wait for
    // something runnable" spin below and hang the device with no clue why.
    if (!g_up) return;

    uint32_t core = task_this_core() % MAX_CORES;

    // Only CORE 0 feeds the watchdog.
    //
    // Core 1's idle loop yields continuously, so letting it feed meant a
    // deadlocked core 0 was masked by a perfectly healthy core 1 — the device
    // hung with the watchdog happily being petted, which is why the lockup never
    // self-recovered. A watchdog that any running thing can satisfy is not
    // watching the thing that matters.
    if (core == 0) task_watchdog_feed();

    // Progress, recorded where it survives a reset. This is what turns "the
    // watchdog fired" into "the watchdog fired while 'stress' was running and it
    // had already yielded 812 times".
    // Core 0 only. Core 1's idle loop yields thousands of times a second, so
    // counting both made the figure a measure of how long the device had been
    // on rather than of what the foreground was doing.
    if (core == 0) bb_note_yield(task_now_ms());

    // Record WHO is running on every pass, not only on a context switch.
    //
    // Recording it at the switch alone meant the shell was never recorded: pid 1
    // is usually the only runnable task, so reschedule takes an early return and
    // never switches to it. A hang at the login prompt therefore left the black
    // box empty — which is exactly what happened, and left a crash report with
    // nothing in it.
    if (core == 0) {
        const Task *now = cur();
        if (now) bb_note_task(now->info.pid, (uint8_t)core, now->info.name,
                              now->info.stack_used, now->info.stack_size);
    }

    lock_hw_enter();
    Task *me = cur();

    // Check the tripwire before anything else. A task that has overrun its stack
    // has already written over its neighbour; the only useful thing left is to
    // say which task it was, loudly, rather than let it keep running and put the
    // damage somewhere it will be blamed on something else.
    if (me && !guard_ok(me)) {
        lock_hw_exit();
        task_stack_overflow(me->info.name, me->info.stack_size);
    }

    // The adopted task (pid 1) has no painted stack, so it gets the equivalent
    // check against the linker's floor. Without this the shell — where every
    // command actually runs — was the one task in the system with no tripwire
    // at all, which is exactly where the overflow turned out to be.
    if (me && !me->stack && core == 0) {
        uint32_t left = task_main_stack_headroom();
        me->info.stack_used = me->info.stack_size > left ? me->info.stack_size - left : 0;
        if (left < 256) {
            lock_hw_exit();
            task_stack_overflow(me->info.name, me->info.stack_size);
        }
    }

    uint32_t now_us = task_now_us();
    if (me) {
        // How long it held the core this time (core/latency.h). Only the long
        // ones are written anywhere; the test is one subtraction.
        uint32_t slice = now_us - me->entered_us;
        if (slice > me->info.max_slice_us) me->info.max_slice_us = slice;
        if (slice >= LAT_MIN_US)
            lat_note(LAT_SLICE, (uint8_t)core, me->info.name, nullptr, bb_phase(), slice,
                     task_now_ms());
        if (park_as == TASK_READY) me->ready_us = now_us;
        me->info.cpu_ms += task_now_ms() - me->entered_ms;
        // A finished task already recorded its high-water mark in task_exit;
        // recomputing it here would overwrite the real figure.
        if (me->info.state != TASK_DONE) me->info.stack_used = high_water(me);
        if (me->info.state == TASK_RUNNING) me->info.state = park_as;
    }

    Task *next = pick(core, me ? me->info.pid : 0);

    // RUNNABLE, BUT NOT HERE ANY MORE. task_migrate_to sets a task's affinity
    // to the other core and yields until that core picks it up. With nothing
    // else runnable on this core, the branch below used to "carry on" with the
    // same task, on the core it had just been told to leave, and every one of
    // migrate_to's yields came straight back. So a task on core 1 could never
    // reach the radio on core 0 whenever core 1 was otherwise idle: after a
    // reboot that was every SSH session, and ping, curl and every other
    // network command in them failed with "Could not reach the wireless chip".
    //
    // The task has to come off this core so the other one can take it. Core 1
    // has a scheduler context to go back to, parked when it switched in, and
    // the task is left READY there (and, once the switch has stored its stack
    // pointer, not live) for core 0 to pick. Core 0 has no such context, so it
    // waits for something it may run instead, as a finished task does.
    if (!next && me && me->info.state == TASK_READY && !affinity_allows(me, core)) {
        if (g_sched_sp[core]) {
            void *back = g_sched_sp[core];
            g_sched_sp[core] = nullptr;
            g_current[core]  = -1;
            lock_hw_exit();
            unsigned irq = task_irq_save();
            task_ctx_switch(&me->sp, back, &me->live);
            arm_protection(me);              // resumed, on whichever core took it
            task_irq_restore(irq);
            return;
        }
        while (!next) {
            lock_hw_exit();
            if (core == 0) task_watchdog_feed();
            lock_hw_enter();
            next = pick(core, me->info.pid);
            // Allowed back here meanwhile: the branch below carries on with it.
            if (!next && affinity_allows(me, core)) break;
        }
    }

    // Nothing else to run. If this task is still runnable, just carry on —
    // switching to ourselves would be a pointless save/restore.
    if (!next) {
        // Still runnable, just nothing better to switch to: carry on.
        if (me && me->info.state == TASK_READY) {
            me->info.state = TASK_RUNNING;
            me->entered_ms = task_now_ms();
            me->entered_us = task_now_us();
            lock_hw_exit();
            return;
        }

        // ASLEEP and nothing else to run *at this instant*. Returning here would
        // set it back to RUNNING and continue immediately — sleep(200) would
        // return in microseconds, which is not sleeping. So the deadline has to
        // be waited out.
        //
        // The wait re-checks for work on every pass rather than spinning the
        // whole deadline out. "Nothing runnable" was only true when the loop was
        // entered: the other core finishes something, a service comes due, a
        // keystroke wakes the shell — and a sleeper that kept the core to itself
        // made all of those wait for a deadline that had nothing to do with
        // them. A 50 ms poll in the network task therefore cost the shell up to
        // 50 ms of latency for no reason, which is exactly the sort of thing
        // that reads as "the device feels sluggish while it is downloading".
        //
        // Waking early is not a correctness risk: this task is still SLEEPING
        // and still `live`, so nothing can pick it up, and it resumes here with
        // its deadline intact.
        if (me && me->info.state == TASK_SLEEPING) {
            uint32_t wake = me->wake_at_ms;
            while (true) {
                lock_hw_exit();
                if (core == 0) task_watchdog_feed();
                task_idle_wait_us(IDLE_WAIT_US, IDLE_SITE_SCHED);
                lock_hw_enter();

                if ((int32_t)(task_now_ms() - wake) >= 0) {
                    me->info.state = TASK_RUNNING;
                    me->entered_ms = task_now_ms();
                    me->entered_us = task_now_us();
                    lock_hw_exit();
                    return;
                }

                // Something became runnable while waiting: hand the core over
                // and let this task be woken by whoever runs next. Falls through
                // to the switch below with `next` chosen.
                next = pick(core, me->info.pid);
                if (next) break;
            }
        } else
        // A FINISHED task must never return from here.
        //
        // task_exit calls reschedule and relies on never coming back. Returning
        // unwinds into task_trampoline, which was entered by popping a synthetic
        // frame and therefore has no return address — it branches to zero and the
        // device locks up hard. That is the crash: a task finishing at a moment
        // when nothing else happened to be runnable, which is exactly what a test
        // spawning short-lived tasks does over and over.
        //
        // So a finished task either goes back to the core's own scheduler
        // context, or waits here until something becomes runnable. Either way it
        // does not return.
        if (me && me->info.state == TASK_DONE) {
            if (g_sched_sp[core]) {
                void *back = g_sched_sp[core];
                g_sched_sp[core] = nullptr;
                g_current[core]  = -1;
                lock_hw_exit();
                task_ctx_switch(&me->sp, back, &me->live);
                return;                      // not reached: this stack is finished
            }
            // No scheduler context on this core (core 0 never parks one). Wait
            // for a sleeper to come due or the other core to release something.
            // The guard is released between attempts so the other core can make
            // the progress being waited for.
            while (true) {
                lock_hw_exit();
                task_watchdog_feed();
                task_idle_wait_us(IDLE_WAIT_US, IDLE_SITE_SCHED);
                lock_hw_enter();
                next = pick(core, 0);
                if (next) break;
            }
            // Fall through with `next` chosen.
        } else {
            // Still runnable, just not now: release and let the caller come back.
            lock_hw_exit();
            return;
        }
    }

    if (!next) { lock_hw_exit(); return; }

    if (me && next == me) {
        me->info.state = TASK_RUNNING;
        me->entered_ms = task_now_ms();
        me->entered_us = task_now_us();
        lock_hw_exit();
        return;
    }

    {
        // How long it had been runnable. A sleeper became runnable at its
        // deadline (whole milliseconds), anything else when it was parked.
        uint32_t t_us = task_now_us(), waited = t_us - next->ready_us;
        if (next->info.state == TASK_SLEEPING) {
            int32_t late_ms = (int32_t)(task_now_ms() - next->wake_at_ms);
            uint32_t late = late_ms > 0 ? (uint32_t)late_ms * 1000u : 0;
            if (late < waited) waited = late;
        }
        if (waited > next->info.max_wait_us) next->info.max_wait_us = waited;
        if (waited >= LAT_MIN_US && next->info.pid != 1)
            lat_note(LAT_WAIT, (uint8_t)core, next->info.name, me ? me->info.name : "(idle)",
                     bb_phase(), waited, task_now_ms());
    }
    next->info.state    = TASK_RUNNING;   // claims it; no other core will pick it
    next->live          = true;           // ...and holds the claim past the unlock
    next->info.core     = (uint8_t)core;
    if (core == 0)
        bb_note_task(next->info.pid, (uint8_t)core, next->info.name,
                     next->info.stack_used, next->info.stack_size);
    next->info.switches++;
    next->entered_ms    = task_now_ms();
    next->entered_us    = task_now_us();
    g_current[core]     = next->info.pid;
    lock_hw_exit();

    // &me->live: cleared inside the switch, the instant after sp is stored.
    // The scheduler context (me == nullptr) has no task to advertise.
    //
    // Both calls return only when THIS context is resumed, which may be on the
    // other core and will certainly be after other tasks have reprogrammed the
    // protection hardware for themselves. So the guard is re-armed here, on the
    // far side of the switch, and not before it.
    // Interrupts off across the switch, and on again once this context has
    // armed its own protection.
    //
    // The window between the two is the whole reason. task_ctx_switch changes
    // the stack pointer to the incoming task's stack, but the protection unit
    // still holds the OUTGOING task's regions until arm_protection runs a few
    // instructions later. An interrupt arriving in between pushes its frame
    // onto memory the protection unit does not cover, and faults — MSTKERR, on
    // a stack with kilobytes free, at an address that is inside the region the
    // task was given. Which is exactly what it looked like: an overflow that
    // was not one.
    //
    // Symmetric rather than saved: every context masks before switching out and
    // unmasks after arming on the way back in, so the state carries across the
    // switch on its own. A brand-new task does the same in task_trampoline,
    // which is the one place execution arrives without having switched out
    // first.
    unsigned irq = task_irq_save();
    if (me) {
        task_ctx_switch(&me->sp, next->sp, &me->live);
        arm_protection(me);
    } else {
        task_ctx_switch(&g_sched_sp[core], next->sp, nullptr);
        arm_protection(nullptr);
    }
    task_irq_restore(irq);
}

void task_yield(void) { reschedule(TASK_READY); }

// Move a task to a different core.
//
// Setting the affinity is only half of it: a task already RUNNING somewhere is
// not moved by changing what it is allowed to do. The caller has to yield, and
// keep yielding, until the scheduler happens to place it where it asked — which
// works because a parked task is picked by whichever core finds it runnable,
// and the new affinity now excludes the wrong one.
//
// Safe only because `live` exists. Parking a task so another core can take it
// is precisely the operation that used to run one stack on two cores.
bool task_set_affinity(int pid, TaskAffinity aff) {
    lock_hw_enter();
    Task *t = slot_of(pid);
    if (t) t->info.affinity = aff;
    lock_hw_exit();
    return t != nullptr;
}

TaskAffinity task_affinity(int pid) {
    lock_hw_enter();
    Task *t = slot_of(pid);
    TaskAffinity a = t ? t->info.affinity : AFFINITY_ANY;
    lock_hw_exit();
    return a;
}

// Put THIS task on `core` and do not return until it is there.
//
// Bounded, because a caller that cannot be moved must not hang: on a
// single-core build, or if the target core is somehow never scheduling, this
// gives up and reports it rather than yielding for ever.
bool task_migrate_to(uint32_t core) {
    if (task_this_core() == core) return true;
    if (cores() <= 1) return core == 0;      // nowhere else to go

    Task *me = cur();
    if (!me) return false;
    task_set_affinity(me->info.pid, core == 0 ? AFFINITY_CORE0 : AFFINITY_CORE1);

    for (int i = 0; i < 200 && task_this_core() != core; i++) task_yield();
    return task_this_core() == core;
}

// Stack left below the caller's frame: on the task's own stack, or on a
// sandboxed package's (where its ABI calls run, with a reserve for exactly this
// kind of firmware work: apps.cpp FW_CALL_RESERVE). 0 on any other stack,
// which is the answer "do not start anything deep here" wants.
__attribute__((cold, noinline)) uint32_t task_stack_left(void) {
    Task *t = cur();
    uintptr_t sp = (uintptr_t)__builtin_frame_address(0);
    if (!t || !t->stack) return task_main_stack_headroom();
    uintptr_t lo = (uintptr_t)t->stack + TASK_GUARD_BYTES;
    uintptr_t hi = (uintptr_t)t->stack + t->info.stack_size;
    if (sp >= lo && sp <= hi) return (uint32_t)(sp - lo);
    // Inside a sandboxed package: the band its stack guard is armed at.
    void *base = nullptr;
    unsigned size = 0;
    if (sandbox_guard_stack((int)(t - g_tasks), &base, &size) && base) {
        lo = (uintptr_t)base;
        hi = (uintptr_t)base + size;
        if (sp >= lo && sp <= hi) return (uint32_t)(sp - lo);
    }
    return 0;
}

// --- "busy, do not interrupt" ------------------------------------------------
//
// Held against the TASK. Before the scheduler exists there is no task to hold
// it against, and boot does take locks, so those are counted separately rather
// than special-cased at every call site.
static uint32_t g_pre_init_crit;

void task_crit_enter(void) {
    Task *t = cur();
    if (t) t->crit++;
    else   g_pre_init_crit++;
}

void task_crit_leave(void) {
    Task *t = cur();
    if (t) { if (t->crit) t->crit--; }
    else if (g_pre_init_crit) g_pre_init_crit--;
}

bool task_crit_active(void) {
    Task *t = cur();
    return t ? t->crit != 0 : g_pre_init_crit != 0;
}

uint32_t task_crit_depth(void) {
    Task *t = cur();
    return t ? (uint32_t)t->crit : (uint32_t)g_pre_init_crit;
}

void task_alive(void) {
    if (!g_up) return;
    if (task_this_core() != 0) return;      // core 0 owns the watchdog

    // Rate-limited, because this is called from EVERY ABI entry point and a
    // package can reach several dozen of them per frame.
    //
    // The work below is not free — a 64-bit division for the millisecond
    // clock, a hardware watchdog write, a stall comparison and a stack probe —
    // and doing it sixty times a frame was the single largest cost in drawing a
    // screen. It made a full-screen app feel slower than the interpreted
    // version it replaced.
    //
    // Liveness does not need millisecond resolution. The stall threshold is
    // three seconds; reporting progress every 25 ms is two orders of magnitude
    // finer than anything that reads it, and turns the common case into one
    // comparison.
    static uint32_t last_us;
    uint32_t now_us = task_now_us();
    if (now_us - last_us < 25000u) return;
    last_us = now_us;

    // Progress, recorded BEFORE feeding. The stall detector measures time since
    // the last recorded progress, so without this a busy package would be
    // reported as unresponsive and asked to stop while it was working
    // perfectly — feeding the watchdog but never clearing the stall.
    bb_note_yield(task_now_ms());
    task_watchdog_feed();

    // The stack check the yield path would have done. Without this a package
    // that never yields could overrun its stack with nothing watching, which is
    // the one place an overflow does the most damage and is hardest to find.
    Task *me = cur();
    if (!me) return;
    if (!me->stack) {
        if (task_main_stack_headroom() < 256)
            task_stack_overflow(me->info.name, me->info.stack_size);
        return;
    }
    if (!guard_ok(me)) task_stack_overflow(me->info.name, me->info.stack_size);
    me->info.stack_used = high_water(me);   // so a crash report is not stale
}

void task_sleep_ms(uint32_t ms) {
    Task *me = cur();
    if (!me) return;
    me->wake_at_ms = task_now_ms() + ms;
    reschedule(TASK_SLEEPING);
}

// Set once the shell task starts. Zero before then, which is why every use is
// guarded rather than assuming a valid pid.
static int g_shell_pid;

bool task_kill(int pid) {
    Task *t = slot_of(pid);
    if (!t) return false;
    // Never the shell: ending it leaves a device nobody can type at. The pid is
    // looked up rather than assumed — it stopped being 1 the moment main became
    // the idle task and the shell was spawned into its own.
    if (t->info.pid == 1) return false;              // the idle task
    if (g_shell_pid && t->info.pid == g_shell_pid) return false;
    if (t->info.state == TASK_DONE) return false;
    // Cooperative: the task stops itself at its next yield point, where it is by
    // definition not holding a lock or part-way through a flash write. Tearing
    // it down here would corrupt whatever it was doing.
    if (!t->info.kill_requested) t->stop_at_ms = task_now_ms();
    t->info.kill_requested = true;
    if (t->info.state == TASK_SLEEPING) {        // wake it so it notices
        t->wake_at_ms = task_now_ms();
        t->ready_us = task_now_us();
        t->info.state = TASK_READY;
    }
    return true;
}

bool task_should_stop(void) {
    Task *t = cur();
    return t && t->info.kill_requested;
}

uint32_t task_stop_ignored_ms(void) {
    Task *t = cur();
    if (!t || !t->info.kill_requested) return 0;
    uint32_t d = task_now_ms() - t->stop_at_ms;
    return d ? d : 1;
}

void task_clear_stop(void) {
    Task *t = cur();
    if (t) t->info.kill_requested = false;
}

void task_mark_shell(void) { Task *t = cur(); if (t) g_shell_pid = t->info.pid; }
int  task_shell_pid(void)  { return g_shell_pid; }

void task_exit(int code) {
    Task *me = cur();
    if (!me) return;
    me->info.exit_code  = code;
    me->info.stack_used = high_water(me);
    me->info.state      = TASK_DONE;
    g_finished_pending  = true;          // task_release_finished gives it back
    // The stack is NOT freed here. This function is still RUNNING on it, and so
    // is the reschedule below, right up to the register save inside the context
    // switch. Freeing it here hands live memory back to the allocator while it
    // is in use — the next malloc from anywhere could take it, and the switch
    // would then save registers into someone else's buffer. task_reap frees it,
    // once nothing is executing on it any more.
    reschedule(TASK_DONE);
}

int task_self(void) {
    Task *t = cur();
    return t ? t->info.pid : -1;
}

void task_rearm_protection(void) { arm_protection(cur()); }

int task_slot_index(void) {
    Task *t = cur();
    return t ? (int)(t - g_tasks) : -1;
}

const TaskInfo *task_current(void) {
    Task *t = cur();
    return t ? &t->info : nullptr;
}

// --- introspection ----------------------------------------------------------

uint32_t task_count(void) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < TASK_MAX; i++) if (g_tasks[i].info.state != TASK_FREE) n++;
    return n;
}

const TaskInfo *task_at(uint32_t idx) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < TASK_MAX; i++) {
        if (g_tasks[i].info.state == TASK_FREE) continue;
        // Keep the live high-water mark fresh for whoever is listing, so `ps`
        // does not report a number frozen at the last context switch.
        if (g_tasks[i].info.state != TASK_DONE && !g_tasks[i].released)
            g_tasks[i].info.stack_used = high_water(&g_tasks[i]);
        if (n++ == idx) return &g_tasks[i].info;
    }
    return nullptr;
}

const TaskInfo *task_find(int pid) {
    Task *t = slot_of(pid);
    return t ? &t->info : nullptr;
}

// Give back what finished tasks hold, keeping their slots.
//
// A task that ends keeps its slot so its exit status can be read, and used to
// keep everything else with it until somebody reaped it or a spawn needed the
// slot: its stack and the package stack and heap the pool keeps per task. A
// background job that ran a package held 37 KB (of 319) that way after it had
// finished, for as long as nobody ran `kill` on it.
//
// Only a task that is off its stack (`live` cleared, which happens inside the
// context switch after its stack pointer is saved) is touched. The slot is
// marked reserved while the recycle hook runs, so a spawn on the other core
// cannot take it and then have the hook clear the new task's state; then it is
// DONE again, with released set so this is done once. task_reap and a spawn's
// reclaim later find nothing to free and run the hook again, which every hook
// takes as a no-op. Returns how many were released.
int task_release_finished(void) {
    if (!g_finished_pending) return 0;
    g_finished_pending = false;          // a task finishing during this sets it again
    int n = 0;
    for (uint32_t i = 0; i < TASK_MAX; i++) {
        Task *t = &g_tasks[i];
        lock_hw_enter();
        if (t->info.state != TASK_DONE || t->released) { lock_hw_exit(); continue; }
        if (t->live) {
            // Still switching away on the other core: next time.
            g_finished_pending = true;
            lock_hw_exit();
            continue;
        }
        void *freeing = t->stack_raw;
        t->stack = t->stack_raw = nullptr;
        t->app_mem_set = false;
        t->arena = nullptr;
        t->released = true;
        t->info.state = TASK_BLOCKED;    // reserved while the hook runs
        lock_hw_exit();

        if (freeing) free(freeing);
        task_slot_recycled((int)i);

        lock_hw_enter();
        t->info.state = TASK_DONE;
        lock_hw_exit();
        n++;
    }
    return n;
}

bool task_reap(int pid) {
    // Claimed under the hardware lock, the same way task_spawn reclaims a
    // finished slot. Without it, `kill` reaping a finished task on one core and
    // a spawn on the other taking the same slot as "the oldest finished" both
    // saw TASK_DONE: the stack was freed twice, the recycle hook ran twice, and
    // this then marked FREE a slot the spawn had just reserved and was filling.
    lock_hw_enter();
    Task *t = slot_of(pid);
    if (!t || t->info.state != TASK_DONE) { lock_hw_exit(); return false; }
    // stack_raw, not stack: the latter is a few bytes further in, and handing
    // the heap a pointer it never issued corrupts it silently.
    void *freeing = t->stack_raw;
    t->stack = t->stack_raw = nullptr;
    t->app_mem_set = false;
    t->arena = nullptr;
    t->info.state = TASK_BLOCKED;        // reserved: nobody else can take it now
    lock_hw_exit();

    // Outside the guard, for the reason task_spawn gives: free and the recycle
    // hook take locks of their own, and this one is not recursive.
    if (freeing) free(freeing);
    task_slot_recycled((int)(t - g_tasks));
    t->info.state = TASK_FREE;
    return true;
}

// --- package memory ---------------------------------------------------------

// The regions of the package the CALLING task is inside, or null when it is not
// inside one.
//
// Null for the shell, for a driver, for any OS task — and also for a package
// running privileged on ARMv6-M, where there is no sandbox to check against and
// the package could reach the memory directly anyway. In both cases the pointer
// check has nothing to enforce and says so by returning null.
const TaskAppMem *task_app_mem_current(void) {
    Task *t = cur();
    if (!t || !t->app_mem_set) return nullptr;
    // A package with no stack region of its own is one running privileged. The
    // loader leaves those two zero for exactly that case.
    if (!t->app_mem.stack_size) return nullptr;
    return &t->app_mem;
}

bool task_in_package(void) {
    Task *t = cur();
    return t && t->app_mem_set && t->app_mem.text != nullptr;
}

void task_app_mem_set(const TaskAppMem *mem) {
    Task *t = cur();
    if (!t || !mem) return;
    t->app_mem     = *mem;
    t->app_mem_set = true;
    task_app_mem_apply(&t->app_mem);
}

int task_app_mem_holder(const void *text) {
    if (!text) return -1;
    Task *me = cur();
    for (uint32_t i = 0; i < TASK_MAX; i++) {
        Task *t = &g_tasks[i];
        if (t == me) continue;
        if (t->info.state == TASK_FREE || t->info.state == TASK_DONE) continue;
        if (t->app_mem_set && t->app_mem.text == text) return t->info.pid;
    }
    return -1;
}

bool task_app_mem_get(TaskAppMem *out) {
    Task *t = cur();
    if (!t || !t->app_mem_set) return false;
    if (out) *out = t->app_mem;
    return true;
}

void task_detach_console_leftovers(void) {
    Task *me = cur();
    lock_hw_enter();
    for (uint32_t i = 0; i < TASK_MAX; i++) {
        Task *t = &g_tasks[i];
        if (t == me || t->shell.intr_dom != 0 || t->shell.term) continue;
        if (t->info.state == TASK_FREE || t->info.state == TASK_DONE) continue;
        t->shell.intr_detached = true;
    }
    lock_hw_exit();
}

TaskShell *task_shell(void) {
    static TaskShell boot;
    Task *t = cur();
    return t ? &t->shell : &boot;
}

extern "C" const char *task_current_app(void) {
    Task *t = cur();
    return t && t->shell.app[0] ? t->shell.app : nullptr;
}

void task_set_app(const char *name) {
    TaskShell *s = task_shell();
    snprintf(s->app, sizeof(s->app), "%s", name ? name : "");
}

bool task_identity(int pid, bool *own, char *user, uint32_t cap) {
    for (uint32_t i = 0; i < TASK_MAX; i++) {
        const Task *t = &g_tasks[i];
        if (t->info.state == TASK_FREE || t->info.pid != pid) continue;
        bool o = t->shell.own_user;
        if (own) *own = o;
        if (user && cap) snprintf(user, cap, "%s", o ? t->shell.user : "");
        return true;
    }
    return false;
}

Arena *task_arena(void) {
    Task *t = cur();
    return t ? t->arena : nullptr;
}

void task_arena_set(Arena *a) {
    Task *t = cur();
    if (t) t->arena = a;
}

void task_app_mem_clear(void) {
    Task *t = cur();
    // The hardware is cleared whether or not a task was found. Leaving regions
    // programmed after the package they describe has been freed is the failure
    // this is here to prevent, and "there was no current task" is not a reason
    // to leave them in place.
    task_app_mem_apply(nullptr);
    if (!t) return;
    t->app_mem_set = false;
}

void task_latency_reset(void) {
    lock_hw_enter();
    for (uint32_t i = 0; i < TASK_MAX; i++) {
        g_tasks[i].info.max_slice_us = 0;
        g_tasks[i].info.max_wait_us = 0;
    }
    lock_hw_exit();
    lat_reset();
}

uint32_t task_slice_us(void) {
    if (!g_up) return 0;
    Task *t = cur();
    return t ? task_now_us() - t->entered_us : 0;
}
