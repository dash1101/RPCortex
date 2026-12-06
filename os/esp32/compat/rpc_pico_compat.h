// The Pico SDK calls the portable OS still makes, answered by ESP-IDF.
//
// About a dozen files outside os/core include a Pico SDK header for one or two
// calls each: a clock, a key with a timeout, a reboot, the watchdog's scratch
// registers. Until those calls move behind os/hal/ (ESP32.md, step 2), the
// ESP32 build puts this directory first on the include path, so `pico/stdlib.h`
// and friends resolve here and the shared files compile unchanged. Every header
// under compat/ includes this one; platform_esp32.cpp implements it.
//
// ONLY WHAT IS USED. A call that is not here fails to compile, which is the
// point: each new one is a decision about what it means on this chip, not
// something to be answered by a guess in a header.
#ifndef RPC_PICO_COMPAT_H
#define RPC_PICO_COMPAT_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

// --- errors -------------------------------------------------------------------
#define PICO_OK              0
#define PICO_ERROR_TIMEOUT  (-1)
#define PICO_ERROR_GENERIC  (-2)

// --- time ---------------------------------------------------------------------
typedef uint64_t absolute_time_t;           // microseconds since boot

uint64_t time_us_64(void);
static inline uint32_t time_us_32(void) { return (uint32_t)time_us_64(); }
static inline absolute_time_t get_absolute_time(void) { return time_us_64(); }
static inline absolute_time_t make_timeout_time_us(uint64_t us) { return time_us_64() + us; }
static inline absolute_time_t make_timeout_time_ms(uint32_t ms) { return time_us_64() + (uint64_t)ms * 1000u; }
static inline int64_t absolute_time_diff_us(absolute_time_t from, absolute_time_t to) {
    return (int64_t)(to - from);
}
void sleep_ms(uint32_t ms);
void sleep_us(uint64_t us);
void busy_wait_us(uint64_t us);
static inline void tight_loop_contents(void) {}

// --- the console (UART0, through the CH343 on the board) ----------------------
bool stdio_init_all(void);
void stdio_flush(void);
int  getchar_timeout_us(uint32_t timeout_us);
int  putchar_raw(int c);
int  stdio_get_until(char *buf, int len, absolute_time_t until);
// A UART cannot tell whether a terminal is open on the other end. Treated as
// connected, which is what the USB console reports once a host has the port.
static inline bool stdio_usb_connected(void) { return true; }

// --- the watchdog's scratch registers ----------------------------------------
//
// kernel.cpp keeps the boot-strike count and the "this reboot was asked for"
// mark in the RP2 watchdog's scratch registers, which survive a reset and not a
// power cut. RTC memory the startup code does not clear behaves the same way
// here (platform_esp32.cpp clears it on a power-on reset).
typedef struct { volatile uint32_t scratch[8]; } rpc_watchdog_regs_t;
extern rpc_watchdog_regs_t *const rpc_watchdog_regs;
#define watchdog_hw rpc_watchdog_regs

void watchdog_reboot(uint32_t pc, uint32_t sp, uint32_t delay_ms);
void watchdog_enable(uint32_t delay_ms, bool pause_on_debug);
void watchdog_update(void);
bool watchdog_caused_reboot(void);
// Whether the last restart was a panic (a fault, abort() or a failed assert),
// and if so what and where, and the backtrace: platform_esp32.cpp.
bool rpc_panic_describe(char *what, size_t wcap, char *bt, size_t bcap);

// --- clocks -------------------------------------------------------------------
enum clock_index { clk_sys = 0 };
uint32_t clock_get_hz(enum clock_index clk);
// The CPU clock is not changed on this chip yet (`pulse` says it could not).
static inline bool set_sys_clock_khz(uint32_t khz, bool required) { (void)khz; (void)required; return false; }

// --- the always-on clock ------------------------------------------------------
bool aon_timer_is_running(void);
bool aon_timer_get_time_calendar(struct tm *tm);
bool aon_timer_set_time_calendar(const struct tm *tm);
bool aon_timer_start_calendar(const struct tm *tm);

// --- flash --------------------------------------------------------------------
//
// Offsets are flash offsets, as on the Pico. Only the filesystem partition
// may be written (platform_esp32.cpp checks); anything else is refused, and the
// caller sees a failed write rather than a damaged firmware.
#define FLASH_SECTOR_SIZE     4096u
#define FLASH_PAGE_SIZE       256u
#define PICO_FLASH_SIZE_BYTES (16u * 1024u * 1024u)
void flash_range_erase(uint32_t off, size_t count);
void flash_range_program(uint32_t off, const uint8_t *data, size_t count);
// Runs fn, then reports whether every flash operation inside it succeeded.
// There is nothing to park: the OS's tasks all run on one core, and ESP-IDF's
// flash driver already stops the other one.
int  flash_safe_execute(void (*fn)(void *), void *param, uint32_t timeout_ms);
static inline bool flash_safe_execute_core_init(void) { return true; }
bool rpc_flash_read(uint32_t off, void *buf, size_t count);
uint32_t rpc_firmware_bytes(void);

// --- interrupts ---------------------------------------------------------------
uint32_t save_and_disable_interrupts(void);
void     restore_interrupts(uint32_t status);

// --- randomness and identity --------------------------------------------------
uint32_t get_rand_32(void);
uint64_t get_rand_64(void);
#define PICO_UNIQUE_BOARD_ID_SIZE_BYTES 8
typedef struct { uint8_t id[PICO_UNIQUE_BOARD_ID_SIZE_BYTES]; } pico_unique_board_id_t;
void pico_get_unique_board_id(pico_unique_board_id_t *id);

// --- the other core, and the boot ROM ----------------------------------------
static inline unsigned get_core_num(void) { return 0; }
static inline void multicore_reset_core1(void) {}
// Restart into the ROM's serial download mode, which is what flashing tools
// talk to: the nearest thing to BOOTSEL.
void rom_reset_usb_boot(uint32_t gpio_mask, uint32_t disable_mask);

#ifdef __cplusplus
}
#endif

#endif
