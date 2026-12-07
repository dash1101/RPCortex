// What the ESP32 port does not have yet, stated rather than faked.
//
// The RP2-only parts of the OS (the USB device stack, native packages, memory
// protection, updates and the recovery ladder's firmware rollback, power and
// clock control) are not in this build. Their commands answer here with what is
// missing, and the boot hooks main.cpp calls do nothing. ESP32.md has the order
// in which each comes over.
#include "command.h"
#include "out.h"
#include "rpc_pico_compat.h"

#include <stdint.h>
#include <string.h>
#include "mpu.h"
#include "sandbox.h"
#include "api.h"
#include "rollback.h"
#include "pkgrepo.h"
#include "httproute.h"
#include "netport.h"
#include "clockuse.h"
#include "update.h"

static int not_yet(int, char **) {
    out_err("%s", RPC_PORT_PENDING);
    return 1;
}

// --- commands whose files are RP2-only ------------------------------------------
// The names exist, as they do in every Pico image, and say why they cannot run.
void update_register(void) {
    static const Command c{"update", "check for and apply a firmware update", not_yet,
                           nullptr, LEVEL_ADMIN, FORMS_UPDATE};
    cmd_register(&c);
}
void power_register(void) {
    static const Command c{"power", "sleep, and what the board draws", not_yet,
                           nullptr, LEVEL_ADMIN};
    cmd_register(&c);
}
// `features add|remove` (featurescmd.cpp): no images over the air here yet, so
// nothing is ever waiting for a reboot.
bool update_images(UpdateImageFn, void *, bool) { not_yet(0, nullptr); return false; }
bool update_fetch_pending(const RepoEntry *, const char *) { return not_yet(0, nullptr) == 0; }
bool update_can_download_image(void) { return false; }
bool update_pending_get(char *, unsigned, char *, unsigned) { return false; }
void update_pending_cancel(void) {}
void update_pending_apply(void) {}

// The display (shell/display.cpp) listens to the console through the Pico SDK's
// stdio drivers, which this port does not have; the command says so.
void display_register(void) {
    static const Command c{"display", "the display: which driver, the console on it, test", not_yet,
                           nullptr};
    cmd_register(&c);
}
void display_boot(void) {}
// Drivers are packages, which this port does not load yet (ESP32.md).
void driver_register(void) {
    static const Command c{"driver", "drivers by class: list, install, use, and scan for hardware",
                           not_yet, nullptr, LEVEL_USER, FORMS_DRIVER};
    cmd_register(&c);
}
void driver_boot(void) {}

// --- boot hooks main.cpp calls ----------------------------------------------------
// Nothing to report: there are no over-the-air updates here yet.
void update_report_boot(void) {}
// No CPU clock or power-state control yet; the chip runs at ESP-IDF's default.
void power_apply_settings(void) {}
void governor_start(void) {}
void governor_boost(void) {}
// No TinyUSB device stack: the console is UART0.
extern "C" void usb_task_start(void) {}
// The RP2 fault handler's own stacks; ESP-IDF's panic handler reports a crash here.
extern "C" void fault_stack_init(void) {}
extern "C" uint32_t fault_stack_used(int) { return 0; }
extern "C" uint32_t fault_stack_size(void) { return 0; }
extern "C" bool fault_stack_overflowed(int) { return false; }
extern "C" int fault_report_contained(void) { return 0; }

// --- the recovery ladder's firmware rung -----------------------------------------
// No saved firmware to go back to: kernel.cpp then starts with nothing loaded,
// which is the ladder's other rung.
bool rollback_read(RollbackInfo *) { return false; }
bool rollback_try_at_boot(void) { return false; }

// --- clocks -----------------------------------------------------------------------
uint32_t clock_base_hz(void) { return clock_get_hz(clk_sys); }
bool clock_set_base_mhz(unsigned) { return false; }
void governor_status(GovStatus *out) {
    unsigned mhz = clock_get_hz(clk_sys) / 1000000u;
    out->mode = "off";
    out->why = "not on the ESP32 yet";
    out->holder = nullptr;
    out->base_mhz = out->floor_mhz = out->cur_mhz = mhz;
    out->changes = 0;
}
int power_source(void) { return -1; }

// --- the network bridge -------------------------------------------------------------
// Fetching through the host (LINK.md) needs to know when a host has gone, which
// on the Picos is USB's DTR. On this board DTR drives the chip's boot pins, so
// the bridge waits for a design of its own; until then the image cannot bridge.
bool bridge_available(void) { return false; }
bool bridge_transport_get(HttpTransport *) { return false; }
const char *bridge_last_detail(void) { return ""; }
void bridge_no_route(void) { out_err("No network. Join one with 'wifi connect'."); }
bool netport_transport_get(HttpTransport *) { return false; }
const char *netport_last_detail(void) { return ""; }
bool bridge_offered(void) { return false; }
bool bridge_set_offer(bool) { return false; }
void bridge_start(void) {}
void netport_withdraw(void) {}

// --- packages -------------------------------------------------------------------------
// No package ABI table (api.cpp's is fenced out here: its calls are built in, for
// the WebAssembly runtime): every symbol a package imports is unknown, and
// apps.cpp refuses to run one before anything jumps into it.
uint32_t api_lookup(const char *) { return 0; }
uint32_t api_symbol_count(void) { return 0; }
uint32_t api_abi_prefix_crc(uint32_t) { return 0; }
int      api_index_of(const char *) { return -1; }
uint32_t api_addr_at(uint32_t) { return 0; }

// --- memory protection and the sandbox (ESP32.md, step 8) -------------------------------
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

// What powers the board: not known here (fetch's Power row says so). On a Pico it
// is api.cpp's, read from VBUS; the system packages built into this firmware
// (shell/sysapps_builtin.cpp) call it directly.
extern "C" int fw_power_source(void) { return 0; }   // FW_POWER_UNKNOWN
