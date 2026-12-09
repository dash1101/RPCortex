# WAMR, vendored

The WebAssembly Micro Runtime from the Bytecode Alliance, release **WAMR-2.4.6**
(commit 0fa4211, 2026-11-17), from
https://github.com/bytecodealliance/wasm-micro-runtime. Apache License 2.0 with
the LLVM exception: `LICENSE`, and `ATTRIBUTIONS.md` for the parts that came from
elsewhere (the math library is FreeBSD's msun: `core/shared/platform/common/math/COPYRIGHT`).

It is the interpreter behind the `wasm` package (`os/apps/wasm`), and the ESP32-S3
firmware compiles the same sources in (`os/esp32/wasm_builtin.cpp`). Only what that
build compiles is here: the classic interpreter, its loader and runtime, the
common runtime, the memory allocator, the utilities it uses and the math library,
plus the headers those include. No AOT, JIT, fast interpreter, WASI or thread
manager. How it is configured is one header,
`os/apps/wasm/platform/rpc_wamr_config.h`; the platform layer WAMR asks every
port for is `os/apps/wasm/platform/platform_internal.h` and
`os/apps/wasm/wamr_platform.cpp`.

## Changes from upstream

Two, each marked `RPCortex` where it is made:

- **`WASM_RPC_POLL`** (`core/iwasm/interpreter/wasm_interp_classic.c`): the
  interpreter's branch, `br_if`, `br_table` and call opcodes count down a shared
  counter and, every `RPCW_POLL_EVERY` of them, call `rpcw_poll()`
  (os/apps/wasm/imports.cpp), which answers whether to go on. That is how Ctrl+C
  and `kill` reach an app that never calls the OS, how the watchdog hears that
  the task is alive, and how other tasks on the core get a turn. Upstream has
  the same check sites for its thread manager (`CHECK_SUSPEND_FLAGS`); the patch
  widens their `#if` to include `WASM_RPC_POLL` and defines the check for it.
- **`WASM_ENABLE_CALL_INDIRECT_OVERLONG`** (`wasm_loader.c` twice,
  `wasm_interp_classic.c` once): `call_indirect`'s table index is read as a
  LEB128 rather than a single byte. Today's clang and rustc target "lime1" by
  default, which encodes table 0 as `0x80 0x80 0x80 0x80 0x00`; 2.4.6 accepts
  that only with reference types on, which costs 7 KB of this package's code.
  The loader still refuses any table but 0. Upstream's main branch has an option
  of this name; this is the same idea for 2.4.6, and goes when a release has it.

To take a newer release: copy the same files from it, re-apply those changes
(search for `RPCortex`), then run `os/host/run_all.sh wasmrt`: its spinning-app
case fails without the first, and its overlong `call_indirect` case without the
second.
