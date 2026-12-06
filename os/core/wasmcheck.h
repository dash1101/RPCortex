// A structural reading of a WebAssembly module, before anything runs it.
//
// `pkg install` reads a .wasm with this to learn what it is (its name, version
// and help line, from the "rpc_app" custom section) and to refuse what can
// never run here, cheaply and with a reason: not a module at all, cut short, a
// section that runs past the end, or an import from anywhere but the "rpc"
// module the runtime provides. The wasm package compiles the same file to read
// the same section when it registers an app's command.
//
// It is NOT the validator. The runtime (WAMR, in os/apps/wasm) validates every
// function body, type and index when it loads a module, and that is what stands
// between a hostile module and the board. This only has to be right about the
// bytes it reads, never read outside the buffer, and say no clearly.
//
// Pure: no allocation, no I/O, no hardware. Host-tested (os/host/wasmcheck_test).
#pragma once
#include <stdint.h>

// The custom section an app carries to say what it is, written by RPC_APP in
// wasm-sdk/c/rpc.h and rpc_app! in the Rust crate:
//
//     section name  "rpc_app"
//     payload       0x01, name, 0, version, 0, help, 0
//
// The first byte is the format, so a later one can add fields.
#define WASMCHECK_APP_SECTION "rpc_app"
#define WASMCHECK_APP_FORMAT  1

// The import module every import must come from (os/apps/wasm/imports.cpp).
#define WASMCHECK_IMPORT_MODULE "rpc"

enum WasmCheck {
    WASMCHECK_OK = 0,
    WASMCHECK_NOT_WASM,        // no "\0asm" magic
    WASMCHECK_BAD_VERSION,     // not binary format version 1
    WASMCHECK_TRUNCATED,       // a section or a field runs past the end
    WASMCHECK_BAD_SECTION,     // an unknown section id, or one out of order
    WASMCHECK_FOREIGN_IMPORT,  // an import from a module other than "rpc", or not a function
    WASMCHECK_BAD_APP_INFO,    // an "rpc_app" section that is malformed
};

struct WasmInfo {
    bool     has_app;          // an "rpc_app" section was found and is well formed
    char     name[20];         // [a-z][a-z0-9_-]*, as a command name
    char     version[12];
    char     help[48];
    uint32_t import_count;     // function imports, all from "rpc"
    uint32_t export_count;
    bool     has_memory;       // declares a memory (rather than having none)
    uint32_t mem_min_pages;    // its initial size, in its own pages
    bool     mem_growable;     // no maximum, or a maximum above the minimum
    bool     has_entry;        // exports "rpc_main" or "_start"
    // For WASMCHECK_FOREIGN_IMPORT: what was asked for, for the message.
    char     bad_module[24];
    char     bad_field[24];
};

WasmCheck   wasmcheck_parse(const uint8_t *buf, uint32_t len, WasmInfo *out);
const char *wasmcheck_str(WasmCheck rc);

// True for a name an app may register as its command: 1 to 19 characters, a
// lower-case letter first, then lower-case letters, digits, '-' and '_'.
bool        wasmcheck_name_ok(const char *name);

// True when the first bytes are a WebAssembly module's magic and version.
bool        wasmcheck_is_wasm(const uint8_t *buf, uint32_t len);
