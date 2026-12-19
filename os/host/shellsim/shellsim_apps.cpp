// Packages built into the browser simulator, beside the system ones (top, fetch and
// settings, which shell/sysapps_builtin.cpp builds in as on the ESP32-S3).
//
// A board downloads these from the package index and loads them as ARM code. There
// is no ARM here, so the simulator compiles their sources in, the same way
// sysapps_builtin.cpp does: each in a namespace of its own, app_main renamed, the
// package header a plain constant, and the commands registered as built-ins (no
// owner). They call the same fw_* functions (os/api.cpp) a loaded package calls.
//
// Only packages that work with nothing attached are here: calc, greet, the file
// explorer, htop, sysmon and the TUI demo. Ones that drive hardware or the network
// would only print that they cannot.
#include "rpc_app.h"
#include "rpc_tui.h"
#include "task.h"

#include <stdio.h>
#include <string.h>

#undef RPC_APP_VER_FLAGS
#define RPC_APP_VER_FLAGS(appname, ver, fl) [[maybe_unused]] static const char kSimAppName[] = appname

namespace sim_calc {
#define app_main sim_calc_main
#include "../../apps/calc/calc.cpp"
#undef app_main
}
namespace sim_greet {
#define app_main sim_greet_main
#include "../../apps/greet/greet.cpp"
#undef app_main
}
namespace sim_fileexp {
#define app_main sim_fileexp_main
#include "../../apps/fileexp/fileexp.cpp"
#undef app_main
}
namespace sim_htop {
#define app_main sim_htop_main
#include "../../apps/htop/htop.cpp"
#undef app_main
}
namespace sim_sysmon {
#define app_main sim_sysmon_main
#include "../../apps/sysmon/sysmon.cpp"
#undef app_main
}
namespace sim_tuidemo {
#define app_main sim_tuidemo_main
#include "../../apps/tuidemo/tuidemo.cpp"
#undef app_main
}

void sim_apps_load(void) {
    TaskShell *ts = task_shell();
    void *owner = ts->app_owner;
    ts->app_owner = nullptr;             // built-ins: see sysapps_builtin.cpp
    sim_calc::sim_calc_main(0);
    sim_greet::sim_greet_main(0);
    sim_fileexp::sim_fileexp_main(0);
    sim_htop::sim_htop_main(0);
    sim_sysmon::sim_sysmon_main(0);
    sim_tuidemo::sim_tuidemo_main(0);
    ts->app_owner = owner;
}
