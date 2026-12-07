// The system packages, compiled into the firmware: for a port that cannot load a
// package (the ESP32-S3, ESP32.md), whose slot has the room.
//
// The same sources as the packages (os/apps/top, fetch, settings), written against
// rpc_app.h and calling the same fw_* functions, which are ordinary functions in
// this firmware (api.cpp). Each goes in a namespace of its own, the way
// os/host/packages_test.cpp compiles packages together; app_main is extern "C"
// and has no namespace to hide in, so it is renamed. The package header
// (RPC_APP_VER_FLAGS) becomes a plain constant: there is no loader to read it.
//
// Registered as built-ins (no owner), like the WebAssembly runtime built into the
// same port (os/esp32/wasm_builtin.cpp): a command with an owner is run through
// the package loader, which has nothing loaded. Each still gets the level the
// firmware's table gives it (rpc_register_command, core/sysapps.h).
// DEVICE-UNCONFIRMED: built for the ESP32-S3, not yet run on one.
#include "rpc_app.h"
#include "rpc_tui.h"
#include "task.h"

#include <stdio.h>
#include <string.h>

#undef RPC_APP_VER_FLAGS
#define RPC_APP_VER_FLAGS(appname, ver, fl) [[maybe_unused]] static const char kSysAppName[] = appname

namespace sys_top {
#define app_main sys_top_main
#include "../apps/top/top.cpp"
#undef app_main
}
namespace sys_fetch {
#define app_main sys_fetch_main
#include "../apps/fetch/fetch.cpp"
#undef app_main
}
namespace sys_settings {
#define app_main sys_settings_main
#include "../apps/settings/settings.cpp"
#undef app_main
}

void sysapps_builtin_load(void) {
    TaskShell *ts = task_shell();
    void *owner = ts->app_owner;
    ts->app_owner = nullptr;             // built-ins: see above
    sys_top::sys_top_main(0);
    sys_fetch::sys_fetch_main(0);
    sys_settings::sys_settings_main(0);
    ts->app_owner = owner;
}
