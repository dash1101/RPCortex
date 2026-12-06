// The calls compat/rpc_pico_compat.h declares, answered by ESP-IDF, plus the two
// seams platform_rp2.cpp provides on the Picos (rpc_rand32, rpc_now_epoch).
#include "rpc_pico_compat.h"
#include "registry.h"

#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "esp_random.h"
#include "esp_mac.h"
#include "esp_partition.h"
#include "esp_ota_ops.h"
#include "esp_image_format.h"
#include "bootloader_random.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "soc/rtc_cntl_reg.h"
#include "esp_debug_helpers.h"
#include "esp_private/panic_internal.h"
#include "esp_cpu_utils.h"
#include "xtensa_context.h"

#define CONSOLE UART_NUM_0

// --- time -------------------------------------------------------------------

uint64_t time_us_64(void) { return (uint64_t)esp_timer_get_time(); }

void sleep_us(uint64_t us) {
    if (us >= 1000) vTaskDelay(pdMS_TO_TICKS((uint32_t)(us / 1000)));
    esp_rom_delay_us((uint32_t)(us % 1000));
}

void sleep_ms(uint32_t ms) { if (ms) vTaskDelay(pdMS_TO_TICKS(ms)); }

void busy_wait_us(uint64_t us) {
    while (us > 1000000) { esp_rom_delay_us(1000000); us -= 1000000; }
    esp_rom_delay_us((uint32_t)us);
}

// --- the console --------------------------------------------------------------
//
// UART0 with the driver installed and stdio routed through it, so printf and the
// key reader below share one driver. Keys are read from the driver directly:
// the line editor wants the bytes as typed, with no CR->LF translation.
//
// The receive buffer holds two whole link D lines (LINK_PUT_WINDOW of them,
// 1027 bytes each, linkreq.h) and then some: there is no flow control on this
// port, so what the host sends while the shell is busy writing flash has to fit
// here. The driver's interrupt runs during flash writes (CONFIG_UART_ISR_IN_IRAM
// in sdkconfig.defaults), which is what keeps the 128-byte FIFO from overflowing.
#define CONSOLE_RX_BUF 4096
static bool g_console_up;

bool stdio_init_all(void) {
    if (g_console_up) return true;
    if (uart_driver_install(CONSOLE, CONSOLE_RX_BUF, 0, 0, nullptr, 0) != ESP_OK) return false;
    uart_vfs_dev_use_driver(CONSOLE);
    // Unbuffered, as the Pico SDK's stdio is: a prompt or an echoed key does not
    // end in a newline, and the shell does not flush after every one of them.
    // newlib still formats a whole printf before writing it (__sbprintf).
    setvbuf(stdout, nullptr, _IONBF, 0);
    g_console_up = true;
    return true;
}

void stdio_flush(void) { fflush(stdout); }

int getchar_timeout_us(uint32_t timeout_us) {
    uint8_t c;
    TickType_t ticks = timeout_us ? pdMS_TO_TICKS((timeout_us + 999) / 1000) : 0;
    return uart_read_bytes(CONSOLE, &c, 1, ticks) == 1 ? (int)c : PICO_ERROR_TIMEOUT;
}

int putchar_raw(int c) {
    // Past anything printf still holds, so the order on the wire is the order
    // it was written in.
    fflush(stdout);
    char b = (char)c;
    uart_write_bytes(CONSOLE, &b, 1);
    return c;
}

int stdio_get_until(char *buf, int len, absolute_time_t until) {
    (void)until;                           // only ever called with "now"
    int n = uart_read_bytes(CONSOLE, buf, (uint32_t)len, 0);
    return n > 0 ? n : PICO_ERROR_TIMEOUT;
}

// --- the watchdog's scratch registers ----------------------------------------
//
// RTC memory the startup code leaves alone: it keeps its contents through
// esp_restart, a panic and a watchdog reset, and holds garbage after power-on,
// which rpc_platform_early_init clears. Exactly the RP2 scratch registers'
// lifetime, which is what kernel.cpp's boot-strike count relies on.
static RTC_NOINIT_ATTR rpc_watchdog_regs_t g_wd_regs;
// Whether the clock has been set since the last cold start (see the clock below).
#define AON_MAGIC 0x414f4e31u            // 'AON1'
static RTC_NOINIT_ATTR uint32_t g_aon_magic;
rpc_watchdog_regs_t *const rpc_watchdog_regs = &g_wd_regs;
// The last panic, for the boot after it (rpc_panic_describe, below).
#define PANIC_MAGIC 0x50414e31u          // 'PAN1'
#define PANIC_BT    8
struct PanicNote {
    uint32_t magic;
    uint32_t core;
    uint32_t pc, vaddr, cause;
    uint32_t aborted;                    // abort() or an assert: `what` says where
    uint32_t bt[PANIC_BT];
    uint32_t nbt;
    char     what[96];
};
static RTC_NOINIT_ATTR PanicNote g_panic;

static bool reset_was_cold(esp_reset_reason_t r) {
    return r == ESP_RST_POWERON || r == ESP_RST_BROWNOUT || r == ESP_RST_UNKNOWN ||
           r == ESP_RST_EXT || r == ESP_RST_JTAG;
}

extern "C" void rpc_platform_early_init(void) {
    if (reset_was_cold(esp_reset_reason())) {
        memset((void *)&g_wd_regs, 0, sizeof(g_wd_regs));
        g_aon_magic = 0;
        g_panic.magic = 0;
    }
    // The hardware random number generator is only truly random while an
    // entropy source runs: the radio, or (with no radio up) the one the
    // bootloader uses. Nothing uses the ADC yet, so it stays on. The Wi-Fi port
    // must turn it off first (bootloader_random_disable) - ESP32.md, step 5.
    bootloader_random_enable();
}

// Every deliberate restart, as on the Picos: the console is drained first, so
// the last line before a reboot is not lost in the UART's FIFO.
void watchdog_reboot(uint32_t, uint32_t, uint32_t delay_ms) {
    fflush(stdout);
    if (g_console_up) uart_wait_tx_done(CONSOLE, pdMS_TO_TICKS(200));
    if (delay_ms) esp_rom_delay_us(delay_ms * 1000);
    esp_restart();
}

// The OS's watchdog is the task watchdog (task_esp32.cpp); these two are only
// for code that calls the SDK's names directly.
extern "C" void task_watchdog_start(void);
extern "C" void task_watchdog_feed(void);
void watchdog_enable(uint32_t, bool) { task_watchdog_start(); }
void watchdog_update(void) { task_watchdog_feed(); }

// "The watchdog restarted the chip" on the Pico covers every restart that was
// not a power cycle: a deliberate one (marked in scratch[5]), a hang and a crash.
// kernel.cpp asks rpc_panic_describe first, so a crash is not reported as a hang.
bool watchdog_caused_reboot(void) {
    switch (esp_reset_reason()) {
    case ESP_RST_SW: case ESP_RST_PANIC: case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT: case ESP_RST_WDT:
        return true;
    default:
        return false;
    }
}

// --- what a panic leaves behind ------------------------------------------------
//
// A Pico that faults goes through the OS's own handler; here a fault, abort() or
// a failed assert goes through ESP-IDF's, which prints a Guru Meditation report
// on the console and restarts (rst:0xc, RTC_SW_CPU_RST). Its reset reason is
// ESP_RST_PANIC; a task watchdog or interrupt watchdog timeout, which also goes
// through the panic handler, sets its own reason first (ESP_RST_TASK_WDT,
// ESP_RST_INT_WDT), so those stay reported as the watchdog.
//
// The printed report is gone by the time anybody runs logdump, so the handler is
// wrapped (-Wl,--wrap=esp_panic_handler, main/CMakeLists.txt) to keep the part
// worth having in RTC memory: the exception, the core, where, and the first few
// return addresses. The next boot puts it in the log (kernel.cpp). The wrapper
// runs in the panic context with the other core stalled, so it only stores.

extern "C" bool g_panic_abort;             // panic.c: this panic is an abort()
extern "C" char *g_panic_abort_details;
extern "C" void __real_esp_panic_handler(panic_info_t *info);

static void IRAM_ATTR note_str(char *to, size_t cap, const char *from) {
    size_t i = 0;
    if (from) for (; i + 1 < cap && from[i]; i++) to[i] = from[i];
    to[i] = 0;
}

extern "C" void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info) {
    PanicNote *n = &g_panic;
    n->magic = 0;
    n->core = (uint32_t)info->core;
    n->pc = (uint32_t)(uintptr_t)info->addr;
    n->vaddr = n->cause = 0;
    n->nbt = 0;
    n->aborted = g_panic_abort;
    if (g_panic_abort) note_str(n->what, sizeof(n->what), g_panic_abort_details);
    else               note_str(n->what, sizeof(n->what), info->reason);
    const XtExcFrame *f = (const XtExcFrame *)info->frame;
    if (f && info->exception == PANIC_EXCEPTION_FAULT && !info->pseudo_excause) {
        n->cause = (uint32_t)f->exccause;
        n->vaddr = (uint32_t)f->excvaddr;
        esp_backtrace_frame_t fr = {};
        fr.pc = (uint32_t)f->pc; fr.sp = (uint32_t)f->a1; fr.next_pc = (uint32_t)f->a0;
        n->bt[n->nbt++] = esp_cpu_process_stack_pc(fr.pc);
        while (n->nbt < PANIC_BT && fr.next_pc && esp_backtrace_get_next_frame(&fr))
            n->bt[n->nbt++] = esp_cpu_process_stack_pc(fr.pc);
    }
    n->magic = PANIC_MAGIC;
    __real_esp_panic_handler(info);
}

// Was the last restart a panic? If so, two lines for the boot log: what and
// where, and the backtrace (empty when there is none). Once: the note is cleared.
bool rpc_panic_describe(char *what, size_t wcap, char *bt, size_t bcap) {
    bool ok = esp_reset_reason() == ESP_RST_PANIC;
    PanicNote n = g_panic;
    g_panic.magic = 0;
    if (!ok) return false;
    bt[0] = 0;
    if (n.magic != PANIC_MAGIC) {
        snprintf(what, wcap, "a panic (no details were kept)");
        return true;
    }
    n.what[sizeof(n.what) - 1] = 0;
    // LoadProhibited and StoreProhibited (Xtensa causes 28 and 29) name the bad
    // address; for the rest it means nothing.
    if (n.aborted)
        snprintf(what, wcap, "%s", n.what);
    else if (n.cause == 28 || n.cause == 29)
        snprintf(what, wcap, "%s on core %u at %08x (address %08x)", n.what,
                 (unsigned)n.core, (unsigned)n.pc, (unsigned)n.vaddr);
    else if (n.pc)
        snprintf(what, wcap, "%s on core %u at %08x", n.what, (unsigned)n.core, (unsigned)n.pc);
    else
        snprintf(what, wcap, "%s on core %u", n.what, (unsigned)n.core);
    size_t o = 0;
    for (uint32_t i = 0; i < n.nbt && i < PANIC_BT && o + 10 < bcap; i++)
        o += (size_t)snprintf(bt + o, bcap - o, "%s%08x", i ? " " : "", (unsigned)n.bt[i]);
    return true;
}

// --- clocks -------------------------------------------------------------------
uint32_t clock_get_hz(enum clock_index) {
    return esp_rom_get_cpu_ticks_per_us() * 1000000u;
}

// --- the always-on clock ------------------------------------------------------
//
// The system time. ESP-IDF keeps it through a software reset (the RTC timer
// runs on, and the boot time is held in RTC registers), so "running" is kept in
// RTC memory too and cleared on a cold start: a warm restart keeps the clock and
// a power cycle loses it, as the RP2's always-on timer does.
#define g_aon_running (g_aon_magic == AON_MAGIC)

bool aon_timer_is_running(void) { return g_aon_running; }

bool aon_timer_get_time_calendar(struct tm *tm) {
    if (!g_aon_running) return false;
    time_t now = time(nullptr);
    return localtime_r(&now, tm) != nullptr;
}

bool aon_timer_set_time_calendar(const struct tm *tm) {
    struct tm t = *tm;
    time_t e = mktime(&t);
    if (e < 0) return false;
    struct timeval tv = { e, 0 };
    if (settimeofday(&tv, nullptr) != 0) return false;
    g_aon_magic = AON_MAGIC;
    return true;
}

bool aon_timer_start_calendar(const struct tm *tm) { return aon_timer_set_time_calendar(tm); }

// --- flash --------------------------------------------------------------------
//
// The filesystem partition ("rpcfs" in partitions.csv) is the only flash this
// layer writes. storage.cpp works in whole-chip offsets, as on the Pico, so each
// is checked against the partition and translated; anything outside it is
// refused, and storage.cpp sees a failed write.
static const esp_partition_t *fs_part(void) {
    static const esp_partition_t *p;
    if (!p) p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "rpcfs");
    return p;
}

static bool g_flash_failed;

static bool in_fs(uint32_t off, size_t len, uint32_t *rel) {
    const esp_partition_t *p = fs_part();
    if (!p || off < p->address || (uint64_t)off + len > (uint64_t)p->address + p->size)
        return false;
    *rel = off - p->address;
    return true;
}

void flash_range_erase(uint32_t off, size_t count) {
    uint32_t rel;
    if (!in_fs(off, count, &rel) || esp_partition_erase_range(fs_part(), rel, count) != ESP_OK)
        g_flash_failed = true;
}

void flash_range_program(uint32_t off, const uint8_t *data, size_t count) {
    uint32_t rel;
    if (!in_fs(off, count, &rel) || esp_partition_write(fs_part(), rel, data, count) != ESP_OK)
        g_flash_failed = true;
}

int flash_safe_execute(void (*fn)(void *), void *param, uint32_t) {
    g_flash_failed = false;
    fn(param);
    return g_flash_failed ? PICO_ERROR_GENERIC : PICO_OK;
}

bool rpc_flash_read(uint32_t off, void *buf, size_t count) {
    uint32_t rel;
    return in_fs(off, count, &rel) && esp_partition_read(fs_part(), rel, buf, count) == ESP_OK;
}

// Where the running image ends, as a flash offset: what kernel.cpp compares with
// the reserve (the start of the filesystem) before it mounts anything.
uint32_t rpc_firmware_bytes(void) {
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (!run) return 0;
    esp_partition_pos_t pos = { run->address, run->size };
    esp_image_metadata_t meta;
    if (esp_image_get_metadata(&pos, &meta) != ESP_OK) return run->address + run->size;
    return run->address + meta.image_len;
}

// --- interrupts ---------------------------------------------------------------
uint32_t save_and_disable_interrupts(void) { return portSET_INTERRUPT_MASK_FROM_ISR(); }
void restore_interrupts(uint32_t status) { portCLEAR_INTERRUPT_MASK_FROM_ISR(status); }

// --- randomness and identity --------------------------------------------------
uint32_t get_rand_32(void) { return esp_random(); }
uint64_t get_rand_64(void) { return ((uint64_t)esp_random() << 32) | esp_random(); }

// The factory MAC, which is unique per chip, padded to the Pico's eight bytes.
void pico_get_unique_board_id(pico_unique_board_id_t *id) {
    uint8_t mac[6] = {0};
    esp_efuse_mac_get_default(mac);
    memset(id->id, 0, sizeof(id->id));
    memcpy(id->id, mac, sizeof(mac));
    id->id[6] = 'S';
    id->id[7] = '3';
}

// The ROM's serial download mode on the next start: what esptool talks to.
// DEVICE-UNCONFIRMED.
void rom_reset_usb_boot(uint32_t, uint32_t) {
    fflush(stdout);
    if (g_console_up) uart_wait_tx_done(CONSOLE, pdMS_TO_TICKS(200));
    REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_restart();
}

// --- the two seams platform_rp2.cpp provides ------------------------------------
extern "C" uint32_t rpc_rand32(void) { return esp_random(); }

// What file timestamps are stamped with: nothing until the clock has been set
// for real (`date set`), as on the Picos.
extern "C" uint32_t rpc_now_epoch(void) {
    const char *set = reg_get("System.Clock_Set", "false");
    if (!set || set[0] != 't') return 0;
    struct tm t;
    if (!aon_timer_get_time_calendar(&t)) return 0;
    time_t e = mktime(&t);
    return (e <= 0) ? 0 : (uint32_t)e;
}
