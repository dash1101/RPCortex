// Desc: The whole Phylax D1 package as ONE translation unit, for the hosts that drive the runner.
// File: novapkg_all.inc
//
// Every file the package is built from, in the order the tests compile them. The
// screens' state is static to each file, so a harness that wants to drive the
// runner has to be in the same unit as the package; this is the list, kept in one
// place so a new source file is added once. novagui_test and novashots predate
// it and carry their own copies; sim_wasm.cpp is the first user.
//
// Include fakefw_d1.inc (or a wrapper of it) BEFORE this: the package calls
// fw_* and the harness is what answers.
#ifndef NOVAPKG_ALL_INC
#define NOVAPKG_ALL_INC

#include "../apps/phylaxd1/novacore.cpp"
#include "../apps/phylaxd1/novacanvas.cpp"
#include "../apps/phylaxd1/novaicons.cpp"
#include "../apps/phylaxd1/phylaxboard.cpp"
#include "../apps/phylaxd1/novamodtab.cpp"
#include "../apps/phylaxd1/novalog.cpp"
#include "../apps/phylaxd1/novanotify.cpp"
#include "../apps/phylaxd1/novapower.cpp"
#include "../apps/phylaxd1/display.cpp"
#include "../apps/phylaxd1/novainput.cpp"
#include "../apps/phylaxd1/novaui.cpp"
#include "../apps/phylaxd1/novaapps.cpp"
#include "../apps/phylaxd1/novabootcheck.cpp"
#include "../apps/phylaxd1/novagui_tools.cpp"
#include "../apps/phylaxd1/novagui_system.cpp"
#include "../apps/phylaxd1/novakeys.cpp"
#include "../apps/phylaxd1/novagui_wifi.cpp"
#include "../apps/phylaxd1/novagui_files.cpp"
#include "../apps/phylaxd1/novagui_settings.cpp"
#include "../apps/phylaxd1/novagui_ops.cpp"
#include "../apps/phylaxd1/novagui_apps.cpp"
#include "../apps/phylaxd1/novagui_ble.cpp"
#include "../apps/phylaxd1/novagui_media.cpp"
#include "../apps/phylaxd1/novagui_contact.cpp"
#include "../apps/phylaxd1/novagui_nfc.cpp"
#include "../apps/phylaxd1/novasub.cpp"
#include "../apps/phylaxd1/novair.cpp"
#include "../apps/phylaxd1/novanfc.cpp"
#include "../apps/phylaxd1/novanfcdump.cpp"
#include "../apps/phylaxd1/novaoui.cpp"
#include "../apps/phylaxd1/novatotp.cpp"
#include "../apps/phylaxd1/novagps.cpp"
#include "../apps/phylaxd1/novawigle.cpp"
#include "../apps/phylaxd1/novagui_codes.cpp"
#include "../apps/phylaxd1/novagui_extras.cpp"
#include "../apps/phylaxd1/novagui_radios.cpp"
#include "../apps/phylaxd1/novagui_sensors.cpp"
#include "../apps/phylaxd1/novagui_usb.cpp"
#include "../apps/phylaxd1/novagui_tasks.cpp"
#include "../apps/phylaxd1/novagui.cpp"

#endif  // NOVAPKG_ALL_INC
