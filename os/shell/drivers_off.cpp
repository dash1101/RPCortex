// Drivers, in an image built without them (tools/features.py: the Pico and Pico W
// leave them out of their standard images to keep room in their firmware slots).
//
// `display` and `driver` are still there and say why they cannot run, and the
// package calls stay in the ABI table, answering as a board with no display does:
// no display for a program, and nowhere for a driver to attach.
#include "command.h"
#include "imagefeatures.h"
#include "../include/rpc_app.h"

static int cmd_off(int, char **) { return feature_missing(FEAT_DRIVERS); }

void display_register(void) {
    static const Command c{"display", "the display: which driver, the console on it, test", cmd_off, nullptr};
    cmd_register(&c);
}

void driver_register(void) {
    static const Command c{"driver", "drivers by class: list, install, use, and scan for hardware",
                           cmd_off, nullptr, LEVEL_USER, FORMS_DRIVER};
    cmd_register(&c);
}

void display_boot(void) {}
void driver_boot(void) {}

// No drivers, so none to pause (drvpause.h).
void driver_pause_begin(void) {}
void driver_pause_end(void) {}
bool driver_pause_one(void) { return false; }

extern "C" int  fw_display_info(FwDisplayInfo *) { return 0; }
extern "C" int  fw_display_show(const struct FwFrameBuf *) { return 0; }
extern "C" void fw_display_release(void) {}
extern "C" int  fw_display_control(int, int) { return 0; }
// -2, not -1: there is no display support here at all, which a driver and selftest
// report as such rather than as a refused size.
extern "C" int  fw_display_attach(const FwDisplayInfo *) { return -2; }
extern "C" int  fw_display_wait(struct FwFrameBuf *, FwDisplayEvent *, unsigned) { return -1; }
extern "C" void fw_display_detach(void) {}
