// The browser simulator's platform: RPCortex itself, compiled to WebAssembly, with a
// page on the other end standing in for the board.
//
//   ./build_shell_sim.sh [out.wasm]       (os/host; the header there says what it needs)
//
// WHAT IS REAL. Everything above the platform seam is the OS's own code, built from
// the same files a board runs (the list is in build_shell_sim.sh): main.cpp's boot,
// kboot, the scheduler (core/task.cpp), littlefs and storage.cpp, the registry and
// the accounts, sudo, the shell's parser, pipes and redirection, every built-in
// command, the line editor, the text editor, help, and the system packages built in
// the way the ESP32-S3 builds them (shell/sysapps_builtin.cpp).
//
// WHAT THIS FILE IS. The layer under it, in the shape os/esp32 gives it: the Pico
// SDK calls the shared code makes, answered from os/esp32/compat's declarations
// (the clock, the console, the watchdog's scratch registers, flash), the
// scheduler's context switch, and the stand-ins for what a browser has none of.
//
//   flash      a 2 MB array behind the filesystem, erased and programmed with NOR
//              rules (a program can only clear bits). Lives as long as the page;
//              `reboot` keeps it, a reload starts again.
//   console    the page's terminal: bytes out through stdout (WASI fd_write), keys
//              in through rpcsim.key().
//   tasks      real ones. Each task's context is a WebAssembly stack suspended with
//              JSPI (JavaScript Promise Integration): task_ctx_switch below hands
//              the page the next context and waits to be resumed. The C stack
//              each task uses is the block task.cpp allocated for it, as on a
//              board, so `ps` reports real high-water marks.
//   memory     the OS's own allocator (heap_rp2.cpp, core/rheap) over an arena the
//              size of a Pico 2 W's heap; malloc is it, as on a board. `mem` and
//              `meminfo` are its figures, and running out fails as it would there.
//   time       the browser's clock. The always-on clock starts at the browser's
//              UTC time, as RPC Studio sets a board's.
//
// Network, radio, USB, the memory card, drivers and firmware updates are absent and
// say so (RPC_SIM_MISSING, imagefeatures.cpp; the stand-ins below).
//
// The demo account is made here at first boot: `demo`, an admin whose password is
// `demo`, printed on the page. It is not a secret and guards nothing; it exists so
// sudo can be tried.
#include "command.h"
#include "out.h"
#include "rpc_pico_compat.h"
#include "task.h"
#include "lock.h"
#include "mpu.h"
#include "sandbox.h"
#include "api.h"
#include "rollback.h"
#include "pkgrepo.h"
#include "httproute.h"
#include "netport.h"
#include "clockuse.h"
#include "update.h"
#include "registry.h"
#include "persist.h"
#include "users.h"
#include "storage.h"
#include "interrupt.h"
#include "civil.h"
#include "../../include/rpc_app.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef SIM_STAMP
#define SIM_STAMP "RPCortex (unstamped build)"
#endif

#define SIM_IMPORT(n) __attribute__((import_module("rpcsim"), import_name(n)))
#define SIM_EXPORT(n) __attribute__((export_name(n)))

// --- what the page provides (js/vela-sim.js) ----------------------------------------
//
// The ones marked SUSPENDS are wrapped in WebAssembly.Suspending on the page: the
// WebAssembly stack that calls them is parked until the promise they return
// settles, and the browser runs in the meantime. Everything else returns at once.
extern "C" {
SIM_IMPORT("now_us")      double   js_now_us(void);
SIM_IMPORT("epoch_ms")    double   js_epoch_ms(void);
SIM_IMPORT("key")         int      js_key(void);                    // a byte, or -1
SIM_IMPORT("wait")        void     js_wait(double us);              // SUSPENDS; a key wakes it
SIM_IMPORT("sleep")       void     js_sleep(double us);             // SUSPENDS; keys do not
SIM_IMPORT("breathe")     void     js_breathe(void);                // SUSPENDS; one turn of the page
SIM_IMPORT("ctx_switch")  void     js_ctx_switch(uint32_t from, uint32_t to);   // SUSPENDS
SIM_IMPORT("ctx_forget")  void     js_ctx_forget(uint32_t handle);
SIM_IMPORT("restart")     void     js_restart(int how);             // does not return
SIM_IMPORT("rand")        uint32_t js_rand(void);
SIM_IMPORT("module_bytes") uint32_t js_module_bytes(void);
SIM_IMPORT("scratch_get") uint32_t js_scratch_get(int i);
SIM_IMPORT("scratch_set") void     js_scratch_set(int i, uint32_t v);
SIM_IMPORT("restarted")   int      js_restarted(void);              // 1 after `reboot`
SIM_IMPORT("tz_minutes")  int      js_tz_minutes(void);             // the browser's offset from UTC
SIM_IMPORT("mute")        void     js_mute(int on);                 // drop console output while on
}

// The console is flushed before every suspension and on every turn of the page,
// not on every byte: stdout is fully buffered (stdio_init_all), and the page can
// only paint between turns anyway.
static void con_out_flush(void) { fflush(stdout); }

// A command that runs a long time while polling for Ctrl+C, or yielding to other
// tasks that are also busy, never gives the browser a turn: every switch is a
// promise settling, and the page does not paint until the queue of those is empty.
// So the page is given a turn every SIM_TURN_US of continuous work.
#define SIM_TURN_US 40000.0
static double g_turn_at;
static void maybe_breathe(void) {
    double now = js_now_us();
    if (now - g_turn_at >= SIM_TURN_US) {
        con_out_flush();
        js_breathe();
        g_turn_at = js_now_us();
    }
}

// --- time ---------------------------------------------------------------------------
uint64_t time_us_64(void) { return (uint64_t)js_now_us(); }
void sleep_us(uint64_t us) { con_out_flush(); js_sleep((double)us); g_turn_at = js_now_us(); }
void sleep_ms(uint32_t ms) { sleep_us((uint64_t)ms * 1000u); }
void busy_wait_us(uint64_t us) {
    if (us >= 1000) { sleep_us(us); return; }
    uint64_t end = time_us_64() + us;
    while (time_us_64() < end) {}
}

// --- the console --------------------------------------------------------------------
static char g_outbuf[8192];
bool stdio_init_all(void) {
    setvbuf(stdout, g_outbuf, _IOFBF, sizeof(g_outbuf));
    setvbuf(stderr, nullptr, _IONBF, 0);
    return true;
}
void stdio_flush(void) { con_out_flush(); }

int getchar_timeout_us(uint32_t timeout_us) {
    int c = js_key();
    if (c >= 0) return c;
    if (timeout_us == 0) { maybe_breathe(); return PICO_ERROR_TIMEOUT; }
    con_out_flush();
    js_wait((double)timeout_us);
    g_turn_at = js_now_us();
    c = js_key();
    return c >= 0 ? c : PICO_ERROR_TIMEOUT;
}

int putchar_raw(int c) { return putchar(c); }

int stdio_get_until(char *buf, int len, absolute_time_t until) {
    int n = 0;
    while (n < len) {
        int c = js_key();
        if (c < 0) {
            if (n || time_us_64() >= until) break;
            con_out_flush();
            js_wait((double)(until - time_us_64()));
            g_turn_at = js_now_us();
            continue;
        }
        buf[n++] = (char)c;
    }
    if (!n) maybe_breathe();
    return n ? n : PICO_ERROR_TIMEOUT;
}

// --- the watchdog's scratch registers, and restarting ----------------------------------
//
// kernel.cpp keeps the boot-strike count and the "this restart was asked for" mark
// in these. The page keeps them across a restart (not across a reload), as the
// chip keeps them across a reset and not a power cut.
static rpc_watchdog_regs_t g_wd;
rpc_watchdog_regs_t *const rpc_watchdog_regs = &g_wd;

static void scratch_load(void) { for (int i = 0; i < 8; i++) g_wd.scratch[i] = js_scratch_get(i); }
static void scratch_save(void) { for (int i = 0; i < 8; i++) js_scratch_set(i, g_wd.scratch[i]); }

void watchdog_reboot(uint32_t, uint32_t, uint32_t) {
    con_out_flush();
    scratch_save();
    js_restart(0);
    while (true) {}
}
void watchdog_enable(uint32_t, bool) {}
void watchdog_update(void) {}
bool watchdog_caused_reboot(void) { return js_restarted() != 0; }
bool rpc_panic_describe(char *, size_t, char *, size_t) { return false; }

// No ROM to restart into. Said, then the board restarts as `reboot` would.
void rom_reset_usb_boot(uint32_t, uint32_t) {
    out_err("There is no boot ROM in the browser simulator, so no BOOTSEL. Restarting instead.");
    watchdog_reboot(0, 0, 10);
}

// --- clocks -----------------------------------------------------------------------
// The figure a Pico 2 runs at. The browser's speed has nothing to do with it; it
// is here so what prints it prints something a board would.
uint32_t clock_get_hz(enum clock_index) { return 150000000u; }

// --- the always-on clock ------------------------------------------------------------
// UTC, kept as an offset from the page's clock so it runs while nothing reads it.
static int64_t g_epoch_base_s;      // the calendar second at g_epoch_at_us
static uint64_t g_epoch_at_us;
static bool g_aon;

static void aon_now(int64_t *secs) {
    *secs = g_epoch_base_s + (int64_t)((time_us_64() - g_epoch_at_us) / 1000000u);
}
bool aon_timer_is_running(void) { return g_aon; }
bool aon_timer_get_time_calendar(struct tm *tm) {
    if (!g_aon) return false;
    int64_t s; aon_now(&s);
    civil_tm(s, tm);
    return true;
}
bool aon_timer_set_time_calendar(const struct tm *tm) {
    struct tm t = *tm;
    g_epoch_base_s = civil_epoch(&t);
    g_epoch_at_us = time_us_64();
    g_aon = true;
    return true;
}
bool aon_timer_start_calendar(const struct tm *tm) {
    // kboot starts the clock with a placeholder when it is not running. Here it is
    // always running from the browser's time, so a placeholder would only set it back.
    if (g_aon) return true;
    return aon_timer_set_time_calendar(tm);
}

extern "C" uint32_t rpc_now_epoch(void) {
    const char *set = reg_get("System.Clock_Set", "false");
    if (!set || set[0] != 't' || !g_aon) return 0;
    int64_t s; aon_now(&s);
    return s <= 0 ? 0 : (uint32_t)s;
}

// --- flash --------------------------------------------------------------------------
//
// Only the filesystem is backed: offsets below it (the firmware) read as erased
// and refuse writes, which is what a write outside the filesystem gets on the
// ESP32 port too. FS_OFFSET is storage.cpp's: the reserve, with no package slots.
#define SIM_FS_OFFSET ((uint32_t)RPC_FW_RESERVE)
#define SIM_FS_BYTES  (PICO_FLASH_SIZE_BYTES - SIM_FS_OFFSET)
// Memory of its own, grown for it, so neither the heap nor the static-memory report
// counts the pretend chip.
static uint8_t *g_fs;
static bool g_flash_ok = true;
static uint8_t *fs_mem(void) {
    if (!g_fs) {
        size_t pages = (SIM_FS_BYTES + 65535u) / 65536u;
        size_t at = __builtin_wasm_memory_grow(0, pages);
        if (at == (size_t)-1) js_restart(2);
        g_fs = (uint8_t *)(at * 65536u);
    }
    return g_fs;
}

static bool in_fs(uint32_t off, size_t len, uint32_t *rel) {
    if (off < SIM_FS_OFFSET || off - SIM_FS_OFFSET > SIM_FS_BYTES ||
        len > SIM_FS_BYTES - (off - SIM_FS_OFFSET)) return false;
    *rel = off - SIM_FS_OFFSET;
    return true;
}
void flash_range_erase(uint32_t off, size_t count) {
    uint32_t r;
    if (!in_fs(off, count, &r) || (off % FLASH_SECTOR_SIZE) || (count % FLASH_SECTOR_SIZE)) {
        g_flash_ok = false; return;
    }
    memset(fs_mem() + r, 0xFF, count);
}
void flash_range_program(uint32_t off, const uint8_t *data, size_t count) {
    uint32_t r;
    if (!in_fs(off, count, &r) || (off % FLASH_PAGE_SIZE)) { g_flash_ok = false; return; }
    // NOR flash: programming can only clear bits. A write over data that was not
    // erased first comes out wrong here exactly as it would on the chip.
    uint8_t *fs = fs_mem();
    for (size_t i = 0; i < count; i++) fs[r + i] &= data[i];
}
int flash_safe_execute(void (*fn)(void *), void *param, uint32_t) {
    g_flash_ok = true;
    fn(param);
    return g_flash_ok ? PICO_OK : PICO_ERROR_GENERIC;
}
bool rpc_flash_read(uint32_t off, void *buf, size_t count) {
    uint32_t r;
    if (!in_fs(off, count, &r)) { memset(buf, 0xFF, count); return off + count <= SIM_FS_OFFSET; }
    memcpy(buf, fs_mem() + r, count);
    return true;
}
// The firmware is this WebAssembly module; its size is what the page downloaded.
uint32_t rpc_firmware_bytes(void) { return js_module_bytes(); }
extern "C" uint32_t rpc_fw_slot_bytes(void) { return SIM_FS_OFFSET / 2; }

// The page saves the filesystem across `reboot` and puts it back before boot.
extern "C" SIM_EXPORT("sim_flash_ptr")  uint32_t sim_flash_ptr(void)  { return (uint32_t)(uintptr_t)fs_mem(); }
extern "C" SIM_EXPORT("sim_flash_size") uint32_t sim_flash_size(void) { return SIM_FS_BYTES; }

// --- interrupts, randomness, identity --------------------------------------------------
uint32_t save_and_disable_interrupts(void) { return 0; }
void restore_interrupts(uint32_t) {}
uint32_t get_rand_32(void) { return js_rand(); }
uint64_t get_rand_64(void) { return ((uint64_t)js_rand() << 32) | js_rand(); }
extern "C" uint32_t rpc_rand32(void) { return js_rand(); }
void pico_get_unique_board_id(pico_unique_board_id_t *id) {
    static const uint8_t k[8] = {'R', 'P', 'C', '-', 'S', 'I', 'M', '1'};
    memcpy(id->id, k, sizeof(k));
}

// --- memory -------------------------------------------------------------------------
//
// The OS's own allocator: os/heap_rp2.cpp, core/rheap over one arena, the way a
// board runs it (heap_arena.S gives it the arena). The C library's allocator is
// replaced outright, as newlib's is on a Pico, so every allocation the OS and the C
// library make lands in it: `mem`, `meminfo` and the largest-block figures are
// rheap's own, and an allocation that does not fit fails as it would on the board.
extern "C" {
struct _reent;
void *_malloc_r(struct _reent *, size_t);
void  _free_r(struct _reent *, void *);
void *_calloc_r(struct _reent *, size_t, size_t);
void *_realloc_r(struct _reent *, void *, size_t);

void *malloc(size_t n) { return _malloc_r(nullptr, n); }
void  free(void *p) { _free_r(nullptr, p); }
void *calloc(size_t a, size_t b) { return _calloc_r(nullptr, a, b); }
void *realloc(void *p, size_t n) { return _realloc_r(nullptr, p, n); }
// rheap's blocks are 8-byte aligned, which is all anything here asks for.
int posix_memalign(void **out, size_t align, size_t n) {
    if (align > 8) return 12;   // ENOMEM
    *out = malloc(n);
    return *out ? 0 : 12;
}
void *aligned_alloc(size_t align, size_t n) { return align > 8 ? nullptr : malloc(n); }
}

// --- the scheduler's seam (core/task.h) ----------------------------------------------
//
// A context is a handle the page knows a suspended WebAssembly stack by: the address
// of a small record at the top of that stack, holding the entry function. The stack
// pointer starts just below it.
//
// task_ctx_switch hands the page the context to run next and waits, suspended,
// until something switches back to this one. The page saves and restores
// WebAssembly's stack pointer (__stack_pointer, exported) on each side. Context 1 is
// the boot stack, which becomes the idle task (main.cpp).
//
// THE ONE PLACE THIS DEPARTS FROM A BOARD ON PURPOSE: the stack a task runs on.
// task.cpp gives each task a block from the heap (8 KB for the shell), sized for
// what the firmware's C library needs. The C library here is wasi-libc (musl), whose
// printf formats a long double, and on wasm32 a long double is 128 bits: its
// printf_core takes 8128 bytes of stack on every call, whatever it prints. On the
// 8 KB block that ran past the bottom on every vsnprintf and silently rewrote the
// heap below it. So each task runs on a stack of SIM_TASK_STACK bytes from memory
// outside the heap instead, and task.cpp's block goes unused: `mem`, `meminfo` and
// the free-heap figures still count it as a board does, while `ps` shows its stack
// column as near zero, since nothing is written there.
#ifndef SIM_TASK_STACK
#define SIM_TASK_STACK (32 * 1024)
#endif
#define SIM_STACK_GAP  4096                 // below each stack, kept painted, checked at every switch
#define SIM_STACK_PAINT 0x5A5A5A5Au
#define SIM_MAX_CTX    48

struct SimCtx {
    TaskEntry entry;
    uint32_t  magic;
    int32_t   slot;                         // the task slot running on it, once it has started
    uint32_t  base;                         // the lowest address of its gap
};
#define SIM_CTX_MAGIC 0x43545853u           // 'SXTC'
static uint32_t g_cur_ctx = 1;

// Every stack ever made, in use or free for the next task. Made by growing the
// memory, a whole number of pages at a time, and never given back: a page cannot be.
static SimCtx  *g_ctxs[SIM_MAX_CTX];
static bool     g_ctx_free[SIM_MAX_CTX];
static unsigned g_nctx;

static SimCtx *ctx_new_stack(void) {
    for (unsigned i = 0; i < g_nctx; i++)
        if (g_ctx_free[i]) { g_ctx_free[i] = false; return g_ctxs[i]; }
    if (g_nctx == SIM_MAX_CTX) return nullptr;
    const uint32_t bytes = SIM_STACK_GAP + SIM_TASK_STACK;
    const uint32_t pages = (bytes + 65535u) / 65536u;
    int32_t old = __builtin_wasm_memory_grow(0, pages);
    if (old < 0) return nullptr;
    uint32_t base = (uint32_t)old * 65536u;
    uint32_t *gap = (uint32_t *)(uintptr_t)base;
    for (uint32_t i = 0; i < SIM_STACK_GAP / 4; i++) gap[i] = SIM_STACK_PAINT;
    SimCtx *c = (SimCtx *)(uintptr_t)((base + bytes - sizeof(SimCtx)) & ~15u);
    c->base = base;
    g_ctxs[g_nctx] = c;
    g_ctx_free[g_nctx] = false;
    g_nctx++;
    return c;
}

// A stack that has been run past its end into the gap below it. Checked at every
// switch, the way task.cpp reads a board's tripwire.
static void ctx_check(uint32_t handle) {
    if (handle == 1) return;
    SimCtx *c = (SimCtx *)(uintptr_t)handle;
    const uint32_t *gap = (const uint32_t *)(uintptr_t)c->base;
    if (gap[SIM_STACK_GAP / 4 - 1] != SIM_STACK_PAINT) {
        fprintf(stderr, "\n*** A task ran past the end of its %u KB stack. The simulator stops here.\n",
                (unsigned)(SIM_TASK_STACK / 1024));
        js_restart(2);
    }
}

extern "C" {
void *task_ctx_init(void *stack_top, TaskEntry entry) {
    (void)stack_top;                        // task.cpp's block: see above
    SimCtx *c = ctx_new_stack();
    if (!c) {
        fprintf(stderr, "\nsim: no memory for another task's stack\n");
        js_restart(2);
    }
    c->entry = entry;
    c->magic = SIM_CTX_MAGIC;
    c->slot = -1;
    // A stack reused for a new task: the page forgets what it kept for the old one.
    js_ctx_forget((uint32_t)(uintptr_t)c);
    return (void *)c;
}

void task_ctx_switch(void **save_sp, void *to_sp, volatile bool *live_out) {
    uint32_t from = g_cur_ctx, to = (uint32_t)(uintptr_t)to_sp;
    *save_sp = (void *)(uintptr_t)from;
    if (live_out) *live_out = false;
    if (to == from) return;
    ctx_check(from);
    con_out_flush();
    g_cur_ctx = to;
    js_ctx_switch(from, to);
    // Resumed: the page put this context's stack pointer back before returning.
    g_cur_ctx = from;
    g_turn_at = js_now_us();
}

// A new context starts here, on its own stack (the page set the pointer to the handle).
SIM_EXPORT("sim_ctx_enter") void sim_ctx_enter(uint32_t handle) {
    SimCtx *c = (SimCtx *)(uintptr_t)handle;
    g_cur_ctx = handle;
    g_turn_at = js_now_us();
    if (c->magic != SIM_CTX_MAGIC) {
        fprintf(stderr, "sim: context %08x is not one task_ctx_init made\n", (unsigned)handle);
        js_restart(2);
    }
    c->slot = task_slot_index();
    c->entry();
}

uint32_t task_now_us(void) { return (uint32_t)time_us_64(); }
uint32_t task_now_ms(void) { return (uint32_t)(time_us_64() / 1000u); }
uint32_t task_core_count(void) { return 1; }
uint32_t task_this_core(void) { return 0; }
unsigned task_irq_save(void) { return 0; }
void task_irq_restore(unsigned) {}

// One core, and no interrupts: nothing for the cross-core lock to guard.
void lock_hw_init(void) {}
void lock_hw_enter(void) {}
void lock_hw_exit(void) {}
unsigned lock_hw_core(void) { return 0; }

// A task slot is reused: what the RP2 build lets go of here that exists in this one.
void apps_task_ended(int slot);
void task_slot_recycled(int slot) {
    apps_task_ended(slot);
    intr_input_task_ended(slot);
    // The task that had this slot has finished and is never switched to again, so
    // its stack can go to the next task.
    for (unsigned i = 0; i < g_nctx; i++)
        if (!g_ctx_free[i] && g_ctxs[i]->slot == slot) {
            g_ctxs[i]->slot = -1;
            g_ctxs[i]->magic = 0;
            g_ctx_free[i] = true;
        }
}

// No watchdog to feed and no timer interrupt to preempt with. A task that never
// yields holds the page until it returns, as it would hold a board until the
// watchdog fired.
void task_watchdog_start(void) {}
void task_watchdog_feed(void) {}
void task_preempt_start(void) {}

// The wait every idle core takes: the browser gets the time, and a key ends it early.
void task_idle_init_core(void) {}
bool task_idle_sleep_on(void) { return true; }
void task_idle_wait_us(uint32_t us, unsigned) {
    con_out_flush();
    js_wait((double)us);
    g_turn_at = js_now_us();
}

// The boot stack (pid 1) is WebAssembly's own, sized by the linker (-z stack-size).
uint32_t task_main_stack_size(void) { return SIM_MAIN_STACK; }
uint32_t task_main_stack_headroom(void) { return SIM_MAIN_STACK / 2; }
void task_main_stack_paint(void) {}
uint32_t task_main_stack_used(void) { return 0; }

void task_stack_overflow(const char *name, uint32_t size) {
    con_out_flush();
    fprintf(stderr, "\r\n*** Task '%s' overflowed its %u-byte stack. The simulator stops here.\r\n",
            name, (unsigned)size);
    js_restart(2);
    while (true) {}
}

// No protection unit.
void task_stack_guard_set(const void *, uint32_t) {}
void task_app_mem_apply(const TaskAppMem *) {}
void mpu_platform_init(void) {}

// No second core.
}

// No ADC: htop and sysmon ask for the chip's temperature, and there is no chip.
extern "C" int fw_adc_init(unsigned) { return -1; }
extern "C" int fw_adc_read(unsigned) { return -1; }
extern "C" unsigned fw_adc_temp_channel(void) { return 0xFFu; }
void task_start_core1(void) {}

// --- what a browser has none of ----------------------------------------------------
//
// The commands exist, as in every image, and say why they cannot run here.
static int sim_missing(int, char **) {
    out_err("%s", RPC_SIM_MISSING);
    return 1;
}

void power_register(void) {
    static const Command c{"power", "sleep, and what the board draws", sim_missing, nullptr, LEVEL_ADMIN};
    cmd_register(&c);
}
void usbdrive_register(void) {
    static const Command c{"download", "swap files with a computer over a USB drive", sim_missing, nullptr};
    cmd_register(&c);
}
void hid_register(void) {
    static const Command chid{"hid", "act as a USB keyboard", sim_missing};
    static const Command cbad{"badusb", "type a DuckyScript file as USB keystrokes", sim_missing};
    static const Command cmode{"usbmode", "which USB function is active", sim_missing};
    cmd_register(&chid);
    cmd_register(&cbad);
    cmd_register(&cmode);
}
// RPC Studio's framed mode (link.cpp) needs a host on the other end of a cable.
bool link_running(void) { return false; }
bool link_in_progress(void) { return false; }
void link_register(void) {
    static const Command c{"link", "framed mode for RPC Studio and host tools", sim_missing, nullptr};
    cmd_register(&c);
}

// Updates replace firmware in flash, and there is no firmware in flash here.
static int sim_no_update(int, char **) {
    out_err("%s", RPC_SIM_MISSING);
    out_multi("  This page always runs the build it was published with.");
    return 1;
}
void update_register(void) {
    static const Command cu{"update", "check for and install OS updates", sim_no_update, nullptr};
    static const Command cr{"rollback", "go back to the firmware before the last update", sim_no_update,
                            nullptr, LEVEL_ADMIN};
    cmd_register(&cu);
    cmd_register(&cr);
}
void update_report_boot(void) {}
void update_pending_apply(void) {}
bool rollback_read(RollbackInfo *) { return false; }
bool rollback_try_at_boot(void) { return false; }

// No clock or power control: the browser decides how fast this runs.
uint32_t clock_base_hz(void) { return clock_get_hz(clk_sys); }
bool clock_set_base_mhz(unsigned) { return false; }
void governor_status(GovStatus *out) {
    unsigned mhz = clock_get_hz(clk_sys) / 1000000u;
    out->mode = "off";
    out->why = "the browser simulator";
    out->holder = nullptr;
    out->base_mhz = out->floor_mhz = out->cur_mhz = mhz;
    out->changes = 0;
}
void governor_boost(void) {}
int power_source(void) { return -1; }
extern "C" int fw_power_source(void) { return 0; }   // FW_POWER_UNKNOWN

extern "C" void usb_task_start(void) {}
extern "C" void fault_stack_init(void) {}
extern "C" uint32_t fault_stack_used(int) { return 0; }
extern "C" uint32_t fault_stack_size(void) { return 0; }
extern "C" bool fault_stack_overflowed(int) { return false; }
extern "C" int fault_report_contained(void) { return 0; }

// The network bridge reaches the internet through a computer on the USB cable.
bool bridge_available(void) { return false; }
bool bridge_transport_get(HttpTransport *) { return false; }
const char *bridge_last_detail(void) { return ""; }
void bridge_no_route(void) {
    out_err("No network in the browser simulator. On a board this goes out over Wi-Fi, or");
    out_multi("  through RPC Studio on the computer it is plugged into.");
}
bool netport_transport_get(HttpTransport *) { return false; }
const char *netport_last_detail(void) { return ""; }
bool bridge_offered(void) { return false; }
bool bridge_set_offer(bool) { return false; }
void bridge_start(void) {}
void netport_withdraw(void) {}

// Native packages are ARM code, and there is no ARM here: no symbol table, so
// apps.cpp refuses one before anything could jump into it.
uint32_t api_lookup(const char *) { return 0; }
uint32_t api_symbol_count(void) { return 0; }
uint32_t api_abi_prefix_crc(uint32_t) { return 0; }
int      api_index_of(const char *) { return -1; }
uint32_t api_addr_at(uint32_t) { return 0; }

bool sandbox_supported(void) { return false; }
int sandbox_enter(void *, int, void *, void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {
    return -1;
}
extern "C" bool sandbox_guard_stack(int, void **, unsigned *) { return false; }
bool sandbox_in_package(void) { return false; }
void sandbox_counts(uint32_t *calls, uint32_t *refused) {
    if (calls) *calls = 0;
    if (refused) *refused = 0;
}
extern "C" bool sandbox_took_call_back(void) { return false; }
extern "C" bool mpu_report(unsigned, MpuReport *out) {
    if (out) memset(out, 0, sizeof(*out));
    return false;
}

// --- the first boot -------------------------------------------------------------------
//
// A board's first boot asks its first-run questions (session.cpp). The simulator
// starts instead from flash prepared the way a board is after them, written before
// the OS boots so that its boot reads it like any other: a `demo` account that logs
// in by itself (System.Autonomous, the OS's own unattended mode), the browser's
// clock and time zone, and a home folder with something in it.
static void seed_file(const char *path, const char *text) {
    bool dir; uint32_t size;
    if (storage_stat(path, &dir, &size)) return;
    storage_write_file(path, (const uint8_t *)text, (uint32_t)strlen(text));
}

static void seed_first_boot(void) {
    js_mute(1);                         // "formatting...": not the OS's boot, so not shown
    storage_init(true);
    static const char *const dirs[] = { "/os", "/os/pkg", "/etc", "/home", "/tmp", "/usb" };
    for (const char *d : dirs) storage_mkdir(d);

    users_add("demo", "demo", /*admin*/true, /*nopass*/false);
    users_add("guest", nullptr, /*admin*/false, /*nopass*/true);
    reg_set("System.Setup", "true");
    reg_set("System.Autonomous", "demo");
    reg_set("System.Owner", "Browser visitor");
    reg_set("System.Clock_Set", "true");
    int tz = js_tz_minutes();
    if (tz % 60 == 0 && tz / 60 >= -12 && tz / 60 <= 14) {
        char v[8];
        snprintf(v, sizeof(v), "%d", tz / 60);
        reg_set("System.TZ_Offset", v);
    }

    storage_mkdir("/home/demo");
    storage_mkdir("/home/guest");
    storage_mkdir("/home/demo/notes");
    storage_mkdir("/home/demo/scripts");
    // Fifty columns at most, so it reads whole on a phone.
    seed_file("/home/demo/welcome.txt",
        "Welcome to RPCortex, running in your browser.\n"
        "\n"
        "This is the real shell, compiled to WebAssembly\n"
        "from the same source a Pico runs. Your files\n"
        "live on a pretend flash chip for as long as this\n"
        "tab stays open. This folder is /home/demo, and\n"
        "'cd' on its own brings you back. Things to try:\n"
        "\n"
        "  help                every command, by topic\n"
        "  ls -l               what is in this folder\n"
        "  cat notes/todo.txt  read a file\n"
        "  edit notes/todo.txt Ctrl+S saves, Ctrl+X exits\n"
        "  sysinfo             what the OS thinks it is on\n"
        "  fetch               the same, with a logo\n"
        "  htop                tasks and memory (q quits)\n"
        "  scripts/hello.rps   run a script\n"
        "  ls / | grep o       pipes work\n"
        "  sudo whoami         the password is demo\n"
        "\n"
        "Wi-Fi, Bluetooth, USB and updates need a real\n"
        "board, and say so here.\n");
    seed_file("/home/demo/notes/todo.txt",
        "- try the editor\n"
        "- make a folder with mkdir\n"
        "- write a script and run it\n"
        "- flash a real board from the Get page\n");
    seed_file("/home/demo/notes/pins.txt",
        "Pico 2 W, the pins I keep reaching for\n"
        "\n"
        "GP0  UART0 TX\n"
        "GP1  UART0 RX\n"
        "GP4  I2C0 SDA\n"
        "GP5  I2C0 SCL\n"
        "LED  GP25 on a Pico 2; on a 2 W it hangs off the radio chip\n");
    seed_file("/home/demo/scripts/hello.rps",
        "# A script: shell commands, one per line, with set, if/else/end, while,\n"
        "# capture and prompt ('script' alone lists them).\n"
        "echo Hello from a script.\n"
        "set n 3\n"
        "while gt $n 0\n"
        "  echo Counting down: $n\n"
        "  dec n\n"
        "end\n"
        "capture who whoami\n"
        "echo Done, $who.\n");
    persist_save_users();
    persist_save_registry();
    // Forget it all again: kboot mounts and reads it back as on any other boot.
    reg_clear();
    users_clear();
    fflush(stdout);
    js_mute(0);
}

void power_apply_settings(void) {}

// main.cpp calls this once the built-in commands are registered, just before the
// shell starts: the packages the simulator builds in beyond the system ones
// (shellsim_apps.cpp) register their commands here.
void sim_apps_load(void);
void governor_start(void) { sim_apps_load(); }

// --- the way in ---------------------------------------------------------------------
int rpc_main(void);      // main.cpp's main(), renamed by the build

extern "C" SIM_EXPORT("sim_stamp") const char *sim_stamp(void) { return SIM_STAMP; }

// The heap's own consistency check, for a test or a bug hunt from the browser's
// console: null when the heap is sound, else what is wrong with it.
const char *heap_check(void);
extern "C" SIM_EXPORT("sim_heap_check") const char *sim_heap_check(void) { return heap_check(); }

extern "C" SIM_EXPORT("sim_main") int sim_main(void) {
    // A fresh page is a chip straight from the factory: erased. After `reboot` the
    // page has already put the filesystem back (sim_flash_ptr).
    scratch_load();
    // The always-on clock, from the page: UTC, as RPC Studio sets a board's.
    g_epoch_base_s = (int64_t)js_epoch_ms() / 1000;
    g_epoch_at_us = time_us_64();
    g_aon = true;
    g_turn_at = js_now_us();
    if (!js_restarted()) {
        memset(fs_mem(), 0xFF, SIM_FS_BYTES);
        seed_first_boot();
    }
    return rpc_main();
}
