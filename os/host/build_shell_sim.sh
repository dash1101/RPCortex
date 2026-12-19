#!/usr/bin/env bash
# Build the RPCortex browser simulator: the OS itself (boot, scheduler, filesystem,
# shell, built-in commands and apps) as one WebAssembly module, for the "Try it"
# page on rpc.novalabs.app. shellsim/shellsim.cpp says what is real and what is not.
#
#   ./build_shell_sim.sh [out.wasm]       default: ./rpcortex-sim.wasm
#
# Needs a C++ compiler that targets wasm32-wasi. Zig bundles one and installs from
# pip, so nothing is needed system-wide:
#
#   python3 -m venv .zigenv && .zigenv/bin/pip install ziglang
#   ZIG=".zigenv/bin/python -m ziglang" ./build_shell_sim.sh
#
# ZIG defaults to `zig` when that is on PATH. The page runs the module with a small
# WASI shim and JSPI (WebAssembly.Suspending), which is how a task waiting for a
# key or switching to another task gives the browser its turn; no other tooling.
#
# SIM_NAMES=1 builds with debug information and keeps it, so a fault in the
# browser's console names the C++ function it happened in. Not for publishing.
#
# Beside the module it writes <out>.json, the stamp the page shows: the OS version
# and the build the source was at, taken from the tree so it cannot go stale by hand.
set -eu
cd "$(dirname "$0")"
HERE=$PWD
OS=$(cd .. && pwd)
SPIKE=$OS/../loader-spike/firmware
LFS=$OS/../littlefs

OUT="${1:-rpcortex-sim.wasm}"
case "$OUT" in /*) ;; *) OUT="$HERE/$OUT" ;; esac
if [ -z "${ZIG:-}" ]; then
    if command -v zig >/dev/null 2>&1; then ZIG=zig
    else echo "build_shell_sim.sh: set ZIG to a zig command (see the header)"; exit 1; fi
fi

# --- what it is ------------------------------------------------------------------
ver() { sed -n "s/^#define $1 *\"\([^\"]*\)\".*/\1/p" "$OS/kernel/kernel.h" | head -1; }
BUILD=$(git -C "$OS/.." rev-list --count HEAD 2>/dev/null || echo 0)
COMMIT=$(git -C "$OS/.." rev-parse --short=8 HEAD 2>/dev/null || echo nogit)
DIRTY=$(git -C "$OS/.." status --porcelain --untracked-files=no 2>/dev/null | head -1)
[ -n "$DIRTY" ] && COMMIT="$COMMIT+"
VERSION="v$(ver RPC_OS_MAJOR).$(ver RPC_OS_MINOR).$BUILD$(ver RPC_OS_SUFFIX)"
CODENAME=$(ver RPC_OS_CODENAME)
STAMP="RPCortex $VERSION \"$CODENAME\", build $BUILD ($COMMIT)"

# --- the sources ------------------------------------------------------------------
#
# The ESP32-S3's list (os/esp32/main/CMakeLists.txt), which is the portable OS, less
# what needs a radio, TLS or USB. The stand-ins a Pico image uses for a feature it
# was built without answer for those (net_off.cpp and the rest), and they say the
# simulator has none (RPC_SIM_MISSING). usbdrive, hid and link are replaced by
# shellsim.cpp's stand-ins; update.cpp, power.cpp and the RP2 platform files by
# shellsim.cpp itself.
CORE="path repoindex pkgcompat fatapp tui tuikey tuilist iostat rps cmdline interrupt advice
    stagesink featset svcpolicy powerpolicy framebuf task latency lock logring crashlog idle
    residency pkgcache pktring sbxladder clockcfg bus secret protect blackbox phasetrace joblist
    detach perms sudo lineedit fmt civil scanint sysapps pkgindex wasmcheck textcore history
    sha256 sha512 ed25519 relsig imagecheck b64 linkreq updchan registry users ident persist out
    banner vmem arena mpu ptrcheck governor rheap pager autoswap httpfetch httpparse redirect"
SHELLF="command session fs netlock apps pkg pkgrepo pkgwasm sysapps sysapps_builtin editor rpscmd
    text user help imagefeatures featurescmd swap ps logcmd devkey fsguard stock jobs fsinit
    shell tips sys diag tuiterm iostatcmd buscmd httpclient pkgfetch update_net
    net_off radio_off netpkg_off ssh_off bt_off blelink_off sd_off periph_off tabs_off
    swappage_off drivers_off"

SRCS=""
for f in $CORE;   do SRCS="$SRCS core/$f.cpp"; done
for f in $SHELLF; do SRCS="$SRCS shell/$f.cpp"; done
SRCS="$SRCS main.cpp api.cpp kernel/kernel.cpp heap_rp2.cpp host/shellsim/heap_arena.S"
SRCS="$SRCS ../loader-spike/firmware/loader.cpp ../loader-spike/firmware/pkgslot.cpp"
SRCS="$SRCS ../loader-spike/firmware/storage.cpp ../littlefs/lfs.c ../littlefs/lfs_util.c"
SRCS="$SRCS host/shellsim/shellsim.cpp host/shellsim/shellsim_apps.cpp"

# --- how it is built --------------------------------------------------------------
GEN=$(mktemp -d)
trap 'rm -rf "$GEN"' EXIT

# The features table `features` prints (core/featset.h): a Pico 2's, the RP2350 board
# with no radio, with everything that needs hardware left out.
RPC_FEATURE_SIZES=/dev/null python3 "$OS/../tools/features.py" ctable pico2 \
    --without sd,peripherals,tabs,drivers --out "$GEN/featuretab.inc"

MISSING="Not in the browser simulator. This needs a real board."
# The heap's arena (heap_arena.S), about what a Pico 2 W has free for one, and the
# boot stack, which becomes the idle task (each other task runs on the block the
# scheduler allocates for it, as on a board).
SIM_HEAP=430080
SIM_STACK=262144
DEFS=(
    -DPICO_BOARD=\"browser\" "-DRPC_ARCH=\"WebAssembly\"" "-DRPC_CPU=\"your browser\""
    -DRPC_BUILD_ID=\"$COMMIT\" -DRPC_OS_BUILD=\"$BUILD\"
    "-DSIM_STAMP=\"$(printf '%s' "$STAMP" | sed 's/"/\\"/g')\""
    -DLFS_NO_DEBUG=1 -DLFS_NO_WARN=1 -DLFS_NO_ERROR=1 -DLFS_NO_ASSERT=1
    # A 16 MB chip (os/esp32/compat) with the filesystem in its last 2 MB: the size
    # a Pico 2 W has. No package slots: nothing here can run a native package.
    "-DRPC_FW_RESERVE=(14*1024*1024)" -DRPC_PKG_SLOT_COUNT=0
    -DRPC_HAS_WIFI=0 -DRPC_HAS_BLUETOOTH=0 -DRPC_HAS_BLELINK=0 -DRPC_HAS_BT_CLASSIC=0
    -DRPC_HAS_BT_AUDIO=0 -DRPC_HAS_SSH=0 -DRPC_HAS_TUNNEL=0 -DRPC_HAS_SD=0
    -DRPC_HAS_PERIPHERALS=0 -DRPC_HAS_TABS=0 -DRPC_HAS_DRIVERS=0 -DRPC_HAS_CYW43=0
    -DRPC_CAN_WIFI=0 -DRPC_CAN_BLUETOOTH=0 -DRPC_CAN_BLELINK=0 -DRPC_CAN_BT_CLASSIC=0
    -DRPC_CAN_BT_AUDIO=0 -DRPC_CAN_SSH=0 -DRPC_CAN_TUNNEL=0 -DRPC_CAN_SD=0
    -DRPC_CAN_PERIPHERALS=0 -DRPC_CAN_TABS=0 -DRPC_CAN_DRIVERS=0 -DRPC_STD_SSH=0
    -DRPC_FEATURES=\"\" -DRPC_IMAGE_VARIANT=\"browser\"
    -DRPC_OTA_IMAGES=1 -DRPC_FEATURE_SWITCH=0 -DRPC_SYSAPPS_BUILTIN=1
    -DRPC_HELP_DETAIL=1 -DRPC_STOCK_INDEX=0
    "-DRPC_PORT_PENDING=\"$MISSING\"" "-DRPC_SIM_MISSING=\"$MISSING\""
    -DSIM_MAIN_STACK=$SIM_STACK
)
INC=(-I"$HERE/shellsim/compat" -I"$OS/esp32/compat" -I"$GEN" -I"$OS" -I"$OS/core"
     -I"$OS/shell" -I"$OS/kernel" -I"$OS/include" -I"$SPIKE" -I"$LFS")

# -Os: a visitor downloads it. No exceptions or RTTI, as on a board.
DBG=(); [ "${SIM_NAMES:-0}" = 1 ] && DBG=(-g)
compile() {
    local src=$1 obj=$2 extra=("${DBG[@]}")
    case "$src" in
        # Read flash through rpc_flash_read, and leave out the RP2's peripheral
        # calls: the ESP32's arrangement for these two files, which the simulator
        # shares.
        */storage.cpp|api.cpp) extra+=(-DESP_PLATFORM) ;;
        # main() is the boot; the page enters through sim_main (shellsim.cpp).
        main.cpp) extra+=(-Dmain=rpc_main) ;;
        # The static-memory report reads the RP2 linker's names for where static
        # data starts and ends; these are WebAssembly's (wasm-ld defines them).
        shell/sys.cpp) extra+=(-D__data_start__=__global_base -D__bss_start__=__global_base
                              -D__end__=__data_end -D__bss_end__=__data_end) ;;
    esac
    case "$src" in
        *.S) $ZIG cc -target wasm32-wasi -DSIM_HEAP_BYTES=$SIM_HEAP -c "$src" -o "$obj" ;;
        *.c) $ZIG cc -target wasm32-wasi -std=c99 -Os -w "${DEFS[@]}" "${extra[@]}" "${INC[@]}" -c "$src" -o "$obj" ;;
        *)   $ZIG c++ -target wasm32-wasi -std=c++17 -Os -fno-exceptions -fno-rtti -w \
                 "${DEFS[@]}" "${extra[@]}" "${INC[@]}" -c "$src" -o "$obj" ;;
    esac
}

cd "$OS"
mkdir -p "$GEN/obj"
FAIL=0
JOBS=$(nproc 2>/dev/null || echo 4)
OBJS=()
for s in $SRCS; do
    o="$GEN/obj/$(echo "$s" | tr '/.' '__').o"
    OBJS+=("$o")
    ( compile "$s" "$o" > "$o.log" 2>&1 || { echo "build_shell_sim.sh: $s failed:"; cat "$o.log"; exit 1; } ) &
    while [ "$(jobs -r | wc -l)" -ge "$JOBS" ]; do sleep 0.05; done
done
for j in $(jobs -p); do wait "$j" || FAIL=1; done
[ "$FAIL" -eq 0 ] || exit 1

# The exported stack pointer is what the page saves and restores when it switches tasks.
$ZIG c++ -target wasm32-wasi -mexec-model=reactor "${OBJS[@]}" -o "$OUT" \
    $([ "${SIM_NAMES:-0}" = 1 ] || echo "-Wl,--strip-all") \
    -Wl,--no-entry -Wl,-z,stack-size=$SIM_STACK \
    -Wl,--export=__stack_pointer

printf '{"stamp": "%s", "version": "%s", "build": %s, "commit": "%s"}\n' \
    "$(printf '%s' "$STAMP" | sed 's/"/\\"/g')" "$VERSION" "$BUILD" "$COMMIT" > "${OUT%.wasm}.json"
echo "built $OUT ($(wc -c < "$OUT") bytes): $STAMP"
