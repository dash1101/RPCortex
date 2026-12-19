// What this image was built with. See imagefeatures.h.
//
// Every value here comes from os/CMakeLists.txt, which takes it from
// tools/features.py: RPC_FEATURES is the list compiled in, RPC_IMAGE_VARIANT is
// "standard" or the name of a custom build, and RPC_CAN_<X> says whether this
// board could carry feature X at all. All of them are always defined, 0 or 1,
// so the choices below are ordinary `if`s rather than more preprocessor.

#include "imagefeatures.h"
#include "out.h"

#ifndef RPC_FEATURES
#define RPC_FEATURES ""
#endif
#ifndef RPC_IMAGE_VARIANT
#define RPC_IMAGE_VARIANT "standard"
#endif
#ifndef RPC_CAN_WIFI
#define RPC_CAN_WIFI 0
#endif
#ifndef RPC_CAN_BLUETOOTH
#define RPC_CAN_BLUETOOTH 0
#endif
#ifndef RPC_CAN_BT_AUDIO
#define RPC_CAN_BT_AUDIO 0
#endif
#ifndef RPC_CAN_BT_CLASSIC
#define RPC_CAN_BT_CLASSIC 0
#endif
#ifndef RPC_CAN_SD
#define RPC_CAN_SD 0
#endif
#ifndef RPC_HAS_WIFI
#define RPC_HAS_WIFI 0
#endif

#include <string.h>

// THE MARKER tools/release.py reads out of a built image, and build.sh checks
// after every build: "rpcimage:" and then the variant. A release refuses any
// image whose marker does not say "standard", so a custom build cannot be
// published by accident, whatever its file is called.
//
// Declared before it is defined so that it has external linkage. A const array
// at namespace scope is otherwise internal, and the compiler would be free to
// fold the one place it is read into a copy of the string without the prefix,
// leaving nothing for the release check to find.
extern const char rpc_image_mark[];
const char rpc_image_mark[] = "rpcimage:" RPC_IMAGE_VARIANT;

const char *features_list(void) {
    return RPC_FEATURES[0] ? RPC_FEATURES : "none";
}

const char *features_variant(void) {
    return rpc_image_mark + (sizeof("rpcimage:") - 1);
}

bool features_standard(void) {
    return strcmp(features_variant(), "standard") == 0;
}

bool feature_board_can(Feature f) {
    switch (f) {
    case FEAT_WIFI:        return RPC_CAN_WIFI;
    case FEAT_BLUETOOTH:   return RPC_CAN_BLUETOOTH;
    case FEAT_BLELINK:     return RPC_CAN_BLELINK;
    case FEAT_BT_CLASSIC:  return RPC_CAN_BT_CLASSIC;
    case FEAT_BT_AUDIO:    return RPC_CAN_BT_AUDIO;
    case FEAT_SSH:         return RPC_CAN_WIFI;
    case FEAT_TUNNEL:      return RPC_CAN_WIFI;
    case FEAT_SD:          return RPC_CAN_SD;
#if defined(RPC_CAN_PERIPHERALS)
    case FEAT_PERIPHERALS: return RPC_CAN_PERIPHERALS;     // not yet on the ESP32-S3
#else
    case FEAT_PERIPHERALS: return true;
#endif
    case FEAT_TABS:        return true;
    case FEAT_DRIVERS:     return true;
    }
    return false;
}

int feature_missing(Feature f) {
#if defined(RPC_SIM_MISSING)
    // The browser simulator (os/host/build_shell_sim.sh): there is no board under
    // it at all, so every missing feature is missing for the same reason.
    (void)f;
    out_err("%s", RPC_SIM_MISSING);
    return 1;
#endif
#if defined(RPC_PORT_PENDING)
    // A port still being brought up (the ESP32-S3, ESP32.md). For what it does
    // not drive yet the board has the hardware and the OS cannot use it, which
    // is neither "built without" nor "no hardware". Bluetooth Classic the S3
    // does not have at all. Wi-Fi and SSH are ported, and a custom image
    // without them gets the ordinary answers below.
    if (f == FEAT_BT_CLASSIC || f == FEAT_BT_AUDIO) {
        out_err("This board's Bluetooth is LE only; it has no Bluetooth Classic.");
        return 1;
    }
    if (f == FEAT_BLUETOOTH || f == FEAT_BLELINK || f == FEAT_SD || f == FEAT_PERIPHERALS) {
        out_err("%s", RPC_PORT_PENDING);
        return 1;
    }
#endif
    const char *why = "This image was built without that feature.";
    switch (f) {
    case FEAT_WIFI:
        why = RPC_CAN_WIFI ? "This image was built without Wi-Fi."
                           : "This board has no wireless hardware.";
        break;
    case FEAT_BLUETOOTH:
        why = RPC_CAN_BLUETOOTH ? "This image was built without Bluetooth."
                                : "This board has no Bluetooth hardware.";
        break;
    case FEAT_BLELINK:
        why = !RPC_CAN_BLELINK ? "This board has no Bluetooth hardware."
            : !RPC_HAS_BLUETOOTH ? "This image was built without Bluetooth."
            : "This image was built without the Bluetooth link to RPC Studio, for room "
              "(./build.sh pico_w --with blelink builds it in).";
        break;
    case FEAT_BT_CLASSIC:
        why = !RPC_CAN_BT_CLASSIC ? "This board has no Bluetooth hardware."
            : "This image has Bluetooth LE but not Bluetooth Classic, which classic scans "
              "need (the Pico W's standard image leaves it out; ./build.sh pico_w --with "
              "btclassic builds it in, beside SSH).";
        break;
    case FEAT_BT_AUDIO:
        why = !RPC_CAN_BT_AUDIO ? "This board has no Bluetooth hardware."
            : "This image was built without Bluetooth audio (A2DP), which btaudio needs. "
              "On a Pico W it fits only without SSH and the microSD driver: ./build.sh "
              "pico_w --with btclassic,btaudio --without ssh,sd.";
        break;
    case FEAT_SSH:
        why = !RPC_CAN_WIFI ? "This board has no wireless hardware, so it has no SSH."
            : !RPC_HAS_WIFI ? "This image was built without Wi-Fi, so it has no SSH."
                            : "This image was built without SSH.";
        break;
    case FEAT_TUNNEL:
        why = !RPC_CAN_WIFI ? "This board has no wireless hardware."
            : !RPC_HAS_WIFI ? "This image was built without Wi-Fi."
            : "This image was built without package networking (UDP, TLS connections and the "
              "tunnel the tailnet package uses). The Pico W's standard image leaves it out: "
              "./build.sh pico_w --with tunnel builds it in.";
        break;
    case FEAT_SD:
        why = RPC_CAN_SD ? "This image was built without microSD support."
                         : "This board's image has no microSD support.";
        break;
    case FEAT_PERIPHERALS:
        why = "This image was built without the add-on drivers (nfc, ibutton, subghz, lora).";
        break;
    case FEAT_TABS:
        why = "This image was built without tabs. The Pico and Pico W leave them out to keep "
              "room in their firmware; ./build.sh pico --with tabs builds them in (a Pico W "
              "needs another feature out as well: --with tabs --without sd).";
        break;
    case FEAT_DRIVERS:
        why = "This image was built without drivers (the display hub and driver), for room.";
        break;
    }
    out_err("%s", why);
    return 1;
}
