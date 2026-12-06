// Loading and running one WebAssembly app (WAMR's classic interpreter).
#pragma once
#include <stdint.h>

// What one app may use, all told: its module, the runtime's structures for it,
// its linear memory and the interpreter's stack (wasmrt.cpp, "THE APP'S MEMORY
// IS A BUDGET"). As much as the board has free, less RPCW_SPARE for the OS, up
// to RPCW_BUDGET_MAX; an app that would need less than RPCW_BUDGET_MIN is not
// started.
#if defined(RPC_WASM_BUILTIN) && RPC_WASM_BUILTIN
// Built into a firmware with PSRAM (the ESP32-S3 N16R8: 8 MB): up to 4 MB,
// leaving the OS 512 KB. malloc keeps a block under 16 KB in the chip's own RAM
// and puts a larger one (an app's linear memory, once it is that big) in the
// PSRAM (sdkconfig.defaults). The 32 KB limit on an installed app's module
// stays: that is what lets the same .wasm install on every board.
#define RPCW_BUDGET_MAX (4096u * 1024u)
#define RPCW_SPARE      (512 * 1024)
#else
#define RPCW_BUDGET_MAX (64 * 1024)
#define RPCW_SPARE      (16 * 1024)
#endif
#define RPCW_BUDGET_MIN (8 * 1024)
// The interpreter's own stack for wasm frames and operands. Not the C stack of
// the app (that lives in its linear memory, sized by the linker).
#define RPCW_WASM_STACK 6144

// Exit codes besides the app's own.
#define RPCW_EXIT_FAILED      -1    // did not start: the reason is printed
#define RPCW_EXIT_TRAP        134   // trapped (the message is printed)
#define RPCW_EXIT_INTERRUPTED 130   // Ctrl+C or kill

struct RpcwStats {
    uint32_t budget;         // what this run was allowed
    uint32_t file_bytes;
    uint32_t memory_bytes;   // linear memory, after WAMR shrank it to what is used
    uint32_t peak;           // the most of it in use at once
    uint32_t load_us;
    uint32_t run_us;
};

// Runs `path` with argv[0..argc). `app` names it (registry keys, messages).
// Returns the app's exit code, or one of the RPCW_EXIT_* above.
int  wasmrt_run(const char *path, const char *app, int argc, char **argv, RpcwStats *stats);

// Loads and validates without running: every function body, every import
// against this runtime's API, and that the instance fits its budget. 0 when it
// would run; 1 when this runtime will not run it; 2 when there was not the
// memory (or another app was running) to find out. The reason is printed.
int  wasmrt_check(const char *path, RpcwStats *stats);

// A buffer for reading a module (wasm info), taken only while no app runs.
// Null when one does, or there is no memory. Give it back with
// wasmrt_scratch_done.
uint8_t *wasmrt_scratch(uint32_t cap);
void     wasmrt_scratch_done(uint8_t *p);
bool     wasmrt_busy(void);
