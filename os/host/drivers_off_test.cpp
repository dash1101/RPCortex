// The display calls in an image built without the drivers feature (shell/drivers_off.cpp):
// a program sees no display, and a driver is told there is no display support at all
// (-2), which selftest reports as skipped and oled names, instead of a refused size.
#include <stdio.h>
#include <string.h>
#include "command.h"
#include "imagefeatures.h"
#include "../include/rpc_app.h"

// What drivers_off.cpp needs from the rest of the firmware.
bool cmd_register(const Command *) { return true; }
int feature_missing(Feature) { return 1; }

static int checks, fails;
static void ck(bool ok, const char *what) { checks++; if (!ok) { fails++; printf("  FAIL %s\n", what); } }

int main() {
    FwDisplayInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    info.width = 128; info.height = 64; info.format = FW_DISPLAY_MONO_VLSB;
    ck(fw_display_attach(&info) == -2, "a driver is told there is no display support (-2)");
    ck(fw_display_info(&info) == 0, "a program sees no display");
    uint8_t buf[1024] = {0};
    FwFrameBuf f = { buf, 128, 64 };
    ck(fw_display_show(&f) == 0, "a frame has no display to go to (0)");
    FwDisplayEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.size = sizeof(ev);
    ck(fw_display_wait(&f, &ev, 0) == -1, "wait: not a driver");
    printf("drivers_off_test: %d checks, %s\n", checks, fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
