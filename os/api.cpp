// The exported symbol table — the OS side of the app ABI.
//
// A flat array with a linear scan: lookup happens a handful of times per app at
// load time, so a sorted table and a binary search would trade flash for a
// saving nobody can measure. Every entry is a permanent commitment; adding one
// is a MINOR bump, changing one is MAJOR.
//
// THE ESP32 BUILDS THIS FILE TOO, WITHOUT THE RP2'S PERIPHERALS. No package can
// load there yet (no Xtensa loader, ESP32.md), so the symbol table and the
// calls only a package makes to RP2 hardware (GPIO edges, ADC, I2C, PWM, UART,
// SPI, PIO, sleep) are fenced out with `!defined(ESP_PLATFORM)`. What is left
// is what the WebAssembly runtime built into that firmware calls (os/apps/wasm):
// the same file, registry, console and permission code as on a Pico, one copy.
// The plain GPIO calls are os/esp32/api_gpio_esp32.cpp's there. The fences
// leave a Pico build's code exactly as it was.

#include "api.h"
#include <stddef.h>
#include "clockuse.h"
#include "rpc_app.h"
#include "pkgslot.h"   // pkgslot_crc32, for the ABI-table identity a slot records
#include "kernel.h"
#include "command.h"
#include "sysapps.h"
#include "task.h"
#include "ptrcheck.h"
#include "storage.h"
#include "logring.h"
#include "blackbox.h"
#include "interrupt.h"
#include "out.h"        // out_capture_* for fw_shell_run
#include "registry.h"   // fw_reg_*
#include "persist.h"    // fw_reg_save
#include "perms.h"      // who may write which setting
#include "ident.h"      // ...as the session that ran the package
#if defined(RPC_HAS_SD) && RPC_HAS_SD
#include "sdcard.h"     // the "/sd" root fw_storage_roots offers
#endif

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include "pico/stdlib.h"
#if !defined(ESP_PLATFORM)
#include "hardware/adc.h"
#include "hardware/i2c.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/pio.h"
#include "hardware/spi.h"
#include "hardware/pwm.h"
#include "hardware/uart.h"
#endif  // !ESP_PLATFORM
#include "pico/rand.h"
#include "pico/unique_id.h"
#if defined(RPC_HAS_WIFI) && RPC_HAS_WIFI
#include "pico/cyw43_arch.h"    // WL_GPIO2 is the only route to VBUS sense here
#endif
#include "pico/aon_timer.h"
#include "fsguard.h"
#include "sha256.h"
#include "framebuf.h"
#include "arena.h"
#include "iostat.h"     // fw_storage_io
#include "i2clock.h"
#include <time.h>
#include "hardware/clocks.h"

// The app currently being run, so a command it registers can be tagged with an
// owner and swept when the app unloads. Set by the shell around app_main. Same
// pattern as the fault handler's task_current_app().
extern "C" void api_set_current_app(void *owner) { task_shell()->app_owner = owner; }

// --- implementations -------------------------------------------------------

// Every one of these calls task_alive first.
//
// A package doing real work calls into the ABI constantly — printing, timing,
// allocating, touching files — so this is the liveness signal, and it costs the
// package nothing to provide. Without it, code that legitimately runs for a
// while without yielding is indistinguishable from a hang, and gets rebooted for
// doing its job.
// --- checking what a package points at --------------------------------------
//
// A sandboxed package cannot touch the OS's memory. It can ASK the OS to, and
// until these existed the OS did as it was told: every pointer argument below
// was a way to read or write anything on the machine from inside the sandbox,
// because the firmware dereferences them while privileged and the protection
// unit does not apply to privileged code.
//
// So each of them is checked against the five regions the package was actually
// given. Failing the check refuses the call rather than terminating the
// package: the read or write does not happen, which is the whole requirement,
// and a package that gets a failure back can report it. Killing the task from
// inside a supervisor call would be a larger and more delicate thing to get
// right for no extra safety.
//
// The refusals are counted and `mpu` prints the total. One is a bug in a
// package. A stream of them is a package doing it deliberately.
#define PKG_MEM() task_app_mem_current()

static inline bool ok_r(const void *p, uint32_t n) {
    if (ptr_ok(PKG_MEM(), p, n, PTR_READ)) return true;
    ptr_note_refusal();
    return false;
}
static inline bool ok_w(void *p, uint32_t n) {
    if (ptr_ok(PKG_MEM(), p, n, PTR_WRITE)) return true;
    ptr_note_refusal();
    return false;
}
static inline bool ok_s(const char *s) {
    if (ptr_str_ok(PKG_MEM(), s, nullptr)) return true;
    ptr_note_refusal();
    return false;
}

extern "C" int fw_printf(const char *fmt, ...) {
    // Reaching here at all proves the call from package code into the firmware
    // works — the veneer, the relocation and the symbol lookup. If a crash
    // report stops at "calling package 'x'" and never shows this, the fault is
    // in getting here, not in anything the package does.
    bb_note_phase("entered fw_printf");
    task_alive();
    // The format string only. What a %s in it points at cannot be checked from
    // here — the arguments are already on the stack in a form this cannot walk
    // without parsing the format itself, which is a second implementation of
    // printf and a second thing to get wrong. Noted in UNPRIV-DESIGN.md as the
    // one pointer the ABI still follows unchecked.
    if (!ok_s(fmt)) return -1;
    va_list ap; va_start(ap, fmt);
    // INTO THE CAPTURE when there is one. This went straight to vprintf, past
    // the output layer, so a package command's output could not be piped or
    // redirected (`greet | wc` counted nothing), and fw_shell_run and link's
    // EXEC got none of it: `novad1 shot` run through link came back empty while
    // the picture went to the console. On the console it is unchanged, so a
    // full-screen package draws exactly as fast as before.
    if (!out_capturing()) {
        int n = vprintf(fmt, ap);
        va_end(ap);
        return n;
    }
    va_list ap2;
    va_copy(ap2, ap);
    char small[256];
    int n = vsnprintf(small, sizeof(small), fmt, ap);
    va_end(ap);
    if (n >= 0 && (size_t)n < sizeof(small)) {
        out_write(small, (uint32_t)n);
    } else if (n >= 0) {
        char *big = (char *)malloc((size_t)n + 1);
        if (big) {
            vsnprintf(big, (size_t)n + 1, fmt, ap2);
            out_write(big, (uint32_t)n);
            free(big);
        } else {
            out_write(small, sizeof(small) - 1);   // the first part, rather than nothing
        }
    }
    va_end(ap2);
    return n;
}
extern "C" uint32_t fw_millis(void) { bb_note_phase("entered fw_millis"); task_alive(); return (uint32_t)(time_us_64() / 1000u); }
// A SANDBOXED package cannot be handed OS heap: it has no way to reach it, and
// the first write would fault. It gets its arena instead — one block, because
// there is one protection region to describe it with. A privileged package
// carries on using the ordinary heap, which is what every package did before
// sandboxing existed.
void apps_note_package_alloc(void);     // shell/apps.cpp
bool apps_make_room_step(void);         // shell/apps.cpp

extern "C" void *fw_malloc(size_t n) {
    bb_note_phase("entered fw_malloc");
    task_alive();
    Arena *a = task_arena();
    if (a) {
        void *p = arena_alloc(a, (uint32_t)n);
        // Say so. A sandboxed package allocates from a block of its own, and
        // running that block out looks exactly like the OS being out of memory
        // — except `meminfo` will cheerfully report hundreds of kilobytes free.
        // Only when the request was plausible. A package deliberately asking
        // for 112 MB to check that failure is handled cleanly — which `stress`
        // does — is not a device running out of memory, and reporting it as one
        // trains people to ignore the message that matters. Nor is asking for
        // nothing: `malloc(0)` returning null is an answer, not a shortage, and
        // "ran out of its own heap asking for 0 bytes" said the opposite.
        if (!p && n && n <= arena_size(a))
            klog(LOG_WARN, "a package ran out of its own heap asking for %u bytes",
                 (unsigned)n);
        return p;
    }
    if (task_shell()->demand_load) apps_note_package_alloc();   // see there (apps.cpp)
    void *p = malloc(n);
    // A package's own call that could not get memory: make room as the OS's own
    // allocations that matter do (apps.h), then try again: idle packages, then
    // Swap.Auto's page-out (which declines on a package's 3 KB stack, so here it
    // mostly discards caches). Not while a lock is held (core/autoswap.h), and
    // not for a request no heap of this size could ever meet.
    for (int k = 0; !p && n && n < heap_total() && k < 16 && !task_crit_active() && apps_make_room_step(); k++)
        p = malloc(n);
    return p;
}
extern "C" void fw_free(void *p) {
    task_alive();
    Arena *a = task_arena();
    if (a) { arena_free(a, p); return; }
    free(p);
}

extern "C" void fw_log(int level, const char *msg) {
    if (!ok_s(msg)) return;
    LogLevel l = (level == 2) ? LOG_ERROR : (level == 1) ? LOG_WARN : LOG_INFO;
    klog(l, "%s", msg ? msg : "");
}

extern "C" int rpc_register_command(const char *name, const char *help,
                                    RpcCommandFn fn) {
    Command c{name, help ? help : "", (CommandFn)fn, task_shell()->app_owner};
    // A package says nothing about who may run its command. A system command
    // (core/sysapps.h) keeps the level it had built in, whoever registers it:
    // the firmware's table says so by name, and only ever asks for more.
    if (const SysCmd *s = name && ok_s(name) ? sysapps_cmd(name) : nullptr) {
        // And the name is its package's. htop registers `top` as another name for
        // itself, which the built-in top always refused by being there first; with
        // top a package that is not loaded, htop would take it, and typing top
        // opened a full screen (or, through rpc exec, waited on one for ever).
        const char *app = task_current_app();
        if (app && strcmp(app, s->pkg) != 0) return 0;
        c.level = (CmdLevel)s->level;
        c.forms = s->forms;
    }
    return cmd_register(&c) ? 1 : 0;
}

// --- API 1.3: tasks, files, memory ------------------------------------------
//
// Without these a package can print and allocate and nothing else, which is not
// enough to be a program. They are the smallest set that lets one run work in
// the background, keep state on disk, and see what memory it is using — added
// as a MINOR bump, so every existing package still loads.

extern "C" int apps_spawn_in_sandbox(const char *name, int (*fn)(int), void *arg,
                                     uint32_t stack);

extern "C" int fw_task_spawn(const char *name, TaskFn fn, void *arg, uint32_t stack) {
    if (!ok_s(name)) return -1;
    // A null entry point returned a live pid, and the task it made branched to
    // address zero as soon as the scheduler reached it — a fault in a task the
    // package spawned, blamed on the package, from a call that said it worked.
    // task_spawn refuses this; apps_spawn_in_sandbox is reached first and did
    // not. Found by havoc.
    if (!fn) return -1;

    // Inside a sandboxed package, the new task goes into the SAME sandbox.
    //
    // Without this a package escaped simply by asking for a second thread:
    // task_spawn starts every task with no regions registered, so the new one
    // ran privileged and every pointer it passed went unchecked. The sandbox
    // has to be a property of the package, not of whichever call entered it.
    int pid = apps_spawn_in_sandbox(name, (int (*)(int))fn, arg, stack);
    if (pid >= 0) return pid;
    // Not inside a package, or no slot left. The first is the shell and the OS
    // spawning their own tasks, which is ordinary; the second is a refusal, and
    // task_spawn below will not paper over it because the caller is then not a
    // package either.
    if (task_app_mem_current()) return -1;

    // A package's task is AFFINITY_ANY, so it uses the second core when there is
    // one and the first when there is not. A package should never have to know.
    return task_spawn(name, "(package)", fn, arg,
                      stack ? stack : TASK_STACK_DEF, AFFINITY_ANY);
}
extern "C" void fw_task_yield(void)            { task_yield(); }
extern "C" void fw_task_sleep_ms(uint32_t ms)  { task_sleep_ms(ms); }
extern "C" int  fw_task_self(void)             { return task_self(); }
// CTRL+C, not just the stop flag.
//
// This returned task_should_stop() alone, which is only set when something
// calls task_kill. Ctrl+C is folded in by intr_check, and a package cannot
// call that — so no package loop has ever been able to see Ctrl+C. httpd ran
// until the connection died, havoc's spin could not be interrupted, and the
// header's promise that "any loop that runs for a while must check it" was
// true of the wrong thing.
//
// intr_check yields as well, which is the other half of what a long loop in a
// package should be doing at the point it asks.
extern "C" int  fw_task_should_stop(void)      { return intr_check() ? 1 : 0; }

// How long a line read may hold the console without its loop running before the
// claim is treated as abandoned. Renewed every pass below, so a read waiting on
// a slow typist never trips it — only one whose task has STOPPED EXECUTING does,
// which is exactly the claim that must not outlive its owner. The slot hook in
// task_slot_recycled catches a task that ends; this catches the case it cannot
// see, a contained fault that takes the call back but leaves the task alive.
#define LINE_READ_IDLE_MS 4000

// Read one line from the console.
//
// A package could not ask a question before this: it could only hold the whole
// TUI, which is why backup's confirmation became a -y flag. The reason it took
// this long is that the console is one stream with two readers — intr_check
// polls it for Ctrl+C on behalf of every long-running task — and a second
// reader taking bytes out from under the first is exactly what silently
// corrupted large `put` transfers. So this claims the stream for the duration
// and gives it back, rather than reading behind anyone's back.
extern "C" int fw_line_read(char *buf, int cap) {
    task_alive();
    if (!ok_w(buf, (uint32_t)cap) || cap < 1) return -1;

    // A package run from a remote login reads that login's terminal, which
    // has one reader already (this task), so there is nothing to claim. It
    // used to read the CONSOLE: the question appeared remotely and the answer
    // was taken from whoever was typing at the serial port.
    if (const TaskTerm *t = task_shell()->term) {
        int n = 0;
        for (;;) {
            if (task_should_stop()) return -1;
            if (intr_pending()) { intr_clear(); return -1; }
            int c = t->getkey ? t->getkey(t->ctx) : -1;
            if (c < 0) { task_sleep_ms(5); continue; }
            if (c == 0x03) return -1;
            if (c == '\r' || c == '\n') break;
            if (c == 8 || c == 0x7f) { if (n) n--; continue; }
            if (n < cap - 1) buf[n++] = (char)c;
        }
        buf[n] = 0;
        return n;
    }

    // The stash is deliberately NOT drained. Those bytes were pulled off the
    // wire before this call and belong to the shell's own line editor at its
    // next prompt; taking them here is the put corruption in reverse.
    InputClaimFor console(LINE_READ_IDLE_MS);
    if (!console.ok) return -1;                     // someone else holds it

    int n = 0;
    for (;;) {
        intr_input_renew(LINE_READ_IDLE_MS);        // still alive, still reading
        if (task_should_stop()) return -1;          // this task is being killed
        // Ctrl+C CLEARS as it cancels: leaving it pending makes every later
        // call return -1 for ever, so one interrupted question would break
        // asking anything again.
        if (intr_pending()) { intr_clear(); return -1; }
        int c = getchar_timeout_us(1000);
        if (c == PICO_ERROR_TIMEOUT) { task_yield(); continue; }
        if (c == 0x03) { intr_clear(); return -1; }
        if (c == '\r' || c == '\n') break;
        if (c == 8 || c == 0x7f) { if (n) n--; continue; }
        if (n < cap - 1) buf[n++] = (char)c;
    }
    buf[n] = 0;
    return n;
}
// The same rule `kill` applies (ident_may_stop): an admin may stop anything,
// anyone else only what is theirs. Before 1.29 a package run by a guest could
// stop the shell or the network task.
// -1 for a task nothing may stop (the idle task, the shell, one already
// finished): htop used to report those as "not yours", which sent an admin
// looking for a permission they already had.
extern "C" int  fw_task_kill(int pid) {
    const TaskInfo *t = task_find(pid);
    if (!t) return 0;
    if (pid == 1 || pid == task_shell_pid() || t->state == TASK_DONE) return -1;
    if (!ident_may_stop(pid)) return 0;
    return task_kill(pid) ? 1 : 0;
}

extern "C" int fw_task_list(FwTaskInfo *out, int max) {
    if (max <= 0 || !ok_w(out, (unsigned)max * sizeof(FwTaskInfo))) return 0;
    task_alive();
    int n = 0;
    for (uint32_t i = 0; i < task_count() && n < max; i++) {
        const TaskInfo *t = task_at(i);
        if (!t || t->state == TASK_FREE) continue;
        FwTaskInfo &o = out[n++];
        memset(&o, 0, sizeof(o));
        o.pid = t->pid;
        snprintf(o.name, sizeof(o.name), "%s", t->name);
        snprintf(o.path, sizeof(o.path), "%s", t->path);
        o.state = t->state == TASK_RUNNING ? 'R' : t->state == TASK_READY ? 'r'
                : t->state == TASK_SLEEPING ? 'S' : t->state == TASK_BLOCKED ? 'B' : 'D';
        o.core = t->core;
        o.affinity = (unsigned char)t->affinity;
        o.stack_size = t->stack_size;
        o.stack_used = t->stack_used;
        o.heap_bytes = t->heap_bytes;
        o.cpu_ms = t->cpu_ms;
        o.switches = t->switches;
    }
    return n;
}
extern "C" uint32_t fw_cores(void)             { return task_core_count(); }

// FILE ACCESS IS CHECKED AGAINST THE SESSION. A package runs with the rights of
// whoever is logged in, so the shell's protected files (shell/fsguard.h) are as
// closed to a package run by a guest as they are to `cat`. An admin, and the
// system itself, are unaffected. A refusal is a plain failure return: the calls
// have no way to say why, and a package that probes is told no.
extern "C" int fw_file_write(const char *path, const void *data, uint32_t len) {
    if (!ok_s(path) || !ok_r(data, len)) return 0;
    if (!fs_may_change(path)) return 0;
    task_alive();
    return storage_write_file(path, (const uint8_t *)data, len) ? 1 : 0;
}
extern "C" uint32_t fw_file_read(const char *path, void *buf, uint32_t cap) {
    task_alive();
    if (!ok_s(path) || !ok_w(buf, cap)) return 0;
    if (!fs_may_read(path)) return 0;
    return storage_read_file(path, (uint8_t *)buf, cap);
}
extern "C" int fw_file_remove(const char *path) {
    task_alive();
    if (!ok_s(path)) return 0;
    if (!fs_may_change(path)) return 0;
    return storage_remove(path) ? 1 : 0;
}
extern "C" int fw_file_exists(const char *path) {
    if (!ok_s(path)) return 0;
    return storage_stat(path, nullptr, nullptr) ? 1 : 0;
}

extern "C" int fw_mkdir(const char *path) {
    task_alive();
    if (!ok_s(path)) return 0;
    // Asked like every other call that changes the filesystem. It was the one
    // that did not, so a package could make directories in /os and /etc.
    if (!fs_may_change(path)) return 0;
    return storage_mkdir(path) ? 1 : 0;
}

// --- streamed file operations (API 1.23) ------------------------------------
//
// Doors onto three things storage already did for the shell. Each streams in
// the firmware, so none of them holds a whole file in RAM — which is the whole
// point: fw_file_write plus fw_file_read could only copy a file by landing it
// in one buffer, and a file larger than a single allocation was refused rather
// than copied. See rpc_app.h for the return convention and the copy caveat.
//
// The copy and rename take TWO paths, and BOTH are checked before either is
// used. A package that could get one of the two followed unchecked would be
// handing the firmware a pointer into memory it does not own, which is the one
// thing this boundary exists to stop.
extern "C" int fw_file_append(const char *path, const void *data, uint32_t len) {
    if (!ok_s(path) || !ok_r(data, len)) return 0;
    if (!fs_may_change(path)) return 0;
    task_alive();
    return storage_append_file(path, (const uint8_t *)data, len) ? 1 : 0;
}
extern "C" int fw_file_copy(const char *from, const char *to) {
    if (!ok_s(from) || !ok_s(to)) return 0;
    if (!fs_may_read(from) || !fs_may_change(to)) return 0;       // copying out is reading
    task_alive();
    return storage_copy(from, to) ? 1 : 0;
}
extern "C" int fw_file_rename(const char *from, const char *to) {
    if (!ok_s(from) || !ok_s(to)) return 0;
    if (!fs_may_change(from) || !fs_may_change(to)) return 0;
    task_alive();
    return storage_rename(from, to) ? 1 : 0;
}

// --- the registry (API 1.19) ------------------------------------------------
//
// A package's configuration, in the same store the OS keeps its own in, so
// `reg` shows it and a factory reset clears it. Phylax D1 alone carries about
// sixty keys — pins, radio settings, the home layout, lock state — and until
// now the only route was fw_shell_run("reg get ..."), which means a package
// parses text to read its own settings and inherits whatever privileges the
// session happened to have.
//
// fw_reg_get RETURNS THE VALUE BY COPY rather than handing back the pointer
// reg_get gives. That pointer is into the firmware's own table, which a
// sandboxed package cannot read at all — it would be a valid address that
// faults on dereference, which is the worst kind. Copying costs a buffer the
// caller already has.
//
// Writes are not saved to flash automatically. A settings screen changing six
// values in a row should cost one flash write, not six, so persistence is the
// package's explicit call — the same shape reg_set/persist_save_registry has
// inside the firmware.
extern "C" int fw_reg_get(const char *key, char *out, uint32_t cap) {
    task_alive();
    if (!ok_s(key) || !ok_w(out, cap) || cap == 0) return 0;
    // Copied under the registry lock: a package reads settings from its own
    // task, often on the other core, while the shell or a logout changes them.
    return reg_get_copy(key, out, cap) ? 1 : 0;
}

extern "C" int fw_reg_set(const char *key, const char *value) {
    task_alive();
    if (!ok_s(key) || !ok_s(value)) return 0;
    // As the session that ran the package — the same rule as the file calls.
    // Without it a package anybody could `run` was a way to set the device to
    // boot straight into root's shell, turn SSH on, or plant an alias in the
    // admin's prompt (core/perms.h).
    if (!perms_reg_write_ok(key, ident_restricted(), ident_remote(), task_shell()->elevated))
        return 0;
    return reg_set(key, value) ? 1 : 0;
}

extern "C" int32_t fw_reg_get_int(const char *key, int32_t def) {
    task_alive();
    if (!ok_s(key)) return def;
    return reg_get_int(key, def);
}

extern "C" int fw_reg_has(const char *key) {
    task_alive();
    if (!ok_s(key)) return 0;
    return reg_has(key) ? 1 : 0;
}

extern "C" void fw_reg_save(void) {
    task_alive();
    // Written behind, like the shell's own saves (core/persist.h): a package
    // saving its settings on exit no longer holds its caller for the flash write,
    // and one that saves an unchanged value writes nothing at all.
    persist_save_soon();
}

// Which board this is — "pico2_w", "pico_w", "pico2", "pico" (API 1.19).
//
// A package is one binary for every board, so it cannot know this at build time,
// and the things that differ are exactly the things a package cares about: which
// GPIO the radio has taken, how many pins exist, whether there is a radio at
// all. Phylax D1 picks its pin map from this.
//
// The board's own name, not a guess from the pin count — an RP2350A and an
// RP2040 both report 30 GPIO and are not interchangeable.
extern "C" int fw_board(char *out, unsigned cap) {
    task_alive();
    if (!ok_w(out, cap) || cap == 0) return 0;
    unsigned n = (unsigned)strlen(PICO_BOARD);
    if (n >= cap) n = cap - 1;
    memcpy(out, PICO_BOARD, n);
    out[n] = 0;
    return 1;
}

// How busy the machine is, 0-100, sampled since anything last asked.
//
// For a status bar: the Phylax D1 wants a number next to the clock, the way a
// desktop shows one. Per CORE, so two cores each fully busy is 100 rather than
// 200 — the figure people read is "how much of this machine is in use".
extern "C" uint32_t fw_cpu_percent(void) { task_alive(); return task_cpu_percent(); }

// The signal strength of the network this device is ON, in dBm, or 0 when there
// is no reading. A scan says what can be HEARD; this is what is carrying
// traffic, which is the one worth putting on a screen.
bool net_signal(int *rssi_out);

extern "C" int fw_net_rssi(void) {
    task_alive();
    int r = 0;
    return net_signal(&r) ? r : 0;
}

// --- running a shell command ------------------------------------------------
//
// The Phylax D1 has a shell app: a screen with a prompt on it, where a command is
// typed on hardware buttons and its output drawn on an OLED. That needs the
// command RUN and its output CAPTURED, not a second terminal — there is one
// serial console and only one thing can own it.
//
// So this is the whole of what such an app needs, and it reuses what `.rps`
// already does for `capture`: the shell's own line runner, with the output
// diverted into a buffer. Pipes, chaining and redirection all work, because it
// is the same runner that handles a typed line.
//
// PRIVILEGE IS THE SESSION'S, not the package's. The command runs exactly as if
// the logged-in user had typed it — an admin session can do admin things and a
// guest session cannot. A package cannot use this to become root, because the
// commands that matter ask users_is_admin about the session and know nothing
// about who called them.
//
// Returns the command's exit status, or -1 if the arguments were refused.
int  shell_run_line_now(char *line);

extern "C" int fw_shell_run(const char *line, char *out, uint32_t cap) {
    if (!ok_s(line)) return -1;
    if (out && cap && !ok_w(out, cap)) return -1;
    task_alive();

    // The runner splits its buffer in place, so it cannot be handed the
    // package's string directly — that memory belongs to the package and the
    // pointer check above proved only that it is READABLE.
    char work[RPC_SHELL_LINE_MAX];
    unsigned n = 0;
    while (n + 1 < sizeof(work) && line[n]) { work[n] = line[n]; n++; }
    if (line[n]) return -1;               // too long to run, rather than truncated
    work[n] = 0;

    // NO PASSWORD PROMPT INSIDE A PACKAGE'S LINE. The package owns the screen
    // and the keys while it runs (a GUI on its own display, perhaps), so a
    // prompt on the console would hang it waiting for an answer nobody sees.
    // A `sudo` in the line uses the session's grace, or is refused saying to
    // run `sudo -v` first; a package run with sudo runs its lines with sudo.
    TaskShell *ts = task_shell();
    ts->noprompt++;
    int rc;
    if (!out || !cap) {
        rc = shell_run_line_now(work);
    } else {
        // Everything a person would have seen, tagged lines included, with the
        // colour stripped out. A pipe wants the data channel only; a package that
        // asked for a command's output means the whole answer.
        //
        // Begin can refuse: there is one capture, and a pipeline or another task's
        // fw_shell_run may hold it. The command still runs (the caller wanted it
        // to) and out stays empty, which is how the caller can tell. Callers that
        // parse what comes back must check for an empty buffer and not read it as
        // an empty answer.
        out[0] = 0;
        if (!out_capture_begin_all(out, cap)) {
            rc = shell_run_line_now(work);
        } else {
            rc = shell_run_line_now(work);
            out_capture_end();
        }
    }
    ts->noprompt--;
    return rc;
}

// --- running a command on a task of its own (API 1.22) ----------------------
//
// WHY THIS IS NOT fw_task_spawn WITH A SHELL COMMAND IN IT.
//
// fw_task_spawn puts the new task in the CALLING PACKAGE'S SANDBOX, deliberately
// and for a good reason: the function it is given is package code, and a task
// started any other way would run it privileged with no regions registered —
// which is how a package used to escape simply by asking for a thread.
//
// The function here is not package code. It is detach_entry, in the firmware,
// and it runs the firmware's own shell dispatcher. So the sandbox has nothing to
// contain, and task_spawn is the correct call rather than a way round
// apps_spawn_in_sandbox.
//
// That difference is the whole point. A package command dispatched from inside a
// package is refused, on every task the package owns, because entering package
// code records one way back out per task and a second entry overwrites it. This
// task carries no package state at all — it begins in firmware, at depth zero —
// so when the shell dispatches into a package from here it is a first entry, and
// the invariant is honoured rather than bypassed. It is the same reasoning that
// already lets two packages run at once on two different tasks.
//
// The output is captured into a buffer THE FIRMWARE OWNS, and copied into the
// package's only when the package collects the run. So the detached task never
// dereferences a package pointer — which is the lifetime answer: a package can
// be unloaded while its command is still running, and there is nothing left
// pointing into it to write through.
#include "detach.h"
#include "joblist.h"    // the first word of the line, for the task name

static int detach_entry(void *arg) {
    int handle = (int)(intptr_t)arg;
    DetachRun *r = detach_of(handle);
    if (!r) return -1;                 // reclaimed before this task got a turn

    // The runner splits its buffer in place, so the slot's copy is consumed
    // here. Nothing reads it afterwards — `ps` shows the line from the task's
    // own path, which task_spawn copied at spawn time.
    char *cap = detach_capture_buffer(handle);
    int rc;
    if (cap && out_capture_begin_all(cap, DETACH_OUT_MAX)) {
        rc = shell_run_line_now(r->line);
        out_capture_end();
    } else {
        // No buffer wanted, or the one capture was taken after all. The command
        // still runs — that is what was asked for — and the output goes to the
        // console, which is where it would have gone anyway.
        rc = shell_run_line_now(r->line);
    }
    detach_finish(handle, rc);
    return rc;
}

// Which package is asking.
//
// task_app_mem_get rather than task_app_mem_current: the latter answers "is
// there a sandbox to range-check pointers against" and returns null for a
// package running with the OS's own privileges, which is every package on an
// RP2040. This question is "whose code is this", and it has an answer on both.
static const void *calling_package(void) {
    TaskAppMem m;
    if (!task_app_mem_get(&m)) return nullptr;
    return m.text;
}

extern "C" int fw_shell_run_detached(const char *line, char *out, uint32_t cap) {
    if (!ok_s(line)) return -1;
    if (out && cap && !ok_w(out, cap)) return -1;
    task_alive();

    // Only a package can start one. A run belongs to whoever asked for it, and
    // that ownership is the whole of what stops one package collecting another's
    // answer — so a caller with no identity is refused rather than given a
    // handle nobody can be checked against.
    const void *owner = calling_package();
    if (!owner) return -1;

    int handle = detach_claim(owner, line, out, cap);
    if (handle < 0) return -1;
    DetachRun *r = detach_of(handle);

    // TASK_STACK_SHELL, and the size is not caution. On a part with no sandbox
    // the package this dispatches into runs on THIS stack rather than on a
    // sandbox stack of its own, so it has to be the size the shell task itself
    // needed — which was found by overflowing 3 KB in exactly that shape. On
    // RP2350 the task carries only the firmware frames and the size is slack.
    //
    // Named after the command and carrying the whole line as its path, so `ps`
    // reads the way it does for `bg`. Twelve tasks called "detached" would tell
    // whoever is looking at the list nothing at all.
    //
    // The handle travels as the argument rather than a pointer to anything: the
    // slot is the firmware's and outlives the caller either way, and an integer
    // cannot dangle.
    char tname[TASK_NAME_MAX];
    if (!joblist_first_word(r->line, tname, sizeof(tname)))
        snprintf(tname, sizeof(tname), "detached");
    int pid = task_spawn(tname, r->line, detach_entry,
                         (void *)(intptr_t)handle, TASK_STACK_SHELL, AFFINITY_ANY);
    if (pid < 0) {
        detach_release(handle);
        return -1;
    }
    r->pid = pid;
    return handle;
}

extern "C" int fw_shell_done(int handle, int *status) {
    task_alive();
    if (status && !ok_w(status, sizeof(int))) return -1;

    const void *owner = calling_package();
    if (!owner) return -1;
    DetachRun *r = detach_find(handle, owner);
    if (!r) return -1;
    if (!r->done) return 0;

    // Finished, so the answer is handed over HERE — on the package's own task,
    // where the package is alive by construction and its buffer can be checked
    // against the regions it actually holds.
    if (r->pkg_out && r->pkg_cap && ok_w(r->pkg_out, r->pkg_cap)) {
        const char *src = detach_capture_buffer(handle);
        uint32_t n = 0;
        if (src) while (src[n] && n + 1 < r->pkg_cap) n++;
        if (src) memcpy(r->pkg_out, src, n);
        r->pkg_out[n] = 0;
    }
    if (status) *status = r->status;
    detach_release(handle);
    return 1;
}

#if !defined(ESP_PLATFORM)
// --- hardware ---------------------------------------------------------------
//
// Thin wrappers over the SDK, with the pin checked first. On RP2 an out of
// range pin number is not an error the hardware reports — it aliases onto some
// other register — so refusing here is the difference between "that pin does
// not exist" and a device that behaves strangely for reasons nobody can find.

// Pins the OS owns, which a package must not have. On the wireless boards the
// radio is wired to GPIO 23/24/25/29 through the CYW43, and driving those from
// a package takes the network down in a way that looks like a WiFi fault.
//
// A fact about the BOARD, so RPC_HAS_CYW43 and not RPC_HAS_WIFI: the pins are
// wired to the chip whether or not the image was built with Wi-Fi, and none of
// them is broken out to a header for a package to use instead.
static bool pin_reserved(unsigned pin) {
#if defined(RPC_HAS_CYW43) && RPC_HAS_CYW43
    return pin == 23 || pin == 24 || pin == 25 || pin == 29;
#else
    (void)pin;
    return false;
#endif
}
#endif  // !ESP_PLATFORM

extern "C" uint32_t fw_core_id(void) { return task_this_core(); }

#if !defined(ESP_PLATFORM)  // GPIO, edges, ADC, I2C: os/esp32/api_gpio_esp32.cpp has GPIO
extern "C" unsigned fw_gpio_count(void) { return NUM_BANK0_GPIOS; }

extern "C" int fw_gpio_usable(unsigned pin) {
    return (pin < NUM_BANK0_GPIOS && !pin_reserved(pin)) ? 1 : 0;
}

extern "C" int fw_gpio_init(unsigned pin, int dir) {
    if (!fw_gpio_usable(pin)) return -1;
    task_alive();
    gpio_init(pin);
    gpio_set_dir(pin, dir == FW_PIN_OUT);
    return 0;
}

extern "C" int fw_gpio_pull(unsigned pin, int mode) {
    if (!fw_gpio_usable(pin)) return -1;
    gpio_set_pulls(pin, mode == FW_PULL_UP, mode == FW_PULL_DOWN);
    return 0;
}

extern "C" int fw_gpio_put(unsigned pin, int value) {
    if (!fw_gpio_usable(pin)) return -1;
    gpio_put(pin, value != 0);
    return 0;
}

extern "C" int fw_gpio_get(unsigned pin) {
    if (!fw_gpio_usable(pin)) return -1;
    return gpio_get(pin) ? 1 : 0;
}

// --- edges that cannot be missed (API 1.19) ---------------------------------
//
// Polling a button is fine until the thing doing the polling sleeps. The Nova
// D1's screen loop naps up to 300 ms when the display is off, and a tap is
// 40 ms — so a polled button drops presses, and the harder it tries to save
// power the more it drops. Its MicroPython version caught them on a hardware
// interrupt for exactly this reason.
//
// The ABI cannot hand an interrupt to a package: calling INTO unprivileged code
// is the hard direction, it would have to happen with the sandbox already
// programmed, and a package that faults inside an interrupt is a fault with
// nowhere to be contained to. So the interrupt stays in the firmware and only
// its RESULT crosses — a count of edges since the package last asked. Nothing
// is missed, nothing runs in package code at interrupt time, and there is no
// handle to leak.
//
// NO LOCK, and that is deliberate rather than an oversight. lock_hw_enter is
// not recursive and taking it twice on one core hangs the board silently, which
// makes an interrupt handler the last place it belongs. Instead each of the two
// fields has exactly ONE writer: the handler only ever increments `count`, the
// reader only ever writes `seen`, and the difference between them is the
// answer. Unsigned subtraction handles the wrap. There is no interleaving that
// loses an edge because there is no read-modify-write shared between them.
//
// One consequence worth stating: two tasks polling the SAME pin share `seen`,
// so they split the edges between them rather than each seeing all of them.
// That is a package deciding to have two readers for one button, not a fault
// here.
#define GPIO_WATCH_MAX 8

struct GpioWatch {
    volatile uint32_t count;    // written by the handler, only ever ++
    uint32_t          seen;     // written by fw_gpio_events, only ever =
    uint8_t           pin;
    bool              used;
};
static GpioWatch g_watch[GPIO_WATCH_MAX];

static void gpio_watch_irq(uint gpio, uint32_t events) {
    (void)events;
    for (int i = 0; i < GPIO_WATCH_MAX; i++)
        if (g_watch[i].used && g_watch[i].pin == gpio) { g_watch[i].count++; return; }
}

extern "C" int fw_gpio_watch(unsigned pin, int edges) {
    if (!fw_gpio_usable(pin)) return -1;
    task_alive();

    uint32_t mask = 0;
    if (edges & FW_EDGE_FALL) mask |= GPIO_IRQ_EDGE_FALL;
    if (edges & FW_EDGE_RISE) mask |= GPIO_IRQ_EDGE_RISE;

    int slot = -1;
    for (int i = 0; i < GPIO_WATCH_MAX; i++)
        if (g_watch[i].used && g_watch[i].pin == pin) { slot = i; break; }

    // edges == 0 means stop watching. Releasing the slot is what makes a
    // package that opens and closes a screen repeatedly not run out of them.
    if (!mask) {
        if (slot < 0) return 0;
        gpio_set_irq_enabled(pin, GPIO_IRQ_EDGE_FALL | GPIO_IRQ_EDGE_RISE, false);
        g_watch[slot].used = false;
        return 0;
    }

    if (slot < 0)
        for (int i = 0; i < GPIO_WATCH_MAX; i++)
            if (!g_watch[i].used) { slot = i; break; }
    if (slot < 0) return -1;

    // Re-arming an existing watch keeps its history; a fresh one starts at zero
    // on both sides, so the first fw_gpio_events cannot report edges that
    // happened before anyone was interested.
    if (!g_watch[slot].used) {
        g_watch[slot].count = 0;
        g_watch[slot].seen  = 0;
        g_watch[slot].pin   = (uint8_t)pin;
        g_watch[slot].used  = true;
    }

    // The callback and the bank interrupt belong to whichever core calls this,
    // which is where the handler will then run. Setting them every time is
    // harmless and means a package that arms pins from two tasks on two cores
    // gets both served rather than only the first.
    gpio_set_irq_callback(gpio_watch_irq);
    irq_set_enabled(IO_IRQ_BANK0, true);
    gpio_set_irq_enabled(pin, mask, true);
    return 0;
}

extern "C" int fw_gpio_events(unsigned pin, int *level) {
    if (!fw_gpio_usable(pin)) return -1;
    if (level && !ok_w(level, sizeof(*level))) return -1;
    task_alive();
    if (level) *level = gpio_get(pin) ? 1 : 0;
    for (int i = 0; i < GPIO_WATCH_MAX; i++) {
        if (!g_watch[i].used || g_watch[i].pin != pin) continue;
        uint32_t now = g_watch[i].count;
        uint32_t n   = now - g_watch[i].seen;
        g_watch[i].seen = now;
        return (int)(n > 0x7fffffffu ? 0x7fffffffu : n);
    }
    return -1;      // not being watched, which is a different thing from zero
}

// The ADC. Channel 4 is the temperature sensor on RP2040; RP2350 moved it to
// channel 4 as well on the 30-pin parts but the SDK's own constant is the only
// thing worth trusting here, so it is reported rather than assumed.
static bool g_adc_ready;

extern "C" unsigned fw_adc_temp_channel(void) { return 4; }

extern "C" int fw_adc_init(unsigned channel) {
    if (channel > 4) return -1;
    if (!g_adc_ready) { adc_init(); g_adc_ready = true; }
    if (channel == fw_adc_temp_channel()) adc_set_temp_sensor_enabled(true);
    else                                  adc_gpio_init(26 + channel);
    return 0;
}

extern "C" int fw_adc_read(unsigned channel) {
    if (channel > 4 || !g_adc_ready) return -1;
    task_alive();
    adc_select_input(channel);
    return (int)adc_read();
}

// I2C. Returning the SDK's byte count straight through is what makes a bus scan
// work: a zero-length write to an address either acknowledges or does not, and
// the caller can tell those apart without a separate probe call.
static i2c_inst_t *i2c_of(unsigned bus) {
    if (bus == 0) return i2c0;
    if (bus == 1) return i2c1;
    return nullptr;
}
static bool g_i2c_ready[2];

// Which I2C block and line a pin can be: GPIO n is I2C((n/2) % 2), SDA when n
// is even and SCL when it is odd, on the RP2040 and the RP2350 alike.
static bool i2c_pins_fit(unsigned bus, unsigned sda, unsigned scl) {
    return (sda / 2) % 2 == bus && sda % 2 == 0 && (scl / 2) % 2 == bus && scl % 2 == 1;
}

// A transfer's limit: generous for the slowest bus (10 kHz, 9 bits a byte)
// plus clock stretching, and short enough that a bus with no pull-ups, or
// wired to the wrong pins, answers with an error rather than hanging the task
// until the stall guard ends it (it did, `i2cscan 1` on GPIO 4/5).
static uint32_t i2c_timeout_us(unsigned len) { return 20000u + 1000u * len; }

extern "C" int fw_i2c_init(unsigned bus, unsigned sda, unsigned scl, unsigned baud) {
    ClockUse _cu;        // clockuse.h: the clock at its base, and held there while this sets up
    i2c_inst_t *i = i2c_of(bus);
    if (!i) return -1;
    if (!fw_gpio_usable(sda) || !fw_gpio_usable(scl)) return -1;
    if (!i2c_pins_fit(bus, sda, scl)) return -2;   // those pins are not this bus
    if (baud == 0) baud = 100000;
    task_alive();
    i2c_init(i, baud);
    gpio_set_function(sda, GPIO_FUNC_I2C);
    gpio_set_function(scl, GPIO_FUNC_I2C);
    gpio_pull_up(sda);
    gpio_pull_up(scl);
    g_i2c_ready[bus] = true;
    return 0;
}

extern "C" int fw_i2c_write(unsigned bus, unsigned addr, const void *data,
                            unsigned len, int nostop) {
    if (!ok_r(data, len)) return -1;
    i2c_inst_t *i = i2c_of(bus);
    if (!i || !g_i2c_ready[bus] || addr > 0x7f) return -1;
    task_alive();
    I2cTxn txn(bus);        // one transfer at a time on the block; see core/i2clock.h
    return i2c_write_timeout_us(i, (uint8_t)addr, (const uint8_t *)data, len, nostop != 0,
                                i2c_timeout_us(len));
}

extern "C" int fw_i2c_read(unsigned bus, unsigned addr, void *buf,
                           unsigned len, int nostop) {
    i2c_inst_t *i = i2c_of(bus);
    if (!i || !g_i2c_ready[bus] || addr > 0x7f) return -1;
    task_alive();
    if (!ok_w(buf, len)) return -1;
    I2cTxn txn(bus);
    return i2c_read_timeout_us(i, (uint8_t)addr, (uint8_t *)buf, len, nostop != 0,
                               i2c_timeout_us(len));
}

// For `driver scan` (shell/driver.cpp): whether something has the block set up,
// so a scan uses it as it is rather than setting it up again under a driver.
bool api_i2c_in_use(unsigned bus) { return bus < 2 && g_i2c_ready[bus]; }

extern "C" int fw_i2c_deinit(unsigned bus) {
    i2c_inst_t *i = i2c_of(bus);
    if (!i || !g_i2c_ready[bus]) return -1;
    i2c_deinit(i);
    g_i2c_ready[bus] = false;
    return 0;
}
#endif  // !ESP_PLATFORM (GPIO, edges, ADC, I2C: os/esp32/api_gpio_esp32.cpp has GPIO)

// The clock peripherals are timed from, not wherever the governor has the CPU
// this second: a package computes a PIO or PWM divider from this before it
// claims the hardware, and claiming puts the clock back to this.
extern "C" uint32_t fw_clock_hz(void) { return clock_base_hz(); }

extern "C" uint32_t fw_micros(void) { return time_us_32(); }

// Busy, not yielding, and that is the point. A protocol timed in microseconds
// cannot survive a task switch in the middle of it — a DHT's whole conversation
// is over in about 5 ms, and yielding once loses the reading. Capped so this
// cannot be used to take the core away indefinitely; anything longer belongs in
// fw_task_sleep_ms, which yields properly.
extern "C" void fw_busy_wait_us(uint32_t us) {
    if (us > 20000) us = 20000;
    busy_wait_us(us);
    task_alive();
}

#if !defined(ESP_PLATFORM)  // power
// --- power ------------------------------------------------------------------

int power_sleep(unsigned ms, int wake_pin, int wake_high, bool dormant);
unsigned power_min_sleep_ms(void);

extern "C" int fw_power_sleep(unsigned ms, int pin, int high) {
    return power_sleep(ms, pin, high, /*dormant*/false);
}
extern "C" int fw_power_dormant(unsigned ms, int pin, int high) {
    return power_sleep(ms, pin, high, /*dormant*/true);
}
extern "C" unsigned fw_power_min_sleep_ms(void) { return power_min_sleep_ms(); }

// What is powering the board. See the note in rpc_app.h for why a package
// cannot answer this itself.
// A PURE QUERY, not net_radio_up() — that one is an activator (radio_up()) and
// using it here brought the chip up, or faulted trying, as a side effect of
// drawing the battery icon every frame. That was the incognito freeze.
bool net_radio_is_up(void);
int  net_power_source(void);
extern "C" int fw_power_source(void) {
    task_alive();
#if defined(RPC_HAS_WIFI) && RPC_HAS_WIFI
    // WL_GPIO2 on the CYW43 is the VBUS sense on a Pico W and a Pico 2 W, so
    // reading it means a SPI transaction with the radio. That is asked for HERE
    // sixty times a second, by a status bar drawing a battery icon, on a task
    // that is not pinned to anything.
    //
    // It used to call cyw43_arch_gpio_get straight out, which takes the
    // driver's own lock — keyed on the CORE, and a __wfe wait with no yield and
    // no timeout when the other core holds it. Drawing the icon while the boot
    // join was inside the driver on core 0 stopped core 0 dead, and since the
    // joiner holds a lock, preemption was deferred and the watchdog starved:
    // task #98, a third of all cold boots, no fault and nothing in the log.
    //
    // net_power_source answers from the cache that every other network reading
    // comes from, and refreshes it only when that costs nothing.
    if (!net_radio_is_up()) return FW_POWER_UNKNOWN;
    int p = net_power_source();
    if (p < 0) return FW_POWER_UNKNOWN;
    return p ? FW_POWER_USB : FW_POWER_BATTERY;
#elif defined(PICO_VBUS_PIN)
    // A non-wireless board has it on an ordinary pin, and nothing else is using
    // it there. Left as an input; the boot ROM has already configured it.
    gpio_set_function(PICO_VBUS_PIN, GPIO_FUNC_SIO);
    gpio_set_dir(PICO_VBUS_PIN, GPIO_IN);
    return gpio_get(PICO_VBUS_PIN) ? FW_POWER_USB : FW_POWER_BATTERY;
#else
    // A wireless board built without Wi-Fi: VBUS is behind the radio chip, and
    // the cache that reads it safely is Wi-Fi's (net.cpp). Unknown, as it is on
    // a full image before the radio first comes up.
    return FW_POWER_UNKNOWN;
#endif
}
#endif  // !ESP_PLATFORM (power)

// --- drawing ----------------------------------------------------------------
//
// FwFrameBuf and FrameBuf are the same three fields in the same order, so the
// cast is free and core/framebuf.cpp stays free of anything ABI-shaped. Checked
// at compile time rather than assumed.
static_assert(sizeof(FwFrameBuf) == sizeof(FrameBuf), "framebuffer layouts must match");


// A framebuffer is a struct in the package's memory that POINTS AT more of it.
//
// Checking the struct is not enough: the firmware follows f->buf and writes
// however many bytes the width and height say. So both are checked, and the
// size is recomputed here from w and h rather than trusted — a package that
// says 8x8 and points at four bytes would otherwise have the firmware write
// sixty past the end of its own buffer.
//
// This is the only nested pointer in the ABI. Everything else that crosses is
// flat, which is worth keeping: each level of indirection is another thing to
// remember to check, and forgetting one is silent.
static bool ok_fb(const FwFrameBuf *f, bool write) {
    if (!ok_r(f, sizeof(FwFrameBuf))) return false;
    if (f->w <= 0 || f->h <= 0) return false;
    int need = fb_bytes(f->w, f->h);
    if (need <= 0) return false;
    return write ? ok_w(f->buf, (uint32_t)need) : ok_r(f->buf, (uint32_t)need);
}

extern "C" int fw_fb_bytes(int w, int h) { return fb_bytes(w, h); }
extern "C" void fw_fb_fill(FwFrameBuf *f, int c) {
    if (!ok_fb(f, true)) return; task_alive(); fb_fill((FrameBuf *)f, c); }
extern "C" void fw_fb_pixel(FwFrameBuf *f, int x, int y, int c) {
    if (!ok_fb(f, true)) return; fb_pixel((FrameBuf *)f, x, y, c); }
extern "C" int  fw_fb_get(const FwFrameBuf *f, int x, int y) {
    if (!ok_fb(f, false)) return 0; return fb_get((const FrameBuf *)f, x, y); }
extern "C" void fw_fb_hline(FwFrameBuf *f, int x, int y, int n, int c) {
    if (!ok_fb(f, true)) return; fb_hline((FrameBuf *)f, x, y, n, c); }
extern "C" void fw_fb_vline(FwFrameBuf *f, int x, int y, int n, int c) {
    if (!ok_fb(f, true)) return; fb_vline((FrameBuf *)f, x, y, n, c); }
extern "C" void fw_fb_line(FwFrameBuf *f, int x0, int y0, int x1, int y1, int c) {
    if (!ok_fb(f, true)) return;
    fb_line((FrameBuf *)f, x0, y0, x1, y1, c);
}
extern "C" void fw_fb_rect(FwFrameBuf *f, int x, int y, int w, int h, int c, int fi) {
    if (!ok_fb(f, true)) return;
    task_alive(); fb_rect((FrameBuf *)f, x, y, w, h, c, fi);
}
extern "C" void fw_fb_text(FwFrameBuf *f, const char *s, int x, int y, int c) {
    if (!ok_fb(f, true) || !ok_s(s)) return;
    task_alive(); fb_text((FrameBuf *)f, s, x, y, c);
}
extern "C" int  fw_fb_text_width(const char *s) {
    if (!ok_s(s)) return 0; return fb_text_width(s); }
extern "C" void fw_fb_blit(FwFrameBuf *d, const FwFrameBuf *s, int x, int y, int t) {
    if (!ok_fb(d, true) || !ok_fb(s, false)) return;
    task_alive(); fb_blit((FrameBuf *)d, (const FrameBuf *)s, x, y, t);
}
extern "C" void fw_fb_scroll(FwFrameBuf *f, int dx, int dy) {
    if (!ok_fb(f, true)) return;
    task_alive(); fb_scroll((FrameBuf *)f, dx, dy);
}

#if !defined(ESP_PLATFORM)  // PWM, UART
// --- PWM --------------------------------------------------------------------

extern "C" int fw_pwm_init(unsigned pin, unsigned freq_hz) {
    ClockUse _cu;        // clockuse.h: the clock at its base, and held there while this sets up
    if (!fw_gpio_usable(pin) || freq_hz == 0) return -1;
    task_alive();

    // Pick the smallest divider that lets the wrap count stay under 16 bits,
    // because a bigger wrap is finer duty resolution. At 125 MHz a 1 kHz tone
    // wants a divider of about 2 and a wrap near 62500.
    uint32_t clk = clock_get_hz(clk_sys);
    uint32_t div16 = (uint32_t)((((uint64_t)clk * 16) / freq_hz) / 65536) + 1;
    if (div16 < 16)  div16 = 16;          // 1.0 in 12.4 fixed point
    if (div16 > 255 * 16) div16 = 255 * 16;

    uint32_t wrap = (uint32_t)(((uint64_t)clk * 16) / div16 / freq_hz) - 1;
    if (wrap > 65535) wrap = 65535;
    if (wrap < 1)     wrap = 1;

    uint slice = pwm_gpio_to_slice_num(pin);
    gpio_set_function(pin, GPIO_FUNC_PWM);
    pwm_config c = pwm_get_default_config();
    pwm_config_set_clkdiv_int_frac(&c, (uint8_t)(div16 / 16), (uint8_t)(div16 % 16));
    pwm_config_set_wrap(&c, (uint16_t)wrap);
    pwm_init(slice, &c, true);
    pwm_set_gpio_level(pin, 0);           // start silent, not at whatever was there

    return (int)(((uint64_t)clk * 16) / div16 / (wrap + 1));
}

extern "C" int fw_pwm_duty(unsigned pin, unsigned permille) {
    if (!fw_gpio_usable(pin)) return -1;
    if (permille > 1000) permille = 1000;
    uint slice = pwm_gpio_to_slice_num(pin);
    uint32_t wrap = pwm_hw->slice[slice].top;
    pwm_set_gpio_level(pin, (uint16_t)(((uint64_t)wrap + 1) * permille / 1000));
    return 0;
}

extern "C" int fw_pwm_stop(unsigned pin) {
    if (!fw_gpio_usable(pin)) return -1;
    pwm_set_gpio_level(pin, 0);
    pwm_set_enabled(pwm_gpio_to_slice_num(pin), false);
    // Back to a plain input, so a stopped buzzer is not a pin still driving.
    gpio_set_function(pin, GPIO_FUNC_SIO);
    gpio_set_dir(pin, false);
    return 0;
}

// --- UART -------------------------------------------------------------------

static uart_inst_t *uart_of(unsigned bus) {
    if (bus == 0) return uart0;
    if (bus == 1) return uart1;
    return nullptr;
}
static bool g_uart_ready[2];

extern "C" int fw_uart_init(unsigned bus, unsigned tx, unsigned rx, unsigned baud) {
    ClockUse _cu;        // clockuse.h: the clock at its base, and held there while this sets up
    uart_inst_t *u = uart_of(bus);
    if (!u) return -1;
    if (!fw_gpio_usable(tx) || !fw_gpio_usable(rx)) return -1;
    if (baud == 0) baud = 115200;
    task_alive();
    int actual = (int)uart_init(u, baud);
    gpio_set_function(tx, GPIO_FUNC_UART);
    gpio_set_function(rx, GPIO_FUNC_UART);
    g_uart_ready[bus] = true;
    return actual;
}

extern "C" int fw_uart_write(unsigned bus, const void *data, unsigned len) {
    if (!ok_r(data, len)) return -1;
    uart_inst_t *u = uart_of(bus);
    if (!u || !g_uart_ready[bus] || !data) return -1;
    task_alive();
    uart_write_blocking(u, (const uint8_t *)data, len);
    return (int)len;
}

extern "C" int fw_uart_available(unsigned bus) {
    uart_inst_t *u = uart_of(bus);
    if (!u || !g_uart_ready[bus]) return -1;
    return uart_is_readable(u) ? 1 : 0;
}

// Returns what arrived rather than insisting on the full length. A framed
// protocol asks for its header, then for the body the header describes, and
// neither request should hang the device when the other end goes quiet.
extern "C" int fw_uart_read(unsigned bus, void *buf, unsigned len, unsigned timeout_ms) {
    if (!ok_w(buf, len)) return -1;
    uart_inst_t *u = uart_of(bus);
    if (!u || !g_uart_ready[bus] || !buf) return -1;
    uint8_t *p = (uint8_t *)buf;
    unsigned got = 0;
    uint32_t start = to_ms_since_boot(get_absolute_time());
    while (got < len) {
        if (uart_is_readable(u)) { p[got++] = uart_getc(u); continue; }
        if (to_ms_since_boot(get_absolute_time()) - start >= timeout_ms) break;
        // Yield rather than spin: waiting on a serial line is exactly the sort
        // of wait the rest of the device should be allowed to work through.
        task_yield();
    }
    return (int)got;
}

extern "C" int fw_uart_deinit(unsigned bus) {
    uart_inst_t *u = uart_of(bus);
    if (!u || !g_uart_ready[bus]) return -1;
    uart_deinit(u);
    g_uart_ready[bus] = false;
    return 0;
}
#endif  // !ESP_PLATFORM (PWM, UART)

// --- system -----------------------------------------------------------------

extern "C" unsigned long fw_random(void) { return (unsigned long)get_rand_32(); }

extern "C" void fw_random_bytes(void *buf, unsigned len) {
    if (!ok_w(buf, len)) return;
    if (!buf) return;
    unsigned char *p = (unsigned char *)buf;
    // A word at a time, because the generator produces 32 bits per call and
    // asking four times for four bytes is four times the work.
    while (len >= 4) {
        uint32_t v = get_rand_32();
        p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8);
        p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
        p += 4; len -= 4;
    }
    if (len) {
        uint32_t v = get_rand_32();
        while (len--) { *p++ = (unsigned char)v; v >>= 8; }
    }
}

extern "C" int fw_unique_id(char *out, unsigned cap) {
    if (!ok_w(out, cap)) return -1;
    if (!out || cap < 17) return -1;
    pico_unique_board_id_t id;
    pico_get_unique_board_id(&id);
    static const char *H = "0123456789abcdef";
    unsigned k = 0;
    for (unsigned i = 0; i < PICO_UNIQUE_BOARD_ID_SIZE_BYTES && k + 2 < cap; i++) {
        out[k++] = H[id.id[i] >> 4];
        out[k++] = H[id.id[i] & 15];
    }
    out[k] = 0;
    return (int)k;
}

extern "C" void fw_sha256(const void *data, unsigned len, unsigned char *out) {
    if (!ok_r(data, len) || !ok_w(out, 32)) return;
    if (!data || !out) return;
    task_alive();
    sha256(data, len, out);
}

void sys_reboot(void);
extern "C" void fw_reboot(void) { sys_reboot(); }

extern "C" int fw_time_get(struct FwTime *out) {
    if (!ok_w(out, sizeof(struct FwTime))) return -1;
    if (!out) return 0;
    struct tm t;
    if (!aon_timer_get_time_calendar(&t)) {
        // Never set. Zeroed rather than left as whatever was on the stack, so a
        // package that ignores the return value gets an obviously wrong date
        // instead of a plausible one.
        out->year = out->month = out->day = 0;
        out->hour = out->minute = out->second = out->weekday = 0;
        return 0;
    }
    out->year    = t.tm_year + 1900;
    out->month   = t.tm_mon + 1;
    out->day     = t.tm_mday;
    out->hour    = t.tm_hour;
    out->minute  = t.tm_min;
    out->second  = t.tm_sec;
    out->weekday = t.tm_wday;
    return 1;
}

extern "C" int fw_time_set(const struct FwTime *in) {
    if (!ok_r(in, sizeof(struct FwTime))) return 0;
    if (!in) return 0;
    // A real date, and a year the clock can hold. The calendar API would refuse some of these itself;
    // this refuses all of them the same way, so a package is told 0 and not left to guess.
    static const int kDays[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (in->year < 2000 || in->year > 2099 || in->month < 1 || in->month > 12) return 0;
    int dim = kDays[in->month - 1];
    if (in->month == 2 && ((in->year % 4 == 0 && in->year % 100 != 0) || in->year % 400 == 0)) dim = 29;
    if (in->day < 1 || in->day > dim) return 0;
    if (in->hour < 0 || in->hour > 23 || in->minute < 0 || in->minute > 59 || in->second < 0 || in->second > 59) return 0;
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = in->year - 1900; t.tm_mon = in->month - 1; t.tm_mday = in->day;
    t.tm_hour = in->hour; t.tm_min = in->minute; t.tm_sec = in->second;
    t.tm_isdst = 0;
    if (!aon_timer_set_time_calendar(&t)) return 0;
    reg_set("System.Clock_Set", "true");
    clock_persist();
    return 1;
}

// --- network ----------------------------------------------------------------
//
// Every one of these is a door into something the OS already does, opened for
// packages. Nothing here talks to lwIP directly: the implementations live with
// the code that owns the radio, so a package cannot reach the driver by a route
// that has not been made safe.

int net_pkg_scan(FwNetAp *out, unsigned max);
int net_pkg_scan2(FwNetAp2 *out, unsigned max);
int nfc_pkg_select(unsigned sda, unsigned scl, FwNfcTag *out, unsigned timeout_ms, unsigned flags);
int nfc_pkg_exchange(unsigned sda, unsigned scl, const uint8_t *tx, unsigned tx_len, uint8_t *rx, unsigned rx_cap);
int net_pkg_ssid(char *out, unsigned cap);
int net_pkg_ip(char *out, unsigned cap);
int net_pkg_resolve(const char *host, char *out, unsigned cap);
int net_pkg_http_get(const char *url, void *buf, unsigned cap);
int net_pkg_http_request(FwHttpRequest *r, const char *extra_headers);
int net_pkg_http_download(const char *url, const char *path);
int net_pkg_http_measure(const char *url, uint32_t *bytes, uint32_t *ms);
int net_pkg_ping(const char *host, uint32_t timeout_ms);
int net_pkg_tcp_listen(unsigned port);
int net_pkg_tcp_accept(int listener, uint32_t timeout_ms);
int net_pkg_tcp_recv(int conn, void *buf, unsigned cap, uint32_t timeout_ms);
int net_pkg_tcp_send(int conn, const void *buf, unsigned len);
int net_pkg_tcp_close(int handle);
int net_tcp_connect(const char *host, unsigned port, uint32_t timeout_ms);
bool net_pkg_is_tls(int h);
int net_pkg_tls_connect(const char *host, unsigned port, uint32_t timeout_ms);
int net_pkg_tls_recv(int h, void *buf, unsigned cap, uint32_t timeout_ms);
int net_pkg_tls_send(int h, const void *buf, unsigned len);
int net_pkg_tls_close(int h);
int net_pkg_udp_open(unsigned port);
int net_pkg_udp_send(int h, uint32_t ip, unsigned port, const void *buf, unsigned len);
int net_pkg_udp_recv(int h, void *buf, unsigned cap, uint32_t *ip, uint16_t *port, uint32_t timeout_ms);
int net_pkg_udp_close(int h);
int net_pkg_tun_open(uint32_t ip, unsigned prefix, unsigned mtu);
int net_pkg_tun_read(void *buf, unsigned cap, uint32_t timeout_ms);
int net_pkg_tun_write(const void *pkt, unsigned len);
int net_pkg_tun_close(void);
bool net_is_connected(void);

extern "C" int fw_net_connected(void) { return net_is_connected() ? 1 : 0; }
extern "C" int fw_net_ssid(char *out, unsigned cap) {
    if (!ok_w(out, cap)) return -1; return net_pkg_ssid(out, cap); }
extern "C" int fw_net_ip(char *out, unsigned cap)   {
    if (!ok_w(out, cap)) return -1; return net_pkg_ip(out, cap); }

extern "C" int fw_net_scan(FwNetAp *out, unsigned max) {
    if (!ok_w(out, max * sizeof(FwNetAp))) return -1;
    task_alive();
    return net_pkg_scan(out, max);
}
extern "C" int fw_net_scan2(FwNetAp2 *out, unsigned max) {
    // Clamped before it is multiplied, so a wild count cannot wrap the length
    // the pointer check is given into something small.
    if (max > 64) max = 64;
    if (!ok_w(out, max * sizeof(FwNetAp2))) return -1;
    task_alive();
    return net_pkg_scan2(out, max);
}
extern "C" int fw_nfc_select(unsigned sda, unsigned scl, FwNfcTag *out, unsigned timeout_ms,
                             unsigned flags) {
    if (!ok_w(out, sizeof(FwNfcTag))) return -1;
    task_alive();
    return nfc_pkg_select(sda, scl, out, timeout_ms, flags);
}
extern "C" int fw_nfc_exchange(unsigned sda, unsigned scl, const void *tx, unsigned tx_len,
                               void *rx, unsigned rx_cap) {
    if (!ok_r(tx, tx_len) || !ok_w(rx, rx_cap)) return -1;
    task_alive();
    return nfc_pkg_exchange(sda, scl, (const uint8_t *)tx, tx_len, (uint8_t *)rx, rx_cap);
}
extern "C" int fw_net_resolve(const char *host, char *out, unsigned cap) {
    if (!ok_s(host) || !ok_w(out, cap)) return -1;
    task_alive();
    return net_pkg_resolve(host, out, cap);
}
extern "C" int fw_http_get(const char *url, void *buf, unsigned cap) {
    // Noted, because the gap used to be invisible.
    //
    // A package that faults during a fetch left "entered fw_printf" as the last
    // recorded phase — from whatever it printed BEFORE the call — and the crash
    // then had to be placed by elimination. These three are the longest, deepest
    // things a package can ask for, so they are the ones worth naming.
    bb_note_phase("entered fw_http_get");
    if (!ok_s(url) || !ok_w(buf, cap)) return -1;
    task_alive();
    return net_pkg_http_get(url, buf, cap);
}
extern "C" int fw_http_download(const char *url, const char *path) {
    bb_note_phase("entered fw_http_download");
    if (!ok_s(url) || !ok_s(path)) return -1;
    task_alive();
    return net_pkg_http_download(url, path);
}
extern "C" int fw_http_request(FwHttpRequest *r) {
    bb_note_phase("entered fw_http_request");
    // Everything the firmware reads through or writes to is checked first: the
    // struct, as far as the package's own `size` says it goes (a package built
    // against API 1.28 or 1.29 has no `headers` and a shorter struct, and is
    // neither refused nor written past), then each string and the body.
    const unsigned v128 = (unsigned)offsetof(FwHttpRequest, headers);
    if (!ok_w(r, v128) || r->size < v128) return -1;
    const char *extra = nullptr;
    if (r->size >= sizeof(*r)) {
        if (!ok_w(r, sizeof(*r))) return -1;
        extra = r->headers;
        if (extra && !ok_s(extra)) return -1;
    }
    if (!ok_s(r->url) || !ok_s(r->path)) return -1;
    if (r->method && !ok_s(r->method)) return -1;
    if (r->user_agent && !ok_s(r->user_agent)) return -1;
    if (r->content_type && !ok_s(r->content_type)) return -1;
    if (r->body && r->body_len && !ok_r(r->body, r->body_len)) return -1;
    if (r->user_agent && (strchr(r->user_agent, '\r') || strchr(r->user_agent, '\n'))) return -1;
    if (r->content_type && (strchr(r->content_type, '\r') || strchr(r->content_type, '\n'))) return -1;
    if (r->method && (strchr(r->method, ' ') || strchr(r->method, '\r') || strchr(r->method, '\n'))) return -1;
    task_alive();
    return net_pkg_http_request(r, extra);
}
extern "C" int fw_http_measure(const char *url, uint32_t *bytes, uint32_t *ms) {
    bb_note_phase("entered fw_http_measure");
    // Both outputs are optional, so each is checked only if it was given —
    // refusing a null here would make "just tell me the byte count" impossible.
    if (!ok_s(url)) return -1;
    if (bytes && !ok_w(bytes, sizeof(*bytes))) return -1;
    if (ms    && !ok_w(ms,    sizeof(*ms)))    return -1;
    task_alive();
    return net_pkg_http_measure(url, bytes, ms);
}
// --- directories -------------------------------------------------------------
//
// storage_walk holds the filesystem lock across the callback — that was #82 —
// so these callbacks copy and count and do nothing else. No printing, no
// yielding, no allocation.
struct DirCount { unsigned n; };

static void dir_count_cb(void *ctx, const char *, bool, uint32_t) {
    ((DirCount *)ctx)->n++;
}

struct DirPick { unsigned want, at; bool found; FwDirEntry *out; };

static void dir_pick_cb(void *ctx, const char *name, bool is_dir, uint32_t size) {
    DirPick *p = (DirPick *)ctx;
    if (p->found || p->at++ != p->want) return;
    snprintf(p->out->name, FW_NAME_MAX, "%s", name ? name : "");
    p->out->is_dir = is_dir ? 1 : 0;
    p->out->size   = size;
    p->found = true;
}

extern "C" uint32_t fw_file_read_at(const char *path, uint32_t offset,
                                    void *buf, uint32_t cap) {
    if (!ok_s(path) || !ok_w(buf, cap)) return 0;
    if (!fs_may_read(path)) return 0;
    task_alive();
    return storage_read_at(path, offset, (uint8_t *)buf, cap);
}

extern "C" uint32_t fw_file_size(const char *path) {
    if (!ok_s(path)) return 0;
    task_alive();
    bool is_dir = false;
    uint32_t size = 0;
    if (!storage_stat(path, &is_dir, &size) || is_dir) return 0;
    return size;
}

extern "C" int fw_dir_count(const char *path) {
    if (!ok_s(path)) return -1;
    task_alive();
    DirCount c{0};
    if (!storage_walk(path, dir_count_cb, &c)) return -1;
    return (int)c.n;
}

extern "C" int fw_dir_entry(const char *path, unsigned index, FwDirEntry *out) {
    if (!ok_s(path) || !ok_w(out, sizeof(*out))) return -1;
    task_alive();
    // Filled before the walk, so a caller that ignores the return value gets an
    // empty entry rather than whatever its buffer held.
    memset(out, 0, sizeof(*out));
    DirPick p{index, 0, false, out};
    if (!storage_walk(path, dir_pick_cb, &p)) return -1;
    return p.found ? 1 : 0;
}

// The storage roots a browser lists. Flash is always root 0 and always there;
// a card is root 1 and comes and goes. See FwStorageRoot in rpc_app.h for the
// contract this implements.
//
// The `present=0` row is the part worth reading twice. A card pulled out while
// somebody is browsing it must not make the row VANISH under the cursor — the
// selection would jump to whatever slid up into its place, and on a device
// where the next button press might delete something that matters. So a card
// that has gone is still offered for a few seconds, marked not present, and the
// browser gets to say "card removed" in the row it was already looking at.
// sd_info's `recently_removed` is that window, and a deliberate `sd unmount`
// deliberately does not open it.
//
// The buffer check is for what will actually be WRITTEN, not for `max`: a
// package asking for eight roots with room for two is lying, and validating its
// claim rather than our use would either write past its buffer or refuse a
// perfectly good call.
extern "C" int fw_storage_roots(FwStorageRoot *out, int max) {
    if (max < 1) return -1;
    int want = max < 2 ? max : 2;
    if (!ok_w(out, sizeof(*out) * (unsigned)want)) return -1;
    task_alive();
    memset(out, 0, sizeof(*out) * (unsigned)want);

    snprintf(out[0].label, sizeof(out[0].label), "On-Board");
    snprintf(out[0].path, sizeof(out[0].path), "/");
    out[0].kind = FW_ROOT_FLASH;
    out[0].present = 1;
    out[0].total_kb = (uint32_t)(storage_total_bytes() / 1024);
    // The cached figure: htop and sysmon ask every second or so, and measuring
    // it walks the filesystem (storage_free_bytes_display).
    out[0].free_kb  = (uint32_t)(storage_free_bytes_display() / 1024);
    int n = 1;

#if defined(RPC_HAS_SD) && RPC_HAS_SD
    if (want >= 2) {
        SdInfo sd;
        sd_info(&sd);                       // this is also where a card is noticed
        if (sd.mounted || sd.recently_removed) {
            // The label the card carries, when it has one — a browser showing
            // "HOLIDAY" rather than "SD" is showing the user their own card.
            snprintf(out[1].label, sizeof(out[1].label), "%s",
                     (sd.mounted && sd.label[0]) ? sd.label : "SD");
            snprintf(out[1].path, sizeof(out[1].path), SD_ROOT);
            out[1].kind = FW_ROOT_SD;
            out[1].present = sd.mounted ? 1 : 0;
            out[1].total_kb = (uint32_t)(sd.volume_bytes / 1024);
            out[1].free_kb  = (uint32_t)(sd.free_bytes / 1024);
            n = 2;
        }
    }
#endif
    return n;
}

// How busy each device has been over the last second (core/iostat.h): the
// figure `iostat` shows. Flash first; the card second on an image that can
// have one, whether or not one is in.
extern "C" int fw_storage_io(FwStorageIo *out, int max) {
    if (max < 1) return -1;
#if defined(RPC_HAS_SD) && RPC_HAS_SD
    int want = max >= 2 ? 2 : 1;
#else
    int want = 1;
#endif
    if (!ok_w(out, sizeof(*out) * (unsigned)want)) return -1;
    task_alive();
    memset(out, 0, sizeof(*out) * (unsigned)want);
    for (int i = 0; i < want; i++) {
        IoDev dev = i == 0 ? IO_FLASH : IO_SD;
        IoRates r;
        iostat_rates(dev, &r);
        IoAcct t;
        iostat_totals(dev, &t);
        out[i].kind = i == 0 ? FW_ROOT_FLASH : FW_ROOT_SD;
        out[i].busy_permille = r.busy_permille;
        out[i].read_bps = r.read_bps;
        out[i].write_bps = r.write_bps;
        out[i].ops_ps = r.ops_ps;
        out[i].read_kb_total = t.rd_kb_total;
        out[i].write_kb_total = t.wr_kb_total;
    }
    return want;
}

extern "C" int fw_tcp_listen(unsigned port) {
    bb_note_phase("entered fw_tcp_listen");
    task_alive();
    return net_pkg_tcp_listen(port);
}
extern "C" int fw_tcp_accept(int listener, uint32_t timeout_ms) {
    task_alive();
    return net_pkg_tcp_accept(listener, timeout_ms);
}
// A handle from fw_tcp_connect with FW_TCP_TLS is a netpkg.cpp TLS connection;
// the handle says which, so the three calls serve both.
extern "C" int fw_tcp_recv(int conn, void *buf, unsigned cap, uint32_t timeout_ms) {
    if (!ok_w(buf, cap)) return -1;
    task_alive();
    if (net_pkg_is_tls(conn)) return net_pkg_tls_recv(conn, buf, cap, timeout_ms);
    return net_pkg_tcp_recv(conn, buf, cap, timeout_ms);
}
extern "C" int fw_tcp_send(int conn, const void *buf, unsigned len) {
    if (!ok_r(buf, len)) return -1;
    task_alive();
    if (net_pkg_is_tls(conn)) return net_pkg_tls_send(conn, buf, len);
    return net_pkg_tcp_send(conn, buf, len);
}
extern "C" int fw_tcp_close(int handle) {
    task_alive();
    if (net_pkg_is_tls(handle)) return net_pkg_tls_close(handle);
    return net_pkg_tcp_close(handle);
}

// --- API 1.33: outbound connections, UDP, the tunnel (shell/netpkg.cpp) -------------

extern "C" int fw_tcp_connect(const char *host, unsigned port, unsigned flags, uint32_t timeout_ms) {
    bb_note_phase("entered fw_tcp_connect");
    if (!ok_s(host) || (flags & ~FW_TCP_TLS)) return -1;
    task_alive();
    if (flags & FW_TCP_TLS) return net_pkg_tls_connect(host, port, timeout_ms);
    return net_tcp_connect(host, port, timeout_ms);
}
extern "C" int fw_udp_open(unsigned port) {
    task_alive();
    return net_pkg_udp_open(port);
}
extern "C" int fw_udp_send(int h, const FwAddr *to, const void *buf, unsigned len) {
    if (!ok_r(to, sizeof *to) || !ok_r(buf, len)) return -1;
    task_alive();
    return net_pkg_udp_send(h, to->ip, to->port, buf, len);
}
extern "C" int fw_udp_recv(int h, void *buf, unsigned cap, FwAddr *from, uint32_t timeout_ms) {
    if (!ok_w(buf, cap) || !ok_w(from, sizeof *from)) return -1;
    task_alive();
    uint32_t ip = 0;
    uint16_t port = 0;
    int r = net_pkg_udp_recv(h, buf, cap, &ip, &port, timeout_ms);
    if (r >= 0) { from->ip = ip; from->port = port; from->pad = 0; }
    return r;
}
extern "C" int fw_udp_close(int h) {
    task_alive();
    return net_pkg_udp_close(h);
}
extern "C" int fw_tun_open(uint32_t ip, unsigned prefix_len, unsigned mtu) {
    task_alive();
    return net_pkg_tun_open(ip, prefix_len, mtu);
}
extern "C" int fw_tun_read(void *buf, unsigned cap, uint32_t timeout_ms) {
    if (!ok_w(buf, cap)) return -1;
    task_alive();
    return net_pkg_tun_read(buf, cap, timeout_ms);
}
extern "C" int fw_tun_write(const void *pkt, unsigned len) {
    if (!ok_r(pkt, len)) return -1;
    task_alive();
    return net_pkg_tun_write(pkt, len);
}
extern "C" int fw_tun_close(void) {
    task_alive();
    return net_pkg_tun_close();
}
extern "C" int fw_net_ping(const char *host, uint32_t timeout_ms) {
    bb_note_phase("entered fw_net_ping");
    if (!ok_s(host)) return -1;
    task_alive();
    return net_pkg_ping(host, timeout_ms);
}

#if !defined(ESP_PLATFORM)  // SPI, PIO
// --- SPI --------------------------------------------------------------------

static spi_inst_t *spi_of(unsigned bus) {
    if (bus == 0) return spi0;
    if (bus == 1) return spi1;
    return nullptr;
}
static bool g_spi_ready[2];

extern "C" int fw_spi_init(unsigned bus, unsigned sck, unsigned mosi,
                           unsigned miso, unsigned baud) {
    ClockUse _cu;        // clockuse.h
    spi_inst_t *s = spi_of(bus);
    if (!s) return -1;
    if (!fw_gpio_usable(sck) || !fw_gpio_usable(mosi)) return -1;
    // miso is optional: a write-only device (a display, a shift register) has
    // nothing to send back, and demanding a pin for it would waste one.
    if (miso != 0xffffffffu && !fw_gpio_usable(miso)) return -1;
    if (baud == 0) baud = 1000000;

    task_alive();
    int actual = (int)spi_init(s, baud);
    gpio_set_function(sck,  GPIO_FUNC_SPI);
    gpio_set_function(mosi, GPIO_FUNC_SPI);
    if (miso != 0xffffffffu) gpio_set_function(miso, GPIO_FUNC_SPI);
    g_spi_ready[bus] = true;
    return actual;
}

extern "C" int fw_spi_set_baud(unsigned bus, unsigned baud) {
    spi_inst_t *s = spi_of(bus);
    if (!s || !g_spi_ready[bus] || baud == 0) return -1;
    return (int)spi_set_baudrate(s, baud);
}

extern "C" int fw_spi_write(unsigned bus, const void *data, unsigned len) {
    if (!ok_r(data, len)) return -1;
    spi_inst_t *s = spi_of(bus);
    if (!s || !g_spi_ready[bus] || !data) return -1;
    task_alive();
    return spi_write_blocking(s, (const uint8_t *)data, len);
}

extern "C" int fw_spi_read(unsigned bus, void *buf, unsigned len, unsigned char tx_fill) {
    if (!ok_w(buf, len)) return -1;
    spi_inst_t *s = spi_of(bus);
    if (!s || !g_spi_ready[bus] || !buf) return -1;
    task_alive();
    return spi_read_blocking(s, tx_fill, (uint8_t *)buf, len);
}

extern "C" int fw_spi_transfer(unsigned bus, const void *tx, void *rx, unsigned len) {
    if (!ok_r(tx, len) || !ok_w(rx, len)) return -1;
    spi_inst_t *s = spi_of(bus);
    if (!s || !g_spi_ready[bus] || !tx || !rx) return -1;
    task_alive();
    return spi_write_read_blocking(s, (const uint8_t *)tx, (uint8_t *)rx, len);
}

extern "C" int fw_spi_deinit(unsigned bus) {
    spi_inst_t *s = spi_of(bus);
    if (!s || !g_spi_ready[bus]) return -1;
    spi_deinit(s);
    g_spi_ready[bus] = false;
    return 0;
}

// --- PIO --------------------------------------------------------------------
//
// State machines are a fixed, shared resource — 8 on RP2040, 12 on RP2350 —
// so they are handed out through a claim table rather than by letting packages
// pick. Two packages both deciding to use PIO0 SM0 is not something either of
// them could detect.

#if PICO_RP2040
#define PIO_BLOCKS 2
#else
#define PIO_BLOCKS 3
#endif
#define PIO_SMS_PER_BLOCK 4
#define PIO_SLOTS (PIO_BLOCKS * PIO_SMS_PER_BLOCK)

struct PioSlot {
    bool     used;
    PIO      pio;
    uint     sm;
    int      offset;        // where the program was loaded, -1 if none
    uint8_t  prog_len;      // needed to give the instruction memory back
    pio_sm_config cfg;
};
static PioSlot g_pio[PIO_SLOTS];

static PIO pio_block(int i) {
    switch (i) {
        case 0: return pio0;
        case 1: return pio1;
#if !PICO_RP2040
        case 2: return pio2;
#endif
        default: return pio0;
    }
}

static PioSlot *pio_slot(int h) {
    if (h < 0 || h >= PIO_SLOTS || !g_pio[h].used) return nullptr;
    return &g_pio[h];
}

extern "C" unsigned fw_pio_count(void) { return PIO_SLOTS; }

extern "C" unsigned fw_pio_free(void) {
    unsigned n = 0;
    for (int i = 0; i < PIO_SLOTS; i++) if (!g_pio[i].used) n++;
    return n;
}

extern "C" int fw_pio_claim(void) {
    ClockUse _cu;        // clockuse.h: the clock at its base, and held there while this sets up
    for (int i = 0; i < PIO_SLOTS; i++) {
        if (g_pio[i].used) continue;
        PIO p = pio_block(i / PIO_SMS_PER_BLOCK);
        uint sm = (uint)(i % PIO_SMS_PER_BLOCK);
        // Ask the SDK rather than assume: something else in the firmware may
        // already hold this one, and claiming it twice is silent breakage.
        if (pio_sm_is_claimed(p, sm)) continue;
        pio_sm_claim(p, sm);
        g_pio[i].used   = true;
        g_pio[i].pio    = p;
        g_pio[i].sm     = sm;
        g_pio[i].offset = -1;
        g_pio[i].cfg    = pio_get_default_sm_config();
        return i;
    }
    return -1;
}

extern "C" void fw_pio_release(int h) {
    PioSlot *s = pio_slot(h);
    if (!s) return;
    pio_sm_set_enabled(s->pio, s->sm, false);

    // Give the instruction memory back, not just the state machine.
    //
    // There are 32 instruction slots per PIO block and they are the scarcer
    // resource — four state machines share them. Releasing the machine without
    // removing the program leaked those slots, so a package claiming and
    // releasing in a loop would eventually fail to load anything with the state
    // machines all reporting free. The length is kept for exactly this.
    if (s->offset >= 0 && s->prog_len) {
        pio_program pp;
        pp.instructions = nullptr;      // remove only needs origin and length
        pp.length       = s->prog_len;
        pp.origin       = (int8_t)s->offset;
#if !PICO_RP2040
        pp.pio_version  = 0;
        pp.used_gpio_ranges = 0;
#endif
        pio_remove_program(s->pio, &pp, (uint)s->offset);
    }

    pio_sm_unclaim(s->pio, s->sm);
    s->used = false;
    s->offset = -1;
    s->prog_len = 0;
}

extern "C" int fw_pio_load(int h, const unsigned short *prog, unsigned len,
                           unsigned wrap_target, unsigned wrap) {
    PioSlot *s = pio_slot(h);
    if (!s || !prog || len == 0 || len > 32) return -1;
    // The instructions are READ by the firmware, so where they live has to be
    // checked like any other pointer the ABI follows. Without this a package
    // could name flash or a peripheral and have the OS read it on their behalf
    // — havoc handed it 0x10000000 and got a program back.
    if (!ok_r(prog, len * sizeof(prog[0]))) return -1;
    if (wrap >= len || wrap_target >= len) return -1;

    pio_program pp;
    pp.instructions = prog;
    pp.length       = (uint8_t)len;
    pp.origin       = -1;                 // let the SDK place it
#if !PICO_RP2040
    pp.pio_version  = 0;
    pp.used_gpio_ranges = 0;
#endif
    if (!pio_can_add_program(s->pio, &pp)) return -1;
    s->offset   = pio_add_program(s->pio, &pp);
    s->prog_len = (uint8_t)len;
    sm_config_set_wrap(&s->cfg, (uint)(s->offset + wrap_target), (uint)(s->offset + wrap));
    return s->offset;
}

extern "C" int fw_pio_config_pins(int h, unsigned out_base, unsigned out_count,
                                  unsigned set_base, unsigned set_count,
                                  unsigned sideset_base, unsigned sideset_count) {
    PioSlot *s = pio_slot(h);
    if (!s) return -1;
    // Every pin validated the same way the GPIO calls are, and for the same
    // reason: a PIO program driving a pin the radio owns takes the network down.
    if (out_count   && !fw_gpio_usable(out_base))     return -1;
    if (set_count   && !fw_gpio_usable(set_base))     return -1;
    if (sideset_count && !fw_gpio_usable(sideset_base)) return -1;

    if (out_count) {
        for (unsigned i = 0; i < out_count; i++) {
            if (!fw_gpio_usable(out_base + i)) return -1;
            pio_gpio_init(s->pio, out_base + i);
        }
        sm_config_set_out_pins(&s->cfg, out_base, out_count);
        pio_sm_set_consecutive_pindirs(s->pio, s->sm, out_base, out_count, true);
    }
    if (set_count) {
        for (unsigned i = 0; i < set_count; i++) {
            if (!fw_gpio_usable(set_base + i)) return -1;
            pio_gpio_init(s->pio, set_base + i);
        }
        sm_config_set_set_pins(&s->cfg, set_base, set_count);
        pio_sm_set_consecutive_pindirs(s->pio, s->sm, set_base, set_count, true);
    }
    if (sideset_count) {
        for (unsigned i = 0; i < sideset_count; i++) {
            if (!fw_gpio_usable(sideset_base + i)) return -1;
            pio_gpio_init(s->pio, sideset_base + i);
        }
        sm_config_set_sideset_pins(&s->cfg, sideset_base);
    }
    return 0;
}

extern "C" int fw_pio_config_shift(int h, int out_shift_dir, int autopull,
                                   unsigned pull_threshold) {
    PioSlot *s = pio_slot(h);
    if (!s) return -1;
    if (pull_threshold > 32) return -1;
    sm_config_set_out_shift(&s->cfg, out_shift_dir == FW_PIO_SHIFT_RIGHT,
                            autopull != 0, pull_threshold ? pull_threshold : 32);
    return 0;
}

extern "C" int fw_pio_config_clock(int h, unsigned clk_div_x256) {
    PioSlot *s = pio_slot(h);
    if (!s || clk_div_x256 == 0) return -1;
    // 24.8 fixed point, split into the integer and fractional halves the
    // hardware wants. No float crosses the ABI, which matters because the
    // calling convention for one is not the same on both chips.
    uint16_t whole = (uint16_t)(clk_div_x256 >> 8);
    uint8_t  frac  = (uint8_t)(clk_div_x256 & 0xff);
    if (whole == 0 && frac == 0) return -1;
    sm_config_set_clkdiv_int_frac(&s->cfg, whole, frac);
    return 0;
}

extern "C" int fw_pio_start(int h) {
    PioSlot *s = pio_slot(h);
    if (!s || s->offset < 0) return -1;
    pio_sm_init(s->pio, s->sm, (uint)s->offset, &s->cfg);
    pio_sm_set_enabled(s->pio, s->sm, true);
    return 0;
}

extern "C" void fw_pio_stop(int h) {
    PioSlot *s = pio_slot(h);
    if (s) pio_sm_set_enabled(s->pio, s->sm, false);
}

extern "C" int fw_pio_put(int h, unsigned long value, unsigned timeout_us) {
    PioSlot *s = pio_slot(h);
    if (!s) return -1;
    uint32_t start = time_us_32();
    while (pio_sm_is_tx_fifo_full(s->pio, s->sm)) {
        if (time_us_32() - start > timeout_us) return -1;
        // Yield only when the wait is long enough to be worth it. A FIFO with
        // four slots drains in microseconds at any sensible clock, and yielding
        // on every word would cost more than the transfer.
        if (time_us_32() - start > 200) task_yield();
    }
    pio_sm_put(s->pio, s->sm, (uint32_t)value);
    return 0;
}

extern "C" int fw_pio_get(int h, unsigned long *out, unsigned timeout_us) {
    if (!ok_w(out, sizeof(unsigned long))) return -1;
    PioSlot *s = pio_slot(h);
    if (!s || !out) return -1;
    uint32_t start = time_us_32();
    while (pio_sm_is_rx_fifo_empty(s->pio, s->sm)) {
        if (time_us_32() - start > timeout_us) return 0;
        if (time_us_32() - start > 200) task_yield();
    }
    *out = pio_sm_get(s->pio, s->sm);
    return 1;
}
#endif  // !ESP_PLATFORM (SPI, PIO)

extern "C" uint32_t fw_heap_free(void)  { return heap_free(); }
extern "C" uint32_t fw_heap_total(void) { return heap_total(); }

// A checkpoint that survives a hang. Printed output does not: whatever is in the
// USB buffer when the device stops is never delivered, which is why a crash
// report can name the command but not the line. This is recorded in memory the
// reset does not clear, so the last checkpoint reached IS the failing step.
extern "C" void fw_progress(const char *what) {
    if (!ok_s(what)) return; task_alive(); bb_note_phase(what); }

// The biggest single allocation available right now (kernel.h, heap_largest).
// Free bytes do not predict whether the next allocation succeeds; this does.
extern "C" uint32_t fw_heap_largest(void) { return heap_largest(); }

#if !defined(ESP_PLATFORM)  // the compiler runtime
// --- the compiler's runtime -------------------------------------------------
//
// Not "API" in the versioned sense — these are the helpers GCC EMITS CALLS TO
// without being asked. An integer % becomes __aeabi_idivmod, a struct copy
// becomes memcpy, and neither appears anywhere in the package's source. Leaving
// them out meant any package doing arithmetic more complicated than addition
// failed to load with "unresolved symbol", which is exactly what happened to the
// self test.
//
// They are listed separately from the API because they are not a compatibility
// commitment this OS makes — they are the C runtime the compiler assumes exists,
// and adding one is not a MINOR bump.
extern "C" {
// Integer division. Cortex-M0+ has no divide instruction at all, so on RP2040
// even a plain / turns into one of these.
void __aeabi_idiv(void);
void __aeabi_idivmod(void);
void __aeabi_uidiv(void);
void __aeabi_uidivmod(void);
void __aeabi_ldivmod(void);
void __aeabi_uldivmod(void);
// 64-bit arithmetic.
void __aeabi_lmul(void);
void __aeabi_llsl(void);
void __aeabi_llsr(void);
void __aeabi_lasr(void);
// Double-precision soft float. Neither RP2040 nor RP2350 has a double FPU, so
// every `double` operation in a package is one of these — including comparisons
// and the conversions at the edges. The first converted package that did any
// arithmetic at all (calc) needed eleven of them, which is a fair sign that
// leaving them out would have met every later one too.
void __aeabi_dadd(void);
void __aeabi_dsub(void);
void __aeabi_dmul(void);
void __aeabi_ddiv(void);
void __aeabi_dcmpeq(void);
void __aeabi_dcmplt(void);
void __aeabi_dcmple(void);
void __aeabi_dcmpge(void);
void __aeabi_dcmpgt(void);
void __aeabi_dcmpun(void);
void __aeabi_d2iz(void);
void __aeabi_d2uiz(void);
void __aeabi_d2lz(void);
void __aeabi_d2ulz(void);
void __aeabi_i2d(void);
void __aeabi_ui2d(void);
void __aeabi_l2d(void);
void __aeabi_ul2d(void);
// Single precision, for the same reason — a package using float rather than
// double would otherwise hit the identical wall one conversion later.
void __aeabi_fadd(void);
void __aeabi_fsub(void);
void __aeabi_fmul(void);
void __aeabi_fdiv(void);
void __aeabi_fcmpeq(void);
void __aeabi_fcmplt(void);
void __aeabi_fcmple(void);
void __aeabi_fcmpge(void);
void __aeabi_fcmpgt(void);
void __aeabi_f2iz(void);
void __aeabi_i2f(void);
void __aeabi_f2d(void);
void __aeabi_d2f(void);
}
#endif  // !ESP_PLATFORM (the compiler runtime)

// --- the table -------------------------------------------------------------

struct ApiSymbol { const char *name; uint32_t addr; };
#define SYM(fn) { #fn, (uint32_t)(uintptr_t)(void *)&fn }

// --- memory in the swap file (API 1.31) -------------------------------------------------
//
// A package's blocks are held under its image, so a package can reach only its own and
// all of them go when it is unloaded (apps.cpp). shell/swap.cpp has the rest.
int apps_swap_owner(const void *image);
int swap_alloc(uint32_t bytes, int owner);
int swap_free(int h, int owner);
int32_t swap_io(int h, int owner, uint32_t off, void *rbuf, const void *wbuf, uint32_t n);

const void *apps_running_image(void);

// Whose blocks: the package running this command (not app_owner, which is set only
// while a package registers its commands).
static int vm_owner(void) {
    const void *o = apps_running_image();
    return o ? apps_swap_owner(o) : -1;
}
extern "C" int fw_vm_alloc(uint32_t bytes) {
    task_alive();
    if (vm_owner() < 0) return -4;
    return swap_alloc(bytes, vm_owner());
}
extern "C" int fw_vm_free(int h) {
    return vm_owner() < 0 ? 0 : swap_free(h, vm_owner());
}
extern "C" int fw_vm_read(int h, uint32_t off, void *buf, uint32_t n) {
    task_alive();
    if (vm_owner() < 0 || !ok_w(buf, n)) return -1;
    return (int)swap_io(h, vm_owner(), off, buf, nullptr, n);
}
extern "C" int fw_vm_write(int h, uint32_t off, const void *buf, uint32_t n) {
    task_alive();
    if (vm_owner() < 0 || !ok_r(buf, n)) return -1;
    return (int)swap_io(h, vm_owner(), off, nullptr, buf, n);
}

// --- swap, for a meter (API 1.35) --------------------------------------------------------
#include "swap.h"
extern "C" int fw_swap_stats(FwSwapStats *out, uint32_t size) {
    task_alive();
    if (!size) return 0;
    if (size > sizeof(FwSwapStats)) size = sizeof(FwSwapStats);
    if (!ok_w(out, size)) return -1;
    SwapTotals t;
    swap_totals(&t);
    FwSwapStats s;
    memset(&s, 0, sizeof(s));
    s.used_kb = (t.used_bytes + 1023u) / 1024u;
    s.size_kb = t.size_bytes / 1024u;
    s.paged_kb = (t.paged_bytes + 1023u) / 1024u;
    s.page_outs = t.page_outs;
    s.page_ins = t.page_ins;
    s.file_kb = t.file_bytes / 1024u;
    s.file_used_kb = (t.file_used + 1023u) / 1024u;
    s.hits = t.hits;
    s.misses = t.misses;
    s.auto_on = t.auto_on;
    s.file_on = t.file_on;
    memcpy(out, &s, size);
    return (int)size;
}

#if !defined(ESP_PLATFORM)  // the symbol table
static const ApiSymbol kSymbols[] = {
    SYM(fw_printf),
    SYM(fw_millis),
    SYM(fw_malloc),
    SYM(fw_free),
    SYM(fw_log),
    SYM(rpc_register_command),
    // API 1.3
    SYM(fw_task_spawn),
    SYM(fw_task_yield),
    SYM(fw_task_sleep_ms),
    SYM(fw_task_self),
    SYM(fw_task_should_stop),
    SYM(fw_task_kill),
    SYM(fw_cores),
    SYM(fw_file_write),
    SYM(fw_file_read),
    SYM(fw_file_remove),
    SYM(fw_file_exists),
    SYM(fw_mkdir),
    SYM(fw_reg_get),
    SYM(fw_reg_set),
    SYM(fw_reg_get_int),
    SYM(fw_reg_has),
    SYM(fw_reg_save),
    SYM(fw_board),
    SYM(fw_shell_run),
    SYM(fw_cpu_percent),
    SYM(fw_net_rssi),
    SYM(fw_core_id),
    SYM(fw_power_sleep),
    SYM(fw_power_dormant),
    SYM(fw_power_min_sleep_ms),
    SYM(fw_power_source),
    SYM(fw_fb_bytes),
    SYM(fw_fb_fill),
    SYM(fw_fb_pixel),
    SYM(fw_fb_get),
    SYM(fw_fb_hline),
    SYM(fw_fb_vline),
    SYM(fw_fb_line),
    SYM(fw_fb_rect),
    SYM(fw_fb_text),
    SYM(fw_fb_text_width),
    SYM(fw_fb_blit),
    SYM(fw_fb_scroll),
    SYM(fw_pwm_init),
    SYM(fw_pwm_duty),
    SYM(fw_pwm_stop),
    SYM(fw_uart_init),
    SYM(fw_uart_write),
    SYM(fw_uart_read),
    SYM(fw_uart_available),
    SYM(fw_uart_deinit),
    SYM(fw_random),
    SYM(fw_random_bytes),
    SYM(fw_unique_id),
    SYM(fw_sha256),
    SYM(fw_reboot),
    SYM(fw_time_get),
    SYM(fw_net_connected),
    SYM(fw_net_ssid),
    SYM(fw_net_ip),
    SYM(fw_net_scan),
    SYM(fw_net_resolve),
    SYM(fw_http_get),
    SYM(fw_http_download),
    SYM(fw_http_measure),
    SYM(fw_net_ping),
    SYM(fw_file_read_at),
    SYM(fw_file_size),
    SYM(fw_dir_count),
    SYM(fw_dir_entry),
    SYM(fw_storage_roots),
    SYM(fw_tcp_listen),
    SYM(fw_tcp_accept),
    SYM(fw_tcp_recv),
    SYM(fw_tcp_send),
    SYM(fw_tcp_close),
    SYM(fw_spi_init),
    SYM(fw_spi_set_baud),
    SYM(fw_spi_write),
    SYM(fw_spi_read),
    SYM(fw_spi_transfer),
    SYM(fw_spi_deinit),
    SYM(fw_pio_claim),
    SYM(fw_pio_release),
    SYM(fw_pio_load),
    SYM(fw_pio_config_pins),
    SYM(fw_pio_config_shift),
    SYM(fw_pio_config_clock),
    SYM(fw_pio_start),
    SYM(fw_pio_stop),
    SYM(fw_pio_put),
    SYM(fw_pio_get),
    SYM(fw_pio_count),
    SYM(fw_pio_free),
    SYM(fw_gpio_count),
    SYM(fw_gpio_usable),
    SYM(fw_gpio_init),
    SYM(fw_gpio_pull),
    SYM(fw_gpio_put),
    SYM(fw_gpio_get),
    SYM(fw_gpio_watch),
    SYM(fw_gpio_events),
    SYM(fw_adc_init),
    SYM(fw_adc_read),
    SYM(fw_adc_temp_channel),
    SYM(fw_i2c_init),
    SYM(fw_i2c_write),
    SYM(fw_i2c_read),
    SYM(fw_i2c_deinit),
    SYM(fw_clock_hz),
    SYM(fw_micros),
    SYM(fw_busy_wait_us),
    SYM(fw_heap_free),
    SYM(fw_heap_total),
    SYM(fw_heap_largest),
    SYM(fw_progress),
    // API 1.4 — the TUI.
    SYM(fw_tui_begin),
    SYM(fw_tui_end),
    SYM(fw_tui_size),
    SYM(fw_tui_clear),
    SYM(fw_tui_text),
    SYM(fw_tui_box),
    SYM(fw_tui_fill),
    SYM(fw_tui_present),
    SYM(fw_tui_poll),
    SYM(fw_tui_refresh),
    // API 1.22 — a shell command on a task of its own.
    SYM(fw_shell_run_detached),
    SYM(fw_shell_done),

    // The compiler's runtime. See above: emitted, not written.
    SYM(__aeabi_idiv),
    SYM(__aeabi_idivmod),
    SYM(__aeabi_uidiv),
    SYM(__aeabi_uidivmod),
    SYM(__aeabi_ldivmod),
    SYM(__aeabi_uldivmod),
    SYM(__aeabi_lmul),
    SYM(__aeabi_llsl),
    SYM(__aeabi_llsr),
    SYM(__aeabi_lasr),
    SYM(__aeabi_dadd),
    SYM(__aeabi_dsub),
    SYM(__aeabi_dmul),
    SYM(__aeabi_ddiv),
    SYM(__aeabi_dcmpeq),
    SYM(__aeabi_dcmplt),
    SYM(__aeabi_dcmple),
    SYM(__aeabi_dcmpge),
    SYM(__aeabi_dcmpgt),
    SYM(__aeabi_dcmpun),
    SYM(__aeabi_d2iz),
    SYM(__aeabi_d2uiz),
    SYM(__aeabi_d2lz),
    SYM(__aeabi_d2ulz),
    SYM(__aeabi_i2d),
    SYM(__aeabi_ui2d),
    SYM(__aeabi_l2d),
    SYM(__aeabi_ul2d),
    SYM(__aeabi_fadd),
    SYM(__aeabi_fsub),
    SYM(__aeabi_fmul),
    SYM(__aeabi_fdiv),
    SYM(__aeabi_fcmpeq),
    SYM(__aeabi_fcmplt),
    SYM(__aeabi_fcmple),
    SYM(__aeabi_fcmpge),
    SYM(__aeabi_fcmpgt),
    SYM(__aeabi_f2iz),
    SYM(__aeabi_i2f),
    SYM(__aeabi_f2d),
    SYM(__aeabi_d2f),
    SYM(memcpy),
    SYM(memset),
    SYM(memmove),
    SYM(memcmp),
    SYM(strlen),
    SYM(strcmp),
    SYM(strncmp),
    SYM(strcpy),
    SYM(strncpy),
    SYM(strchr),
    SYM(strstr),
    SYM(snprintf),

    // API 1.23 — streamed file operations. THE END OF THE TABLE, not beside the
    // 1.3 file calls, because a package names a firmware function by its INDEX
    // here: that index is baked into the veneers in a package's flash slot at
    // install, so anything but a true append repoints already-installed slot
    // packages — the libc entries above included — at the wrong function. Placed
    // after the whole run, the existing indices do not move and a package built
    // before 1.23 keeps working without a reinstall. Every addition goes here.
    SYM(fw_file_append),
    SYM(fw_file_copy),
    SYM(fw_file_rename),

    // API 1.24 — a package can ask a question. Same rule as above: the end.
    SYM(fw_line_read),

    // API 1.25 — a package can set the clock.
    SYM(fw_time_set),

    // API 1.26 — a scan that keeps every radio.
    SYM(fw_net_scan2),

    // API 1.27 — a contact reader a package can talk to.
    SYM(fw_nfc_select),
    SYM(fw_nfc_exchange),

    // API 1.28 — one HTTP request, as a browser makes them.
    SYM(fw_http_request),

    // API 1.29 — the task list, for a task manager.
    SYM(fw_task_list),

    // API 1.31 — memory in the swap file (`swap`).
    SYM(fw_vm_alloc),
    SYM(fw_vm_free),
    SYM(fw_vm_read),
    SYM(fw_vm_write),

    // API 1.32 — how busy the storage is (`iostat`).
    SYM(fw_storage_io),

    // API 1.33 — outbound connections, UDP and a tunnel interface (netpkg.cpp),
    // for the tailnet package.
    SYM(fw_tcp_connect),
    SYM(fw_udp_open),
    SYM(fw_udp_send),
    SYM(fw_udp_recv),
    SYM(fw_udp_close),
    SYM(fw_tun_open),
    SYM(fw_tun_read),
    SYM(fw_tun_write),
    SYM(fw_tun_close),

    // API 1.35 — swap, for a meter (shell/swap.cpp).
    SYM(fw_swap_stats),
    // 1.36: the display (shell/display.cpp)
    SYM(fw_display_info),
    SYM(fw_display_show),
    SYM(fw_display_release),
    SYM(fw_display_control),
    SYM(fw_display_attach),
    SYM(fw_display_wait),
    SYM(fw_display_detach),
    // 1.37
    SYM(fw_sys_info),
    SYM(fw_pkg_loaded),
    SYM(fw_key_get),
    // 1.38: Bluetooth audio (shell/btaudio.h) and the message bus (core/bus.h)
    SYM(fw_bta_scan),
    SYM(fw_bta_connect),
    SYM(fw_bta_disconnect),
    SYM(fw_bta_play),
    SYM(fw_bta_pause),
    SYM(fw_bta_volume),
    SYM(fw_bta_status),
    SYM(fw_bus_sub),
    SYM(fw_bus_unsub),
    SYM(fw_bus_pub),
    SYM(fw_bus_recv),
    SYM(fw_dns_local_set),
};
static const uint32_t kSymbolCount = sizeof(kSymbols) / sizeof(kSymbols[0]);

uint32_t api_lookup(const char *name) {
    for (uint32_t i = 0; i < kSymbolCount; i++)
        if (strcmp(kSymbols[i].name, name) == 0) return kSymbols[i].addr;
    return 0;
}
uint32_t api_symbol_count(void) { return kSymbolCount; }

// The identity a flash slot records so a later firmware whose table has drifted
// can refuse it. Over the first `count` names, in order, each including its NUL —
// so a reorder or a removal changes the hash while an append past `count` leaves
// it untouched. Reuses pkgslot's CRC-32 so there is one hash in the tree, and the
// commit and open sides call THIS one function, so they cannot disagree.
uint32_t api_abi_prefix_crc(uint32_t count) {
    if (count > kSymbolCount) count = kSymbolCount;
    uint32_t crc = 0;
    for (uint32_t i = 0; i < count; i++)
        crc = pkgslot_crc32(crc, kSymbols[i].name,
                            (uint32_t)strlen(kSymbols[i].name) + 1u);
    return crc;
}

// The same lookup, by INDEX rather than address.
//
// A sandboxed package cannot branch into the firmware at all — flash is not
// reachable from unprivileged code, which is the point — so it names the
// function it wants by its position in this table and asks the supervisor call
// to make the jump. The index has to come from here, because this table is the
// only definition of what that position means.
//
// Returns -1 for a name the firmware does not export, which is the same answer
// api_lookup gives by returning 0: the app is refused at load time rather than
// being allowed to ask for something that does not exist.
int api_index_of(const char *name) {
    for (uint32_t i = 0; i < kSymbolCount; i++)
        if (strcmp(kSymbols[i].name, name) == 0) return (int)i;
    return -1;
}

// And back again. This is the one the supervisor call uses on every entry, so
// the bounds check is the whole security property: an index out of range is a
// package asking for something that is not in the table, and the answer is
// zero rather than whatever happens to follow it in memory.
uint32_t api_addr_at(uint32_t index) {
    if (index >= kSymbolCount) return 0;
    return kSymbols[index].addr;
}
#endif  // !ESP_PLATFORM (the symbol table)

// --- the TUI (API 1.4) ------------------------------------------------------
//
// A package gets the same drawing surface the built-in apps use. The grid lives
// here rather than in the package so the diffing renderer has something stable
// to compare against, and so a package that crashes mid-draw cannot leave the
// terminal in a state nothing can recover.

// --- API 1.37: what the system packages read (top, fetch, settings) -----------
//
// The three commands were built into the shell, reading these straight out of the
// firmware; as packages they ask here. Each is a copy taken at the moment of
// asking, like fw_swap_stats, and the struct carries its size so later firmware
// can add to the end.
#include "imagefeatures.h"
#include "session.h"
#include "users.h"
#include "tips.h"
#include "apps.h"

extern "C" int fw_sys_info(FwSysInfo *out, uint32_t size) {
    task_alive();
    if (!size) return 0;
    if (size > sizeof(FwSysInfo)) size = sizeof(FwSysInfo);
    if (!ok_w(out, size)) return -1;
    FwSysInfo s;
    memset(&s, 0, sizeof(s));
    s.size = sizeof(s);
    snprintf(s.os, sizeof(s.os), "%s", RPC_OS_VERSION);
    snprintf(s.codename, sizeof(s.codename), "%s", RPC_OS_CODENAME);
    snprintf(s.image, sizeof(s.image), "%s", features_standard() ? "standard" : features_variant());
    snprintf(s.user, sizeof(s.user), "%s", session_user());
    s.uptime_s = (uint32_t)(time_us_64() / 1000000ull);
    s.commands = cmd_count();
    s.users = users_count();
    GovStatus g;
    governor_status(&g);
    s.base_mhz = g.base_mhz;
    s.tips = tips_count();
    uint32_t cn = 0;
    s.cached = apps_cache_bytes(&cn);
    s.screen = out_to_screen() ? 1 : 0;
    memcpy(out, &s, size);
    return (int)size;
}

extern "C" int fw_pkg_loaded(FwPkgInfo *out, int max) {
    task_alive();
    if (max <= 0) return 0;
    if (!ok_w(out, (uint32_t)max * sizeof(FwPkgInfo))) return -1;
    int n = 0;
    const char *name; uint32_t bytes; bool in_use;
    for (uint32_t i = 0; n < max && apps_loaded_at(i, &name, &bytes, &in_use); i++) {
        memset(&out[n], 0, sizeof(out[n]));
        snprintf(out[n].name, sizeof(out[n].name), "%s", name);
        out[n].bytes = bytes;
        out[n].in_use = in_use ? 1 : 0;
        n++;
    }
    return n;
}

extern "C" int fw_key_get(void) {
    task_alive();
    return intr_getkey();
}

// --- Bluetooth audio and the message bus (API 1.38) ------------------------------------
//
// The audio calls are shell/btaudio.cpp's functions behind pointer checks. The bus is
// core/bus.cpp, which locks nothing: one lock here around each call (the copies are
// 64 bytes), and a receive that waits does so outside it.

#include "btaudio.h"
#include "bus.h"
#include "lock.h"

extern "C" int fw_bta_scan(FwBtaDevice *out, unsigned max, unsigned seconds) {
    task_alive();
    if (!out || max == 0 || max > 24 || !ok_w(out, max * sizeof(FwBtaDevice))) return -2;
    static_assert(sizeof(FwBtaDevice) == sizeof(BtClassicFound), "the package's device record is the firmware's");
    return bta_scan((BtClassicFound *)out, max, seconds);
}
extern "C" int fw_bta_connect(const uint8_t addr[6]) {
    task_alive();
    if (!ok_r(addr, 6)) return -2;
    return bta_connect(addr);
}
extern "C" int fw_bta_disconnect(void) { task_alive(); return bta_disconnect(); }
extern "C" int fw_bta_play(const char *path) {
    task_alive();
    if (!ok_s(path)) return -2;
    return bta_play(path);
}
extern "C" int fw_bta_pause(void) { task_alive(); return bta_pause(); }
extern "C" int fw_bta_volume(int percent) { task_alive(); return bta_volume(percent); }
extern "C" int fw_bta_status(FwBtaStatus *out, unsigned size) {
    task_alive();
    if (!out || size == 0 || !ok_w(out, size)) return -2;
    static_assert(sizeof(FwBtaStatus) == sizeof(BtaStatus), "the package's status record is the firmware's");
    BtaStatus st;
    int rc = bta_status(&st);
    memcpy(out, &st, size < sizeof(st) ? size : sizeof(st));
    return rc;
}

static RpcLock g_bus_lock;

// A subscription belongs to the package that made it: the image its command runs from.
static const void *bus_owner(void) { return apps_running_image(); }

// A package that unloads takes its subscriptions, and the names it answered for, with it
// (shell/apps.cpp).
void net_pkg_names_drop(const void *owner);          // netpkg.cpp
void api_bus_drop_owner(const void *owner) {
    {
        LockGuard g(&g_bus_lock);
        bus_drop_owner(owner);
    }
    net_pkg_names_drop(owner);
}

// Names a package answers for (MagicDNS): the resolver looks here before a DNS server.
#include "localdns.h"
int net_pkg_names_set(const void *owner, const LdnsEntry *e, unsigned n);   // netpkg.cpp
extern "C" int fw_dns_local_set(const FwDnsName *names, unsigned n) {
    task_alive();
    static_assert(sizeof(FwDnsName) == sizeof(LdnsEntry) && FW_DNS_NAME_MAX == LDNS_NAME_MAX,
                  "the package's record is the firmware's");
    if (n > FW_DNS_LOCAL_MAX || (n && !ok_r(names, n * sizeof(FwDnsName))) || !bus_owner()) return -1;
    return net_pkg_names_set(bus_owner(), (const LdnsEntry *)names, n);
}


extern "C" int fw_bus_sub(const char *pattern) {
    task_alive();
    if (!ok_s(pattern) || !bus_owner()) return BUS_E_ARG;
    LockGuard g(&g_bus_lock);
    return bus_sub(bus_owner(), pattern);
}
extern "C" int fw_bus_unsub(int id) {
    task_alive();
    if (!bus_owner()) return BUS_E_ARG;
    LockGuard g(&g_bus_lock);
    return bus_unsub(bus_owner(), id);
}
extern "C" int fw_bus_pub(const char *topic, const void *data, unsigned len) {
    task_alive();
    if (!ok_s(topic) || len > BUS_MSG_MAX || (len && !ok_r(data, len))) return BUS_E_ARG;
    LockGuard g(&g_bus_lock);
    return bus_pub(topic, data, len);
}
extern "C" int fw_bus_recv(int id, char *topic, void *buf, unsigned cap, uint32_t timeout_ms) {
    task_alive();
    const void *owner = bus_owner();
    if (!owner || (topic && !ok_w(topic, BUS_TOPIC_MAX + 1)) || (cap && !ok_w(buf, cap))) return BUS_E_ARG;
    uint32_t start = task_now_ms();
    for (;;) {
        {
            LockGuard g(&g_bus_lock);
            int n = bus_poll(owner, id, topic, buf, cap);
            if (n != BUS_E_NONE) return n;
        }
        if (timeout_ms == 0 || task_now_ms() - start >= timeout_ms) return BUS_E_NONE;
        task_sleep_ms(5);
        task_alive();
    }
}

// The same calls for `bus` at the shell (shell/buscmd.cpp), under the same lock,
// for an owner the shell names rather than a package's image.
int api_bus_sub_as(const void *owner, const char *pattern) {
    LockGuard g(&g_bus_lock);
    return bus_sub(owner, pattern);
}
int api_bus_unsub_as(const void *owner, int id) {
    LockGuard g(&g_bus_lock);
    return bus_unsub(owner, id);
}
int api_bus_poll_as(const void *owner, int id, char *topic, void *buf, unsigned cap) {
    LockGuard g(&g_bus_lock);
    return bus_poll(owner, id, topic, buf, cap);
}
int api_bus_pub(const char *topic, const void *data, unsigned len) {
    LockGuard g(&g_bus_lock);
    return bus_pub(topic, data, len);
}
int api_bus_list(BusSubInfo *out, int max, BusStats *st) {
    LockGuard g(&g_bus_lock);
    bus_stats(st);
    return bus_list(out, max);
}

#include "tui.h"
#include "tuiterm.h"

// The ABI's FW_KEY_* values are the terminal layer's TuiKey values — fw_tui_poll
// (below) copies e.key across with no translation, so a package receives exactly
// the number tuikey.h produced. That makes these two enums one shared numbering,
// and the header's constants a frozen copy of it. If the TuiKey enum ever grows
// a new key BEFORE one of these, its value shifts and the header goes silently
// wrong — which is precisely how FW_KEY_ESC came to read 279 while a real Escape
// arrived as 282, so nothing quitting on Escape ever quit. These asserts turn
// that back into a build error the day it happens rather than a key that does
// nothing on a device nobody can debug.
static_assert(FW_KEY_UP     == TUI_KEY_UP,     "FW_KEY_UP drifted from TuiKey");
static_assert(FW_KEY_F1     == TUI_KEY_F1,     "FW_KEY_F1 drifted from TuiKey");
static_assert(FW_KEY_F12    == TUI_KEY_F12,    "FW_KEY_F12 drifted from TuiKey");
static_assert(FW_KEY_DOWN   == TUI_KEY_DOWN,   "FW_KEY_DOWN drifted from TuiKey");
static_assert(FW_KEY_LEFT   == TUI_KEY_LEFT,   "FW_KEY_LEFT drifted from TuiKey");
static_assert(FW_KEY_RIGHT  == TUI_KEY_RIGHT,  "FW_KEY_RIGHT drifted from TuiKey");
static_assert(FW_KEY_HOME   == TUI_KEY_HOME,   "FW_KEY_HOME drifted from TuiKey");
static_assert(FW_KEY_END    == TUI_KEY_END,    "FW_KEY_END drifted from TuiKey");
static_assert(FW_KEY_PGUP   == TUI_KEY_PGUP,   "FW_KEY_PGUP drifted from TuiKey");
static_assert(FW_KEY_PGDN   == TUI_KEY_PGDN,   "FW_KEY_PGDN drifted from TuiKey");
static_assert(FW_KEY_INSERT == TUI_KEY_INSERT, "FW_KEY_INSERT drifted from TuiKey");
static_assert(FW_KEY_DELETE == TUI_KEY_DELETE, "FW_KEY_DELETE drifted from TuiKey");
static_assert(FW_KEY_ESC    == TUI_KEY_ESCAPE, "FW_KEY_ESC drifted from TuiKey");

// Allocated while a full-screen app runs, not for the whole uptime. ~12 KB is
// worth having back on a device with 374 KB of usable heap, and a session that
// never opens a TUI should not pay for one.
//
// ONE PER OPEN APP, kept with its terminal's state in tuiterm (tuiterm_app_screen),
// and reached only by the task that opened it. It was one buffer for the device:
// a second app on another terminal, refused by tuiterm_begin, could neither draw
// into the owner's buffer nor free it, and an earlier version of the refusal freed
// it and the app on the first terminal froze mid-session. Now each terminal - the
// console, a remote login, a tab - can have its own app, and a task with none gets
// null here, so every call below is a no-op for it rather than a write into
// somebody else's screen. Older packages that do not check fw_tui_size after a
// refusal still call these and still get nothing.
static TuiScreen *screen(void) {
    TuiScreen **slot = tuiterm_app_screen();
    return slot ? *slot : nullptr;
}

extern "C" void fw_tui_begin(void) {
    task_alive();
    // The terminal first: it is what asks how big the screen is, and it refuses a
    // second full-screen app on the same terminal (the reason is printed; the app
    // learns it from fw_tui_size reporting 0x0).
    tuiterm_begin();
    TuiScreen **slot = tuiterm_app_screen();
    if (!slot) return;
    uint16_t tw = 80, th = 24;
    tuiterm_size(&tw, &th);
    // Sized to this terminal (tui.h, tui_alloc), not the largest grid: 5.8 KB for
    // 80x24 where a fixed grid was 12 KB.
    free(*slot);
    *slot = tui_alloc(tw, th);
    if (!*slot) {
        tuiterm_end();
        uint16_t w = tw, h = th;
        tui_clamp(&w, &h);
        uint32_t need = (uint32_t)w * h * sizeof(TuiCell) + 8;
        out_err("Not enough memory for a full-screen app (%u KB needed%s). 'freeup' shows what is holding it.",
                (unsigned)((need + 1023) / 1024),
                heap_free() >= need ? "; the memory is in smaller pieces, heap fragmented" : "");
    }
}

extern "C" void fw_tui_end(void) {
    task_alive();
    if (!tuiterm_active()) return;          // not this task's screen: nothing of ours to end
    tuiterm_end();                          // and the app screen with it
}

extern "C" void fw_tui_size(int *w, int *h) {
    if (!ok_w(w, sizeof(int)) || !ok_w(h, sizeof(int))) return;
    TuiScreen *sc = screen();
    if (w) *w = sc ? sc->w : 0;
    if (h) *h = sc ? sc->h : 0;
}

extern "C" void fw_tui_clear(void) { task_alive(); if (TuiScreen *sc = screen()) tui_clear(sc); }

extern "C" void fw_tui_text(int x, int y, const char *s, unsigned char attr, unsigned char fg) {
    if (!ok_s(s)) return;
    task_alive();
    if (TuiScreen *sc = screen()) tui_text(sc, x, y, s, attr, fg);
}

extern "C" void fw_tui_box(int x, int y, int w, int h, const char *title,
                           unsigned char attr, unsigned char fg) {
    task_alive();
    // A box may legitimately have no title, so null is allowed — but anything
    // else has to be a string this package can actually see.
    if (title && !ok_s(title)) return;
    if (TuiScreen *sc = screen()) tui_box(sc, x, y, w, h, title, attr, fg);
}

extern "C" void fw_tui_fill(int x, int y, int w, int h, char ch,
                            unsigned char attr, unsigned char fg) {
    task_alive();
    if (TuiScreen *sc = screen()) tui_fill(sc, x, y, w, h, ch, attr, fg);
}

extern "C" void fw_tui_present(void) { task_alive(); if (TuiScreen *sc = screen()) tuiterm_present(sc); }

extern "C" int fw_tui_refresh(void) {
    task_alive();
    TuiScreen *sc = screen();
    if (!sc) return 0;
    bool changed = tuiterm_refresh();
    uint16_t tw = 80, th = 24;
    tuiterm_size(&tw, &th);
    // A terminal made bigger: a screen with room for it, when there is the memory.
    // Without it the old one is kept and tui_resize uses what room it has.
    uint16_t cw = tw, ch = th;
    tui_clamp(&cw, &ch);
    if ((uint32_t)cw * ch > tui_capacity(sc)) {
        TuiScreen *bigger = tui_alloc(tw, th);
        if (bigger) { TuiScreen **slot = tuiterm_app_screen(); free(*slot); *slot = sc = bigger; }
    }
    tui_resize(sc, tw, th);
    return changed ? 1 : 0;
}

// apps.cpp's; these defaults are for builds without it (the host suites).
__attribute__((weak)) int apps_api_minor_of(const void *) { return 0; }
__attribute__((weak)) const void *apps_running_image(void) { return nullptr; }

extern "C" int fw_tui_poll(FwTuiEvent *out) {
    if (!ok_w(out, sizeof(FwTuiEvent))) return 0;
    task_alive();
    if (!out) return 0;
    TuiEvent e;
    if (!tuiterm_poll(&e)) return 0;
    if (e.kind == TUI_EV_RESIZE) {
        // Told only to a package that knows the event (API 1.31 and later), and its
        // screen follows the terminal first, so fw_tui_size already says the new
        // size when it asks. An older package keeps its size, as before.
        if (apps_api_minor_of(apps_running_image()) < 31) return 0;
        TuiScreen **slot = tuiterm_app_screen();
        if (slot && *slot) {
            uint16_t cw = e.x, ch = e.y;
            tui_clamp(&cw, &ch);
            if ((uint32_t)cw * ch > tui_capacity(*slot)) {
                TuiScreen *bigger = tui_alloc(cw, ch);
                if (bigger) { free(*slot); *slot = bigger; }
            }
            tui_resize(*slot, e.x, e.y);
        }
    }
    // Ctrl+C read as a key is also this task's Ctrl+C. Over SSH and in a tab the
    // reader raises the interrupt itself and the app never sees the byte; at the
    // console the byte came through here and stopped nothing, so an app that
    // waits on fw_task_should_stop (tuidemo, every rpc_tui.h dialog) could not
    // be left with Ctrl+C there. Found by the soak: tuidemo held the console.
    // The key is still passed on, for apps that take 3 as "quit" themselves.
    if (e.kind == TUI_EV_KEY && e.key == 3) intr_raise();
    out->kind  = e.kind;
    out->key   = e.key;
    out->mouse = e.mouse;
    out->x = e.x; out->y = e.y;
    out->ctrl = e.ctrl; out->shift = e.shift; out->alt = e.alt;
    return 1;
}
