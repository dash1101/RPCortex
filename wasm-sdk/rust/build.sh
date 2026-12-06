#!/usr/bin/env bash
# Build a WebAssembly app for RPCortex from a Rust crate.
#
#   wasm-sdk/rust/build.sh <crate dir> [-o app.wasm]
#
# Needs Rust with the wasm32-unknown-unknown target
# (rustup target add wasm32-unknown-unknown). The crate is a no_std cdylib that
# depends on wasm-sdk/rust/rpc; examples/hello is the smallest one.
set -euo pipefail
dir="${1:?usage: $0 <crate dir> [-o app.wasm]}"
shift
out=""
[ "${1:-}" = "-o" ] && out="$2"

# lime1: the WebAssembly 2.0 features the OS's runtime implements, and nothing
#   newer (rustc's default also turns on reference types, which it does not).
# stack-size: the app's stack, inside its memory; Rust's default is 1 MB.
# __heap_base, __data_end: exported so the runtime gives the app exactly the
#   memory it uses rather than whole 64 KB pages.
export RUSTFLAGS="-C target-cpu=lime1 -C link-arg=-zstack-size=4096 \
 -C link-arg=--export=__heap_base -C link-arg=--export=__data_end"
cargo build --release --target wasm32-unknown-unknown --manifest-path "$dir/Cargo.toml"

name=$(sed -n 's/^name *= *"\(.*\)"/\1/p' "$dir/Cargo.toml" | head -1 | tr '-' '_')
target_dir=$(cargo metadata --format-version 1 --no-deps --manifest-path "$dir/Cargo.toml" \
             | sed -n 's/.*"target_directory":"\([^"]*\)".*/\1/p')
built="$target_dir/wasm32-unknown-unknown/release/$name.wasm"
[ -n "$out" ] || out="$(basename "$dir").wasm"
cp "$built" "$out"
echo "$out: $(wc -c < "$out") bytes"
