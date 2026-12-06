// The two hooks Mbed TLS asks the platform for (os/mbedtls_config.h), which the
// Pico SDK's pico_mbedtls provides there.
#include <stdint.h>
#include <string.h>
#include "esp_random.h"
#include "esp_timer.h"
#include "pico/cyw43_arch.h"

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

// lwIP's TLS layer asserts that its caller holds the core lock when a
// configuration is made (altcp_tls_mbedtls.c, altcp_mbedtls_ref_entropy: the
// random number generator it shares between configurations). httptransport.cpp
// makes its one configuration outside the lock, which costs nothing on a Pico,
// where lwIP has no thread of its own; here the tcpip thread is running, and
// ESP-IDF's lwIP checks (CONFIG_LWIP_CHECK_THREAD_SAFETY) stopped the board on
// it. So the call takes the lock here (-Wl,--wrap, main/CMakeLists.txt).
struct altcp_tls_config;
extern "C" struct altcp_tls_config *__real_altcp_tls_create_config_client(const uint8_t *ca, size_t len);
extern "C" struct altcp_tls_config *__wrap_altcp_tls_create_config_client(const uint8_t *ca, size_t len) {
    cyw43_arch_lwip_begin();
    struct altcp_tls_config *c = __real_altcp_tls_create_config_client(ca, len);
    cyw43_arch_lwip_end();
    return c;
}
