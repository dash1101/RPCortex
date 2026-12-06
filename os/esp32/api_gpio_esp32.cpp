// The package ABI's plain GPIO calls on the ESP32-S3: os/api.cpp's for the RP2,
// whose bodies are the Pico SDK's, fenced out of this build. The rest of
// api.cpp is shared. The WebAssembly runtime built into this firmware
// (os/apps/wasm) reaches the pins through these and nothing else, so an app's
// gpio_* calls mean the same thing here as on a Pico: the pin is checked
// first, and a pin the board keeps for itself is refused.
//
// Edges, the ADC, I2C, PWM, UART, SPI and PIO are not here yet: nothing on this
// board can call them (no native packages, and the wasm API has no such call).
//
// Seen on the board (2026-12-06, from a WebAssembly app): which pins are usable
// and which refused, an output reading back the level it drives, and pull-up
// and pull-down on a floating input reading 1 and 0. DEVICE-UNCONFIRMED:
// driving or reading anything wired to a pin (nothing was attached).
#include "rpc_app.h"
#include "task.h"

#include "driver/gpio.h"
#include "soc/soc_caps.h"

// Pins the board keeps for itself, refused as the Pico W's radio pins are:
//   19, 20  the S3's own USB (the console and USB drive's future home)
//   22-25   do not exist on the S3
//   26-32   the SPI flash and PSRAM bus
//   33-37   the octal PSRAM's other four lines and its strobe, on an N16R8
//           (ESP-IDF's GPIO notes for the S3; ESP32.md named only 35-37)
//   43, 44  UART0: the console, through the CH343
// Pin numbers past the last GPIO are refused with them.
static bool pin_ok(unsigned pin) {
    if (pin >= SOC_GPIO_PIN_COUNT) return false;
    if (!((SOC_GPIO_VALID_GPIO_MASK >> pin) & 1)) return false;
    if (pin == 19 || pin == 20) return false;
    if (pin >= 26 && pin <= 37) return false;
    if (pin == 43 || pin == 44) return false;
    return true;
}

extern "C" unsigned fw_gpio_count(void) { return SOC_GPIO_PIN_COUNT; }

extern "C" int fw_gpio_usable(unsigned pin) { return pin_ok(pin) ? 1 : 0; }

// An output is set up as input AND output, so fw_gpio_get reads back the level
// being driven, as the Pico's does; an ESP32 pin set to output alone reads 0.
extern "C" int fw_gpio_init(unsigned pin, int dir) {
    if (!pin_ok(pin)) return -1;
    task_alive();
    gpio_num_t g = (gpio_num_t)pin;
    // As the Pico SDK's gpio_init: back to a plain GPIO, driven low, no pulls.
    gpio_reset_pin(g);
    gpio_set_pull_mode(g, GPIO_FLOATING);
    gpio_set_level(g, 0);
    gpio_set_direction(g, dir == FW_PIN_OUT ? GPIO_MODE_INPUT_OUTPUT : GPIO_MODE_INPUT);
    return 0;
}

extern "C" int fw_gpio_pull(unsigned pin, int mode) {
    if (!pin_ok(pin)) return -1;
    gpio_set_pull_mode((gpio_num_t)pin, mode == FW_PULL_UP   ? GPIO_PULLUP_ONLY
                                      : mode == FW_PULL_DOWN ? GPIO_PULLDOWN_ONLY
                                                             : GPIO_FLOATING);
    return 0;
}

extern "C" int fw_gpio_put(unsigned pin, int value) {
    if (!pin_ok(pin)) return -1;
    gpio_set_level((gpio_num_t)pin, value != 0);
    return 0;
}

extern "C" int fw_gpio_get(unsigned pin) {
    if (!pin_ok(pin)) return -1;
    return gpio_get_level((gpio_num_t)pin) ? 1 : 0;
}
