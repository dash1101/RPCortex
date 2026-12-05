// The part of the CYW43 driver's API that the OS's network layer calls
// (shell/net.cpp, radio.cpp, netapps.cpp, nettcp.cpp, httptransport.cpp),
// answered on the ESP32-S3 by its own radio through esp_wifi and esp_netif
// (os/esp32/cyw43_esp32.cpp).
//
// The shape is kept, not the chip: the link states, the scan callback, an
// asynchronous join polled for its outcome, and a lock around every lwIP call.
// lwIP is ESP-IDF's, running in its own thread with core locking, so the lock
// is LOCK_TCPIP_CORE, taken recursively as the Pico's is.
#ifndef RPC_ESP32_CYW43_ARCH_H
#define RPC_ESP32_CYW43_ARCH_H

#include "rpc_pico_compat.h"
#include "lwip/netif.h"

#ifdef __cplusplus
extern "C" {
#endif

// The Pico's lwIP has no thread, so ping calls this to have packets to its own
// address delivered. ESP-IDF's tcpip thread delivers them by itself.
#if LWIP_NETIF_LOOPBACK_MULTITHREADING
static inline void netif_poll_all(void) {}
#endif

#define CYW43_ITF_STA 0
#define CYW43_ITF_AP  1

// cyw43_tcpip_link_status: the Pico driver's values.
#define CYW43_LINK_DOWN     0
#define CYW43_LINK_JOIN     1
#define CYW43_LINK_NOIP     2
#define CYW43_LINK_UP       3
#define CYW43_LINK_FAIL    (-1)
#define CYW43_LINK_NONET   (-2)
#define CYW43_LINK_BADAUTH (-3)

// Join constants. esp_wifi works the security out from the access point
// itself, so these only say "with a password" or not.
#define CYW43_AUTH_OPEN           0
#define CYW43_AUTH_WPA_TKIP_PSK   0x00200002
#define CYW43_AUTH_WPA2_AES_PSK   0x00400004
#define CYW43_AUTH_WPA2_MIXED_PSK 0x00400006

// Power saving. The mode is the low nibble, as in the Pico driver.
#define CYW43_NO_POWERSAVE_MODE 0
#define CYW43_PM1_POWERSAVE_MODE 1
#define CYW43_PM2_POWERSAVE_MODE 2
#define cyw43_pm_value(mode, sleep_ret_ms, beacon, dtim, assoc) ((uint32_t)(mode) & 0xfu)
#define CYW43_DEFAULT_PM cyw43_pm_value(CYW43_PM2_POWERSAVE_MODE, 200, 1, 1, 10)
#define CYW43_NONE_PM    cyw43_pm_value(CYW43_NO_POWERSAVE_MODE, 10, 0, 0, 0)

// There is no VBUS sense on this board (see cyw43_arch_gpio_get).
#define CYW43_WL_GPIO_VBUS_PIN 2

typedef struct {
    uint32_t itf_state;              // bit CYW43_ITF_STA: station started
    struct netif *netif[2];
} cyw43_t;
extern cyw43_t cyw43_state;

typedef struct {
    uint8_t  bssid[6];
    uint16_t channel;
    uint8_t  auth_mode;              // bit 0 WEP, bit 1 WPA, bit 2 WPA2 (scanlist.h)
    uint8_t  ssid_len;
    uint8_t  ssid[32];
    int16_t  rssi;
} cyw43_ev_scan_result_t;

typedef struct { uint32_t version; } cyw43_wifi_scan_options_t;

int  cyw43_arch_init(void);
void cyw43_arch_deinit(void);
void cyw43_arch_enable_sta_mode(void);
void cyw43_arch_lwip_begin(void);
void cyw43_arch_lwip_end(void);
bool cyw43_arch_gpio_get(unsigned pin);
int  cyw43_arch_wifi_connect_async(const char *ssid, const char *pw, uint32_t auth);
int  cyw43_tcpip_link_status(cyw43_t *self, int itf);
int  cyw43_wifi_scan(cyw43_t *self, cyw43_wifi_scan_options_t *opts, void *env,
                     int (*result_cb)(void *, const cyw43_ev_scan_result_t *));
bool cyw43_wifi_scan_active(cyw43_t *self);
int  cyw43_wifi_get_rssi(cyw43_t *self, int32_t *rssi);
int  cyw43_wifi_leave(cyw43_t *self, int itf);
int  cyw43_wifi_pm(cyw43_t *self, uint32_t pm);
int  cyw43_wifi_get_pm(cyw43_t *self, uint32_t *pm);

#ifdef __cplusplus
}
#endif

#endif
