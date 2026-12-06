#!/usr/bin/env bash
# Build a WebAssembly app for RPCortex from C.
#
#   wasm-sdk/c/build.sh hello.c [more.c ...] [-o hello.wasm]
#
# Needs a clang that targets wasm32 and its wasm-ld: wasi-sdk (unpacked
# anywhere; point WASI_SDK_PATH at it), or a system clang and lld. The C
# library comes from wasi-sdk's sysroot, but only its plain functions
# (memcpy, strlen, ...): anything that would import WASI, like printf, is
# refused by the OS when the app is installed.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
out=""
srcs=()
while [ $# -gt 0 ]; do
    case "$1" in
        -o) out="$2"; shift 2 ;;
        *)  srcs+=("$1"); shift ;;
    esac
done
[ ${#srcs[@]} -gt 0 ] || { echo "usage: $0 file.c [...] [-o app.wasm]" >&2; exit 2; }
[ -n "$out" ] || out="$(basename "${srcs[0]}" .c).wasm"

if [ -n "${WASI_SDK_PATH:-}" ]; then
    CC="$WASI_SDK_PATH/bin/clang"
    SYSROOT=(--sysroot="$WASI_SDK_PATH/share/wasi-sysroot")
elif command -v clang >/dev/null && command -v wasm-ld >/dev/null; then
    CC=clang
    SYSROOT=()
else
    echo "No wasm32 clang: install wasi-sdk and set WASI_SDK_PATH (see PACKAGES.md)." >&2
    exit 1
fi

# -mcpu=lime1: the WebAssembly 2.0 features the OS's runtime implements
#   (bulk memory, multi-value, sign extension, non-trapping float conversion,
#   extended constants), and nothing newer.
# -nostartfiles, --no-entry: no C runtime start-up; the OS calls rpc_main.
# stack-size: the app's C stack, inside its memory. 4 KB suits most apps.
# __heap_base, __data_end: exported so the runtime can see where the app's data
#   ends and give it exactly that much memory rather than a 64 KB page.
"$CC" --target=wasm32-wasip1 "${SYSROOT[@]}" -mcpu=lime1 -Os -I"$here" \
    -nostartfiles -Wl,--no-entry \
    -Wl,-z,stack-size=4096 \
    -Wl,--export=__heap_base -Wl,--export=__data_end \
    -Wl,--strip-all \
    -o "$out" "${srcs[@]}"
echo "$out: $(wc -c < "$out") bytes"
