/*
 * How WAMR is built for RPCortex: forced into every one of its files with
 * -include, by os/CMakeLists.txt (the wasm package), os/esp32 (built into the
 * ESP32-S3's firmware) and os/host/run_all.sh (the host tests), so the three
 * cannot drift apart.
 *
 * The classic interpreter and nothing else: no AOT, no JIT, no WASI, no
 * threads, no logging. Bulk memory and the overlong call_indirect encoding are
 * on because today's clang and rustc emit them by default. Linear memory is
 * shrunk to what a module uses when it never grows it (SHRUNK_MEMORY), which is
 * what lets an app on a Pico have a few kilobytes instead of a 64 KB page.
 * WASM_RPC_POLL is this tree's one patch to the interpreter (os/wamr/README.md).
 */
#ifndef RPC_WAMR_CONFIG_H
#define RPC_WAMR_CONFIG_H

#define BH_PLATFORM_RPC 1
#define BH_MALLOC wasm_runtime_malloc
#define BH_FREE wasm_runtime_free
#define WASM_ENABLE_INTERP 1
#define WASM_ENABLE_FAST_INTERP 0
#define WASM_ENABLE_AOT 0
#define WASM_ENABLE_JIT 0
#define WASM_ENABLE_LIBC_BUILTIN 0
#define WASM_ENABLE_LIBC_WASI 0
#define WASM_ENABLE_LOG 0
#define WASM_ENABLE_SHRUNK_MEMORY 1
#define WASM_ENABLE_BULK_MEMORY 1
#define WASM_ENABLE_BULK_MEMORY_OPT 1
#define WASM_ENABLE_CALL_INDIRECT_OVERLONG 1
#define WASM_ENABLE_LABELS_AS_VALUES 1
#define WASM_DISABLE_HW_BOUND_CHECK 1
#define WASM_DISABLE_STACK_HW_BOUND_CHECK 1
#define WASM_DISABLE_WAKEUP_BLOCKING_OP 1
#define WASM_RPC_POLL 1
#define WA_MATH 1

#if defined(__thumb__)
#define BUILD_TARGET_THUMB 1
#elif defined(__XTENSA__)
#define BUILD_TARGET_XTENSA 1
#elif defined(__x86_64__)
#define BUILD_TARGET_X86_64 1
#elif defined(__aarch64__)
#define BUILD_TARGET_AARCH64 1
#endif

#endif
