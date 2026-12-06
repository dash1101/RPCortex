// WebAssembly apps in `pkg` (pkgwasm.cpp).
#pragma once

// True when the file starts like a WebAssembly module.
bool pkg_wasm_is(const char *file);
// True when /os/pkg/<name>.wasm is installed.
bool pkg_wasm_installed(const char *name);
// Whether the runtime package (wasm.app) is installed.
bool pkg_wasm_runtime_installed(void);
// `pkg install` for a .wasm (pkg_install_file sends it here by its first bytes).
bool pkg_wasm_install(const char *file, bool quiet, bool consume);
bool pkg_wasm_remove(const char *name);
