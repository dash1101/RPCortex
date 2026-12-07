// The scheduler's platform seam on the ESP32-S3: each OS task is a FreeRTOS
// task, and exactly one of them runs at a time.
//
// core/task.cpp decides WHAT runs; this file only has to make "switch from this
// context to that one" happen. On the RP2 that is a few instructions of
// assembly (task_switch.S). On Xtensa a hand-written switch has to deal with the
// windowed register file, and getting it subtly wrong corrupts a frame long
// after the switch. So the first port does not write one.
//
// THE BATON. Every context is a FreeRTOS task blocked on its own binary
// semaphore. task_ctx_switch gives the next context's semaphore and takes its
// own: the caller stops, the other starts, and only one of them is ever ready.
// That is the cooperative scheduler task.cpp already is, carried by FreeRTOS
// instead of by a stack-pointer swap. pid 1 (boot, then idle) is app_main's own
// task, adopted the first time it switches out.
//
// All OS tasks are pinned to core 0 at one priority, above the idle task. The
// scheduler's own view is one core (task_core_count): core 1 is left to ESP-IDF,
// which is where the Wi-Fi stack can go later.
//
// What this costs, and what is not here yet:
//
//   * Each task's stack is its FreeRTOS stack, allocated here (TASK_STACK_ESP32,
//     internal RAM), NOT the block task.cpp allocated and painted. That block is
//     still allocated, and unused; so `ps` reports no stack use for spawned
//     tasks, and task.cpp's paint tripwire cannot fire. FreeRTOS's own overflow
//     check (the canary, CONFIG_FREERTOS_CHECK_STACKOVERFLOW) is what guards a
//     stack here. Xtensa frames are larger than Cortex-M ones, which is why the
//     size is not the one task.cpp asked for.
//   * No preemption: a task that never yields is stopped by the watchdog (16 s,
//     as on the Picos), not taken off the core. ESP32.md, step 8.
//   * No memory protection: the guard and package-region hooks do nothing.
#include "task.h"
#include "blackbox.h"
#include "out.h"
#include "logring.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_task_wdt.h"
#include "esp_system.h"

#include "rpc_pico_compat.h"

// Every OS task's FreeRTOS stack. The shell's chain (read_line, the pipeline, a
// command, printf) is the deepest; one size for all keeps the bring-up simple.
#define TASK_STACK_ESP32 (16 * 1024)
#define TASK_PRIO        1          // above the idle task (0)
#define TASK_CORE        0          // where app_main runs, and so pid 1
#define TLS_INDEX        1          // 0 belongs to ESP-IDF's pthread layer

struct Ctx {
    TaskHandle_t      handle;
    SemaphoreHandle_t go;
    StaticSemaphore_t go_buf;
    StaticTask_t      tcb;          // outside the stack: deleted after it is freed
    StackType_t      *stack;        // null for the adopted app_main task
    TaskEntry         entry;
    int               slot;         // task.cpp's slot, once the task has started
    Ctx              *next;         // every context, for task_slot_recycled
};

static Ctx *g_ctxs;

// The context the calling FreeRTOS task belongs to, made on first use for
// app_main (pid 1), which was not created here.
static Ctx *self_ctx(void) {
    Ctx *c = (Ctx *)pvTaskGetThreadLocalStoragePointer(nullptr, TLS_INDEX);
    if (c) return c;
    c = (Ctx *)calloc(1, sizeof(Ctx));
    if (!c) abort();
    c->handle = xTaskGetCurrentTaskHandle();
    c->go     = xSemaphoreCreateBinaryStatic(&c->go_buf);
    c->slot   = -1;
    vTaskSetThreadLocalStoragePointer(nullptr, TLS_INDEX, c);
    c->next = g_ctxs; g_ctxs = c;
    return c;
}

static void ctx_main(void *arg) {
    Ctx *c = (Ctx *)arg;
    vTaskSetThreadLocalStoragePointer(nullptr, TLS_INDEX, c);
    xSemaphoreTake(c->go, portMAX_DELAY);       // until the scheduler picks it
    c->slot = task_slot_index();                // task.cpp has made it current
    c->entry();                                 // task_trampoline: never returns
    for (;;) vTaskSuspend(nullptr);
}

extern "C" void *task_ctx_init(void *stack_top, TaskEntry entry) {
    (void)stack_top;
    Ctx *c = (Ctx *)heap_caps_calloc(1, sizeof(Ctx), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    StackType_t *stack = (StackType_t *)heap_caps_malloc(TASK_STACK_ESP32,
                                                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!c || !stack) {
        // The chip's own RAM is what runs out here (ESP32.md, step 4), and in
        // pieces: tens of KB can be free with no 16 KB block among them. The
        // spawn fails, as when the heap is short on a Pico (task.cpp checks for
        // null on this platform), and the caller says so: an SSH login answers
        // "cannot start another session". Logged with what was left.
        log_addf(LOG_K_WARN, "task: no room for a %u KB stack: %u KB free in the chip's RAM, largest %u",
                 (unsigned)(TASK_STACK_ESP32 / 1024),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        free(c);
        free(stack);
        return nullptr;
    }
    c->go    = xSemaphoreCreateBinaryStatic(&c->go_buf);
    c->stack = stack;
    c->entry = entry;
    c->slot  = -1;
    c->handle = xTaskCreateStaticPinnedToCore(ctx_main, "rpc", TASK_STACK_ESP32 / sizeof(StackType_t),
                                              c, TASK_PRIO, stack, &c->tcb, TASK_CORE);
    c->next = g_ctxs; g_ctxs = c;
    return c;
}

extern "C" void task_ctx_switch(void **save_sp, void *to_sp, volatile bool *live_out) {
    Ctx *me = self_ctx();
    Ctx *to = (Ctx *)to_sp;
    *save_sp = me;
    if (live_out) *live_out = false;
    xSemaphoreGive(to->go);
    xSemaphoreTake(me->go, portMAX_DELAY);
}

// A finished task's FreeRTOS task is still blocked in task_ctx_switch, on a
// semaphore nobody will give. Its slot being recycled is the moment it can be
// deleted: task.cpp has already freed the stack it was given, and this one goes
// with the FreeRTOS task.
extern "C" void apps_task_ended(int slot);
extern "C" void net_tcp_task_ended(int slot);
extern "C" void netpkg_task_ended(int slot);
void intr_input_task_ended(int slot);

extern "C" void task_slot_recycled(int slot) {
    apps_task_ended(slot);
    net_tcp_task_ended(slot);
    netpkg_task_ended(slot);
    intr_input_task_ended(slot);

    Ctx *self = (Ctx *)pvTaskGetThreadLocalStoragePointer(nullptr, TLS_INDEX);
    for (Ctx **pp = &g_ctxs; *pp; pp = &(*pp)->next) {
        Ctx *c = *pp;
        if (c->slot != slot || c == self || !c->stack) continue;
        *pp = c->next;
        vTaskDelete(c->handle);
        heap_caps_free(c->stack);
        heap_caps_free(c);
        break;
    }
}

// The scheduler masks interrupts around a switch so the RP2's protection unit
// cannot be caught half-programmed. There is no protection unit here, and a
// FreeRTOS task must not block on a semaphore with interrupts masked, so these
// do nothing.
extern "C" unsigned task_irq_save(void) { return 0; }
extern "C" void task_irq_restore(unsigned) {}

extern "C" uint32_t task_now_us(void) { return (uint32_t)esp_timer_get_time(); }
extern "C" uint32_t task_now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

// --- the watchdog -------------------------------------------------------------
//
// ESP-IDF's task watchdog, with the OS as one "user" of it, fed from the
// scheduler as the RP2's hardware watchdog is. Its idle-task check is off for
// core 0 (sdkconfig.defaults): the OS's tasks sit above the idle task there, so
// a busy device starves it by design, and that is not a hang.
#define WATCHDOG_MS 16000
static esp_task_wdt_user_handle_t g_wd;

extern "C" void task_watchdog_start(void) {
    esp_task_wdt_config_t cfg = {};
    cfg.timeout_ms     = WATCHDOG_MS;
    cfg.idle_core_mask = 0;
    cfg.trigger_panic  = true;
    esp_task_wdt_reconfigure(&cfg);
    if (esp_task_wdt_add_user("rpcortex", &g_wd) != ESP_OK) g_wd = nullptr;
}

extern "C" void task_watchdog_feed(void) {
    if (g_wd) esp_task_wdt_reset_user(g_wd);
}

// No preemption tick yet (ESP32.md, step 8).
extern "C" void task_preempt_start(void) {}

// --- idle ---------------------------------------------------------------------
//
// A real block, so FreeRTOS's idle task and anything ESP-IDF runs on core 0 get
// the time. CONFIG_FREERTOS_HZ is 1000, so one tick is a millisecond; a wait
// shorter than that spins instead of rounding down to no wait at all.
static bool     g_idle_sleep = true;
static unsigned g_idle_mask  = 7;

extern "C" void task_idle_init_core(void) {}
extern "C" void task_idle_sleep_set(bool on) { g_idle_sleep = on; }
extern "C" bool task_idle_sleep_on(void) { return g_idle_sleep; }
extern "C" unsigned task_idle_cores(void) { return 1; }
extern "C" void task_idle_sleep_mask(unsigned mask) { g_idle_mask = mask; }

extern "C" void task_idle_wait_us(uint32_t us, unsigned site) {
    if (us >= 1000 && g_idle_sleep && (g_idle_mask & (1u << site))) {
        vTaskDelay(pdMS_TO_TICKS(us / 1000));
        return;
    }
    esp_rom_delay_us(us < 200 ? us : 200);
}

// --- pid 1's stack (app_main's) ----------------------------------------------
extern "C" uint32_t task_main_stack_size(void) { return CONFIG_ESP_MAIN_TASK_STACK_SIZE; }

extern "C" uint32_t task_main_stack_headroom(void) {
    // From the stack's low end, which FreeRTOS knows, to where this frame is.
    uint8_t *floor = (uint8_t *)xTaskGetStackStart(nullptr);
    uint8_t *sp = (uint8_t *)esp_cpu_get_sp();
    return sp > floor ? (uint32_t)(sp - floor) : 0;
}

// FreeRTOS fills every stack with a pattern when it creates the task, so its
// high-water mark is the measurement the RP2 paints for.
extern "C" void task_main_stack_paint(void) {}
extern "C" uint32_t task_main_stack_used(void) {
    uint32_t left = (uint32_t)uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t);
    uint32_t size = task_main_stack_size();
    return left < size ? size - left : 0;
}

extern "C" void task_stack_overflow(const char *name, uint32_t size) {
    out_panic_mode();
    printf("\n");
    out_fatal("STACK OVERFLOW in task '%s'", name ? name : "?");
    out_multi("   It used more than its %u byte stack. Rebooting.", (unsigned)size);
    log_addf(LOG_K_ERR, "stack overflow in '%s' (%u bytes)", name ? name : "?",
             (unsigned)size);
    fflush(stdout);
    watchdog_reboot(0, 0, 0);
    while (true) {}
}

// --- cores --------------------------------------------------------------------
extern "C" uint32_t task_this_core(void) { return 0; }
extern "C" uint32_t task_core_count(void) { return 1; }
// One core for the OS (above): nothing to start.
void task_start_core1(void) {}

// --- the cross-core lock --------------------------------------------------------
//
// Only the task holding the baton runs OS code, and no interrupt handler here
// touches the scheduler's tables, so there is nothing for this lock to exclude.
// The double-take check is kept: on the RP2 that is a silent hang, and code that
// does it is wrong on every platform.
static bool g_hw_held;

extern "C" void lock_hw_init(void) {}
extern "C" unsigned lock_hw_core(void) { return 0; }
extern "C" void lock_hw_enter(void) {
    if (g_hw_held) {
        bb_note_phase("hw lock taken twice - deadlock");
        bb_note_hw_twice(0, (uint32_t)(uintptr_t)__builtin_return_address(0));
    }
    g_hw_held = true;
}
extern "C" void lock_hw_exit(void) { g_hw_held = false; }

uint32_t log_slot_claim(uint32_t *head, uint32_t *count, uint32_t *dropped, uint32_t lines) {
    uint32_t at = *head;
    *head = (at + 1) % lines;
    if (*count < lines) (*count)++;
    else                (*dropped)++;
    return at;
}

// --- memory protection: none yet (ESP32.md, step 8) ----------------------------
extern "C" void task_stack_guard_set(const void *, uint32_t) {}
extern "C" void task_app_mem_apply(const TaskAppMem *) {}
extern "C" void mpu_platform_init(void) {}
