// The WebAssembly runtime, built into the firmware.
//
// On the Picos the runtime is a package (os/apps/wasm, `pkg install wasm`) that
// loads on demand. The ESP32-S3 cannot load a package (there is no Xtensa
// loader yet, ESP32.md), so the same sources are compiled into this firmware
// instead, and the same .wasm apps install and run here as on a Pico: nothing
// in an app is machine code. The package's app_main is renamed wasm_pkg_main by
// the build (it would collide with ESP-IDF's entry point).
//
// Its commands are registered as built-ins (no owner). A command with an owner
// is run through the package loader, which would find no loaded package and
// refuse it; and there is nothing to sweep at an unload, because nothing
// unloads. wasm.cpp takes its own commands back (cmd_remove_fn) before it
// registers them again.
#include "pkgwasm.h"
#include "task.h"

extern "C" int wasm_pkg_main(int arg);   // os/apps/wasm/wasm.cpp's app_main
bool wasmrt_busy(void);                  // os/apps/wasm/wasmrt.cpp

// At boot (pkg_load_installed) and after `pkg install` or `pkg remove` of an
// app: one command per app in /os/pkg/wasm.idx, and `wasm`.
void wasm_builtin_load(void) {
    TaskShell *ts = task_shell();
    void *owner = ts->app_owner;
    ts->app_owner = nullptr;             // built-ins: see above
    wasm_pkg_main(0);
    ts->app_owner = owner;
}

// An app is running (or `wasm info` holds the runtime): its commands stay as
// they are until the next boot, as on a Pico while the package is resident.
bool wasm_builtin_busy(void) { return wasmrt_busy(); }
