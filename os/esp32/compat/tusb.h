// ESP32 stand-in for TinyUSB's header. The console here is UART0 through the
// board's USB-serial chip, and the S3's own USB (the drive, the keyboard, a CDC
// console) is not ported yet (ESP32.md), so there is no device stack to ask.
#pragma once
#include "rpc_pico_compat.h"
#define CFG_TUD_MSC 0
#define CFG_TUD_HID 0
static inline bool tud_mounted(void) { return true; }
static inline bool tud_ready(void)   { return false; }
static inline void tud_task(void)    {}
