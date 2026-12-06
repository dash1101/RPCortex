// The "rpc" import module: what a WebAssembly app can ask the OS for.
//
// wasm-sdk/c/rpc.h is the same list from the app's side, and PACKAGES.md
// ("WebAssembly apps") describes each call. The rules every call here keeps:
//
//   * Every pointer an app passes is an offset into ITS linear memory, and is
//     checked against that memory's current size before anything reads or
//     writes through it (rpcw_span). One that is outside traps the app with a
//     message; it never reaches the OS.
//   * Strings are (pointer, length) pairs, never NUL-terminated, so a C app and
//     a Rust app pass them the same way and nothing scans memory looking for an
//     end.
//   * Nothing here takes the app's bytes as a format string.
//
// Versioning: the module is "rpc", API RPCW_API_MAJOR.RPCW_API_MINOR. A new
// call is a new name (a minor bump; an app built against it is refused by an
// older runtime, by name, before it starts). Changing what an existing name
// does is a new module name ("rpc2"), never an edit here.
#pragma once
#include <stdint.h>
#include "wasm_export.h"

#define RPCW_API_MAJOR 1
#define RPCW_API_MINOR 0

// What one run of an app is: its arguments and its name (the registry keys it
// may use are its own: "Wasm.<name>.<key>"). One app runs at a time.
struct RpcwRun {
    int          argc;
    char       **argv;
    const char  *app;
    bool         exited;       // rpc.exit was called
    int          exit_code;
    bool         interrupted;  // stopped by Ctrl+C or kill (rpcwasm_poll)
    bool         tui_open;     // rpc.tui_begin without its tui_end: closed for it
};

// Registers the module with the runtime. Call once after wasm_runtime_full_init.
bool rpcw_imports_register(void);
void rpcw_imports_begin(RpcwRun *run);
void rpcw_imports_end(void);

// The bounds check every pointer goes through. True when [off, off+len) lies
// inside a memory of `size` bytes. Exposed so the host test can hold it to
// that, edges and overflow included.
bool rpcw_span_ok(uint64_t size, uint32_t off, uint32_t len);

// The interpreter's hook (wasm_interp_classic.c, WASM_RPC_POLL): false stops
// the app. How many branches pass between two calls.
#define RPCW_POLL_EVERY 4096
extern "C" uint32_t rpcw_poll_countdown;
