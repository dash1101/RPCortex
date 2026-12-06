// WebAssembly apps in `pkg` (pkgwasm.cpp).
#pragma once

// True when the file starts like a WebAssembly module.
bool pkg_wasm_is(const char *file);
// True when /os/pkg/<name>.wasm is installed.
bool pkg_wasm_installed(const char *name);
// Whether the runtime package (wasm.app) is installed. Always, where the
// runtime is built into the firmware.
bool pkg_wasm_runtime_installed(void);

// RPC_WASM_BUILTIN: 1 where the runtime is part of the firmware rather than a
// package, because the board cannot load one (the ESP32-S3: os/esp32 sets it).
// There `pkg install wasm` has nothing to fetch, and the runtime's commands are
// registered at boot (pkg_load_installed) and after each change by
// wasm_builtin_load (os/esp32/wasm_builtin.cpp).
#ifndef RPC_WASM_BUILTIN
#define RPC_WASM_BUILTIN 0
#endif
#if RPC_WASM_BUILTIN
void wasm_builtin_load(void);
bool wasm_builtin_busy(void);
#endif
// `pkg install` for a .wasm (pkg_install_file sends it here by its first bytes).
bool pkg_wasm_install(const char *file, bool quiet, bool consume);
bool pkg_wasm_remove(const char *name);
