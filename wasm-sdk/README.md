# WebAssembly apps for RPCortex

An app built here is one `.wasm` file that runs the same on every board with the
WebAssembly runtime: the Pico, Pico 2 and Pico 2 W through the `wasm` package
(`sudo pkg install wasm`), and the ESP32-S3, whose firmware has it built in. The
Pico W has too little memory for it. An installed app is at most 32 KB. PACKAGES.md, "WebAssembly apps", is the
reference: what an app can call, how much memory it gets, and how it is
installed. This directory is the part a developer copies from.

```
c/rpc.h                the whole C API: one header, no library
c/build.sh             c/build.sh app.c -o app.wasm
c/examples/hello.c     prints a greeting, the board and its arguments
c/examples/bench.c     the benchmark (nativebench is the same C, native)
c/examples/linecount.c lines, words and bytes in a file, read in pieces
c/examples/spin.c      loops until stopped: Ctrl+C works on any app
c/rpc_app_wasm.cpp     a native package (rpc_app.h) as a wasm app: tools/pkgwasm.py builds it
c/rpc_app_wasm.h       which fw_* calls carry over to a wasm app, and what the others answer
rust/rpc/              the Rust crate (no_std, no allocator)
rust/build.sh          rust/build.sh <crate dir> -o app.wasm
rust/examples/hello/   the C hello, in Rust
rust/examples/keys/    a small full-screen app: arrow keys move a marker
```

What to install:

- **C**: [wasi-sdk](https://github.com/WebAssembly/wasi-sdk/releases), unpacked
  anywhere, with `WASI_SDK_PATH` pointing at it. Any clang with the wasm32 target
  and `wasm-ld` works too. Only wasi-sdk's plain C library functions are usable
  (`memcpy`, `strlen`, ...): an app that calls `printf` or `malloc` imports WASI,
  which the OS does not provide, and is refused at install.
- **Rust**: `rustup target add wasm32-unknown-unknown`.

Then:

```
wasm-sdk/c/build.sh wasm-sdk/c/examples/hello.c -o hello.wasm
wasm-sdk/rust/build.sh wasm-sdk/rust/examples/hello -o hello-rs.wasm
tools/wasmcheck.py hello.wasm            what the package index checks
rpc install hello.wasm                   or copy it over and: sudo pkg install hello.wasm
hello
```

`wasm run /path/to/app.wasm` runs one without installing it, and `wasm run -v`
adds its memory and timing. A relative path an app passes to a file call is taken
from the shell's working directory.
