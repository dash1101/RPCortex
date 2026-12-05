// The two hooks Mbed TLS asks the platform for (os/mbedtls_config.h), which the
// Pico SDK's pico_mbedtls provides there.
#include <stdint.h>
#include <string.h>
#include "esp_random.h"
#include "esp_timer.h"

// Entropy: the hardware random number generator, which is truly random while
// the radio is up and fed by the bootloader's source otherwise
// (platform_esp32.cpp, cyw43_esp32.cpp).
extern "C" int mbedtls_hardware_poll(void *, unsigned char *output, size_t len, size_t *olen) {
    esp_fill_random(output, len);
    *olen = len;
    return 0;
}

// Milliseconds, for session lifetimes (MBEDTLS_PLATFORM_MS_TIME_ALT).
extern "C" int64_t mbedtls_ms_time(void) { return esp_timer_get_time() / 1000; }
