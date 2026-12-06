// compat/pico/cyw43_arch.h on the ESP32-S3's own radio (esp_wifi, esp_netif).
//
// The OS's Wi-Fi code (shell/net.cpp) was written against the Pico W's CYW43
// driver: start the chip, start station mode, scan with a callback per result,
// join asynchronously and poll the link state, all lwIP calls under one lock.
// This answers each of those calls here, so net.cpp, netapps.cpp, nettcp.cpp
// and httptransport.cpp run unchanged.
//
// Two things are different underneath and matter:
//
//   * lwIP runs in ESP-IDF's tcpip thread, and its callbacks run there holding
//     the core lock. On the Pico they run in the driver's background context
//     holding its lock. Either way a callback runs with the lock held and an OS
//     task must hold it to touch lwIP, so the code above needs no change. The
//     lock here is recursive per task, as the Pico's is.
//   * Events arrive on ESP-IDF's event task. They only set the plain state
//     below; nothing in the OS is called from there. Scan results in particular
//     are handed to the OS's callback from cyw43_wifi_scan_active, on the task
//     that is waiting for them, not from the event task.
#include "pico/cyw43_arch.h"
#include "logring.h"

#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "bootloader_random.h"
#include "lwip/tcpip.h"

// Without core locking LOCK_TCPIP_CORE() is empty, and every lwIP call the OS
// makes from core 0 races lwIP's own thread on core 1: the board panicked in
// tcpip_thread over a receive chain the shell was freeing at the same moment
// (ESP32.md). sdkconfig.defaults turns it on; this keeps it from going quietly.
#if !LWIP_TCPIP_CORE_LOCKING
#error "the ESP32 port needs CONFIG_LWIP_TCPIP_CORE_LOCKING=y (sdkconfig.defaults)"
#endif

cyw43_t cyw43_state;

static esp_netif_t *g_sta;
static bool g_stack_up;                 // esp_netif, the event loop and lwIP: once
static bool g_wifi_init;
static volatile bool g_sta_started;
static volatile int  g_link = CYW43_LINK_DOWN;
static volatile bool g_leaving;         // our own disconnect: not a failure
static volatile bool g_scan_active, g_scan_done;
static int  (*g_scan_cb)(void *, const cyw43_ev_scan_result_t *);
static void *g_scan_env;

static void on_wifi(void *, esp_event_base_t, int32_t id, void *data) {
    switch (id) {
    case WIFI_EVENT_STA_START:   g_sta_started = true; break;
    case WIFI_EVENT_STA_STOP:    g_sta_started = false; g_link = CYW43_LINK_DOWN; break;
    case WIFI_EVENT_SCAN_DONE:   g_scan_done = true; break;
    case WIFI_EVENT_STA_CONNECTED: g_link = CYW43_LINK_JOIN; break;
    case WIFI_EVENT_STA_DISCONNECTED: {
        const wifi_event_sta_disconnected_t *d = (const wifi_event_sta_disconnected_t *)data;
        int r = d ? d->reason : 0;
        if (g_leaving || r == WIFI_REASON_ASSOC_LEAVE) { g_link = CYW43_LINK_DOWN; g_leaving = false; break; }
        // The Pico driver's three ways a join ends badly. A wrong password most
        // often shows up as the handshake timing out rather than as AUTH_FAIL.
        if (r == WIFI_REASON_NO_AP_FOUND || r == WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY ||
            r == WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD ||
            r == WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD)
            g_link = CYW43_LINK_NONET;
        else if (r == WIFI_REASON_AUTH_FAIL || r == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
                 r == WIFI_REASON_HANDSHAKE_TIMEOUT || r == WIFI_REASON_MIC_FAILURE)
            g_link = CYW43_LINK_BADAUTH;
        else
            g_link = CYW43_LINK_FAIL;
        break;
    }
    default: break;
    }
}

static void on_ip(void *, esp_event_base_t, int32_t id, void *) {
    if (id == IP_EVENT_STA_GOT_IP)  g_link = CYW43_LINK_UP;
    if (id == IP_EVENT_STA_LOST_IP && g_link == CYW43_LINK_UP) g_link = CYW43_LINK_NOIP;
}

// lwIP and the network interface, once per boot: they outlive every restart of
// the radio, as lwIP does on the Pico.
static bool stack_up(void) {
    if (g_stack_up) return true;
    esp_err_t e = nvs_flash_init();         // the radio's calibration data lives there
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        e = nvs_flash_init();
    }
    if (e != ESP_OK) return false;
    if (esp_netif_init() != ESP_OK) return false;
    e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) return false;
    g_sta = esp_netif_create_default_wifi_sta();
    if (!g_sta) return false;
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, nullptr);
    esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_ip, nullptr);
    cyw43_state.netif[CYW43_ITF_STA] = (struct netif *)esp_netif_get_netif_impl(g_sta);
    g_stack_up = true;
    return true;
}

int cyw43_arch_init(void) {
    if (!stack_up()) return -1;
    if (g_wifi_init) return 0;
    // The radio is the random number generator's entropy from here on; the
    // source the bootloader uses shares the ADC with it and must be off first.
    bootloader_random_disable();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&cfg) != ESP_OK) { bootloader_random_enable(); return -1; }
    // Networks and passwords are the OS's to keep (the registry), not NVS's.
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    g_wifi_init = true;
    g_link = CYW43_LINK_DOWN;
    return 0;
}

void cyw43_arch_enable_sta_mode(void) {
    if (!g_wifi_init) return;
    esp_wifi_set_mode(WIFI_MODE_STA);
    if (esp_wifi_start() != ESP_OK) return;
    for (int i = 0; i < 200 && !g_sta_started; i++) vTaskDelay(pdMS_TO_TICKS(10));
    if (g_sta_started) cyw43_state.itf_state |= 1u << CYW43_ITF_STA;
}

void cyw43_arch_deinit(void) {
    if (!g_wifi_init) return;
    g_leaving = true;
    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_wifi_deinit();
    g_wifi_init = false;
    g_sta_started = false;
    g_scan_active = false;
    g_link = CYW43_LINK_DOWN;
    cyw43_state.itf_state = 0;
    // With the radio off, back to the bootloader's entropy source.
    bootloader_random_enable();
}

// --- the lwIP lock, recursive per task ------------------------------------------
//
// ESP-IDF's core lock (a FreeRTOS mutex, not recursive). A task that already
// holds it (an OS task inside NetLock, or the tcpip thread running a callback)
// goes straight through; only the outermost begin of a task that took it
// releases it. g_depth and g_taken are only touched by the task holding the
// lock, so the lock itself keeps them consistent.
//
// Two rules follow from the mutex. Nothing between begin and end may yield to
// another OS task (true of every scope in the shell: their waits are outside
// them), because the next task to reach begin would block its FreeRTOS task
// with the holder never given the core back. And nothing may call into
// esp_netif or tcpip_api_call while holding it: those take the same mutex and
// would wait on themselves. The one call made under NetLock that reaches
// ESP-IDF's Wi-Fi API, the join below, lets go of it first (LwipLetGo).
static int  g_depth;
static bool g_taken;

void cyw43_arch_lwip_begin(void) {
    if (!sys_thread_tcpip(LWIP_CORE_IS_TCPIP_INITIALIZED)) return;
    if (sys_thread_tcpip(LWIP_CORE_LOCK_QUERY_HOLDER)) { g_depth++; return; }
    LOCK_TCPIP_CORE();
    g_taken = true;
    g_depth = 1;
}

void cyw43_arch_lwip_end(void) {
    if (!sys_thread_tcpip(LWIP_CORE_IS_TCPIP_INITIALIZED) || g_depth <= 0) return;
    if (!sys_thread_tcpip(LWIP_CORE_LOCK_QUERY_HOLDER)) return;     // not ours to count
    if (--g_depth == 0 && g_taken) {
        g_taken = false;
        UNLOCK_TCPIP_CORE();
    }
}

// Out of the lock for the length of a scope, if this task holds it, and back in
// at the same depth after. For calls into ESP-IDF's Wi-Fi driver, which do not
// touch lwIP themselves but whose events are handled by esp_netif on the event
// task, which does.
struct LwipLetGo {
    int depth = 0;
    LwipLetGo() {
        if (!sys_thread_tcpip(LWIP_CORE_IS_TCPIP_INITIALIZED) || !g_taken ||
            !sys_thread_tcpip(LWIP_CORE_LOCK_QUERY_HOLDER)) return;
        depth = g_depth;
        g_depth = 0;
        g_taken = false;
        UNLOCK_TCPIP_CORE();
    }
    ~LwipLetGo() {
        if (!depth) return;
        LOCK_TCPIP_CORE();
        g_taken = true;
        g_depth = depth;
    }
};

// There is no VBUS sense on this board: read as "on USB", which is how it is
// powered while it is on a desk. power_source() and `wifi power` say USB.
bool cyw43_arch_gpio_get(unsigned) { return true; }

int cyw43_arch_wifi_connect_async(const char *ssid, const char *pw, uint32_t auth) {
    if (!g_sta_started || !ssid) return -1;
    LwipLetGo out;                       // net.cpp calls this inside a NetLock
    wifi_config_t c;
    memset(&c, 0, sizeof(c));
    strncpy((char *)c.sta.ssid, ssid, sizeof(c.sta.ssid));
    if (pw) strncpy((char *)c.sta.password, pw, sizeof(c.sta.password));
    c.sta.threshold.authmode = (auth == CYW43_AUTH_OPEN || !pw) ? WIFI_AUTH_OPEN : WIFI_AUTH_WEP;
    c.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    c.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    c.sta.pmf_cfg.capable = true;
    if (g_link != CYW43_LINK_DOWN) { g_leaving = true; esp_wifi_disconnect(); }
    if (esp_wifi_set_config(WIFI_IF_STA, &c) != ESP_OK) return -1;
    g_link = CYW43_LINK_DOWN;
    g_leaving = false;
    return esp_wifi_connect() == ESP_OK ? 0 : -1;
}

int cyw43_tcpip_link_status(cyw43_t *, int) { return g_link; }

// --- scanning ---------------------------------------------------------------------
static uint8_t sec_bits(wifi_auth_mode_t m) {
    switch (m) {
    case WIFI_AUTH_OPEN:          return 0;
    case WIFI_AUTH_WEP:           return 0x01;
    case WIFI_AUTH_WPA_PSK:       return 0x02;
    case WIFI_AUTH_WPA_WPA2_PSK:  return 0x06;
    default:                      return 0x04;     // WPA2, WPA3 and enterprise
    }
}

int cyw43_wifi_scan(cyw43_t *, cyw43_wifi_scan_options_t *, void *env,
                    int (*cb)(void *, const cyw43_ev_scan_result_t *)) {
    if (!g_sta_started) return -1;
    if (g_scan_active) esp_wifi_scan_stop();
    g_scan_cb = cb;
    g_scan_env = env;
    g_scan_done = false;
    if (esp_wifi_scan_start(nullptr, false) != ESP_OK) return -1;
    g_scan_active = true;
    return 0;
}

// Still scanning, or not. The moment it has finished, the results go to the
// callback here, on the caller's task.
bool cyw43_wifi_scan_active(cyw43_t *) {
    if (!g_scan_active) return false;
    if (!g_scan_done) return true;
    g_scan_active = false;
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    if (!n) return false;
    wifi_ap_record_t *recs = (wifi_ap_record_t *)calloc(n, sizeof(wifi_ap_record_t));
    if (!recs) { esp_wifi_clear_ap_list(); return false; }
    if (esp_wifi_scan_get_ap_records(&n, recs) == ESP_OK && g_scan_cb) {
        for (uint16_t i = 0; i < n; i++) {
            cyw43_ev_scan_result_t r;
            memset(&r, 0, sizeof(r));
            memcpy(r.bssid, recs[i].bssid, 6);
            r.channel = recs[i].primary;
            r.auth_mode = sec_bits(recs[i].authmode);
            size_t len = strnlen((const char *)recs[i].ssid, sizeof(recs[i].ssid));
            if (len > sizeof(r.ssid)) len = sizeof(r.ssid);
            memcpy(r.ssid, recs[i].ssid, len);
            r.ssid_len = (uint8_t)len;
            r.rssi = recs[i].rssi;
            g_scan_cb(g_scan_env, &r);
        }
    }
    free(recs);
    return false;
}

int cyw43_wifi_get_rssi(cyw43_t *, int32_t *rssi) {
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return -1;
    *rssi = ap.rssi;
    return 0;
}

int cyw43_wifi_leave(cyw43_t *, int) {
    g_leaving = true;
    esp_wifi_disconnect();
    g_link = CYW43_LINK_DOWN;
    return 0;
}

// The Pico's three power modes, onto esp_wifi's: off, the deepest saving (PM1)
// and the balanced one (PM2).
int cyw43_wifi_pm(cyw43_t *, uint32_t pm) {
    unsigned mode = pm & 0xfu;
    wifi_ps_type_t ps = mode == CYW43_NO_POWERSAVE_MODE ? WIFI_PS_NONE
                      : mode == CYW43_PM1_POWERSAVE_MODE ? WIFI_PS_MAX_MODEM
                                                         : WIFI_PS_MIN_MODEM;
    return esp_wifi_set_ps(ps) == ESP_OK ? 0 : -1;
}

int cyw43_wifi_get_pm(cyw43_t *, uint32_t *pm) {
    wifi_ps_type_t ps;
    if (esp_wifi_get_ps(&ps) != ESP_OK) return -1;
    *pm = ps == WIFI_PS_NONE ? CYW43_NO_POWERSAVE_MODE
        : ps == WIFI_PS_MAX_MODEM ? CYW43_PM1_POWERSAVE_MODE : CYW43_PM2_POWERSAVE_MODE;
    return 0;
}
