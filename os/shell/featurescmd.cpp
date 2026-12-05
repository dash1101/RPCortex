// features: what this image was built with, what the board could have, and how to
// change it.
//
// A feature (Wi-Fi, Bluetooth Classic, SSH, ...) is compiled in or left out
// (tools/features.py), so changing one means running a different image. There are
// two ways: a release publishes a few named variants beside each standard image
// (`features available` lists them, `sudo update install --variant <name>` moves
// to one, `--variant standard` back), and anything else is a custom build on a
// computer (./build.sh <board> --with/--without ...), flashed with `rpc flash`.

#include "command.h"
#include "out.h"
#include "imagefeatures.h"
#include "update.h"
#include "storage.h"

#include <string.h>

#ifndef RPC_HAS_WIFI
#define RPC_HAS_WIFI 0
#endif
#ifndef RPC_HAS_BLUETOOTH
#define RPC_HAS_BLUETOOTH 0
#endif
#ifndef RPC_HAS_BT_CLASSIC
#define RPC_HAS_BT_CLASSIC 0
#endif
#ifndef RPC_HAS_BT_AUDIO
#define RPC_HAS_BT_AUDIO 0
#endif
#ifndef RPC_HAS_SSH
#define RPC_HAS_SSH 0
#endif
#ifndef RPC_HAS_SD
#define RPC_HAS_SD 0
#endif
#ifndef RPC_HAS_PERIPHERALS
#define RPC_HAS_PERIPHERALS 0
#endif

struct Row { const char *name; const char *title; bool has; Feature f; };

static const Row kRows[] = {
    {"wifi",        "Wi-Fi, HTTPS",                  RPC_HAS_WIFI,        FEAT_WIFI},
    {"bluetooth",   "Bluetooth LE",                  RPC_HAS_BLUETOOTH,   FEAT_BLUETOOTH},
    {"btclassic",   "Bluetooth Classic",             RPC_HAS_BT_CLASSIC,  FEAT_BT_CLASSIC},
    {"btaudio",     "Bluetooth audio (btaudio)",     RPC_HAS_BT_AUDIO,    FEAT_BT_AUDIO},
    {"ssh",         "SSH server and client",         RPC_HAS_SSH,         FEAT_SSH},
    {"sd",          "microSD",                       RPC_HAS_SD,          FEAT_SD},
    {"peripherals", "Add-on drivers (NFC, LoRa...)", RPC_HAS_PERIPHERALS, FEAT_PERIPHERALS},
};

static int cmd_features(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "available")) return update_variants();
    if (argc >= 2) {
        out_multi("Usage: features             what this image has");
        out_multi("       features available   the images a release offers this board");
        return argc >= 2 && (!strcmp(argv[1], "help") || !strcmp(argv[1], "--help")) ? 0 : 1;
    }

    out_multi("  This image: %s%s%s", C_CYAN,
              features_standard() ? "standard" : features_variant(), C_RESET);
    for (const Row &r : kRows) {
        const char *state = r.has ? "in this image"
                          : feature_board_can(r.f) ? "left out (this board can have it)"
                                                    : "not on this board";
        out_multi("  %-12s %-30s %s%s%s", r.name, r.title,
                  r.has ? C_GREEN : C_GRAY, state, C_RESET);
    }
    out_blank();
    out_multi("  A feature is built in or left out, so changing one means another image:");
    out_multi("    'features available'                      the images a release offers here");
    // A board whose filesystem cannot hold an image (a Pico W: 384 KB against an
    // 800 KB image) cannot download one, so the over-the-air way is no way at all.
    if (storage_total_bytes() < storage_fw_slot_bytes()) {
        out_multi("  This board's storage is too small to download an image, so another one goes");
        out_multi("  on from a computer: 'rpc flash rpcortex-v2-<board>-<variant>.uf2' (the release");
        out_multi("  page has each variant), or a custom build: ./build.sh <board> --with <feature>.");
    } else {
        out_multi("    'sudo update install --variant <name>'    move to one ('standard' to go back)");
        out_multi("  or a custom build on a computer: ./build.sh <board> --with <feature>, then 'rpc flash'.");
    }
    return 0;
}

void features_register(void) {
    static const Command c{"features", "what this image has, and other images for this board",
                           cmd_features, nullptr};
    cmd_register(&c);
}
