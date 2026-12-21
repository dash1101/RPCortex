#!/usr/bin/env bash
# Host test runner for the v2 core.
#
# Everything under os/core is deliberately free of hardware headers so it can be
# compiled and run on the host — that is the only way this OS gets tested at all
# when no board is attached. Each test names the sources it needs below; there is
# no build system here on purpose, because a test you can run with one script is
# a test that actually gets run.
#
#   ./run_all.sh                    every suite and check (what ./build.sh runs)
#   ./run_all.sh perms_test sd      only the C++ suites named (a name is enough:
#                                   "sd" runs every suite with sd in its name)

set -u
ONLY="$*"
# A suite runs when no names were given, or when one of them is part of its name.
want() {
    [ -z "$ONLY" ] && return 0
    local n
    for n in $ONLY; do [[ "$1" == *"$n"* ]] && return 0; done
    return 1
}
cd "$(dirname "$0")"

CORE=../core
SHELL_DIR=../shell
SPIKE=../../loader-spike/firmware
INC="-I.. -I$CORE -I$SHELL_DIR -I../include -I../kernel -I$SPIKE"
CXX="${CXX:-g++} -std=c++17 -Wall -Wextra -Wno-unused-parameter -g -fsanitize=address,undefined"
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT

# Make UndefinedBehaviorSanitizer ABORT on the first diagnostic instead of its
# default, which is to print the line and keep going. Without this a misaligned
# load or a signed overflow logs a "runtime error" to stderr and the test still
# prints "ok" and exits 0 — the defect is reported to nobody and fails nothing.
# A test that cannot fail is not a test; this is what makes the sanitizer runs
# gate the build. (ASan already aborts by default.)
export UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1:${UBSAN_OPTIONS:-}"

# test name -> extra sources
declare -A SRC=(
    [path_test]="$CORE/path.cpp"
    [imagecheck_test]="$CORE/imagecheck.cpp"
    [httpparse_test]="$CORE/httpparse.cpp"
    [repoindex_test]="$CORE/repoindex.cpp $CORE/fatapp.cpp"
    [pkgcompat_test]="$CORE/pkgcompat.cpp $CORE/repoindex.cpp $CORE/fatapp.cpp"
    [fatapp_test]="$CORE/fatapp.cpp"
    [stockindex_test]=""
    [pagelz_test]="$CORE/pagelz.cpp $CORE/vterm.cpp $CORE/scrollback.cpp"
    [preempt_test]="$CORE/preempt.cpp"
    [joinguard_test]="$CORE/joinguard.cpp"
    [tlsq_test]="$CORE/tlsq.cpp"
    [httpdetail_test]="$CORE/httpdetail.cpp"
    [mpu_test]="$CORE/mpu.cpp"
    # The package source is INCLUDED by the test rather than linked: its scanners
    # are static, and they are the part that fails without saying so.
    [websearch_test]=""
    [browse_test]=""
    [ablayout_test]=""
    # The sector a same-build A/B switch keeps, and the check that puts it back.
    [abkeep_test]="$CORE/abkeep.cpp $CORE/sha256.cpp"
    [relsig_test]="$CORE/relsig.cpp $CORE/ed25519.cpp $CORE/sha512.cpp $CORE/b64.cpp $CORE/sha256.cpp"
    [httpd_test]=""
    # Ported from v1: the same three, each with its package source included and
    # a fake underneath it — a filesystem in a map, a screen of cells, a device
    # that answers about itself.
    [backup_test]=""
    [fileexp_test]=""
    [editor_test]=""
    [sysmon_test]=""
    # The tailnet package: its cryptography against RFC 8439, 7748 and 7693 and
    # against vectors from independent implementations (gen_tailnet_vectors.py).
    # The tunnel interface's packet ring (shell/netpkg.cpp), against a queue.
    [pktring_test]="$CORE/pktring.cpp"
    [bus_test]="$CORE/bus.cpp"
    [localdns_test]="$CORE/localdns.cpp"
    [tailnet_crypto_test]="../apps/tailnet/tn_crypto.cpp ../apps/tailnet/x25519.cpp"
    # Its parsers, fed in pieces: the JSON reader, HPACK (RFC 7541's examples) and
    # HTTP/2 framing, the network map and its deltas, the packet filter.
    [tailnet_proto_test]="../apps/tailnet/tn_json.cpp ../apps/tailnet/tn_h2.cpp ../apps/tailnet/tn_netmap.cpp"
    # Its data plane, two engines talking: what WireGuard and the filter must refuse.
    [tailnet_wg_test]="../apps/tailnet/tn_engine.cpp ../apps/tailnet/tn_derp.cpp ../apps/tailnet/tn_netmap.cpp ../apps/tailnet/tn_json.cpp ../apps/tailnet/tn_crypto.cpp ../apps/tailnet/x25519.cpp"
    [arena_test]="$CORE/arena.cpp"
    [rheap_test]="$CORE/rheap.cpp"
    [pager_test]="$CORE/pager.cpp $CORE/rheap.cpp"
    [autoswap_test]="$CORE/autoswap.cpp"
    [heapsim_test]="$CORE/rheap.cpp"
    [heaptrace_test]="$CORE/heaptrace.cpp"
    [fatview_test]="$CORE/fatview.cpp"
    [fatimage_test]="$CORE/fatview.cpp"
    [fat12_test]="$CORE/fat12.cpp $CORE/fatview.cpp"
    # The memory card, in its two host-testable halves: the filesystem on it,
    # against volumes fsck.fat is asked to approve of, and the command sequence
    # that brings a card up, against a fake card written from the specification.
    # What is left needs a card and is marked DEVICE-UNCONFIRMED in sdcard_rp2.cpp.
    [fatro_test]="$CORE/fatro.cpp"
    [sdproto_test]="$CORE/sdproto.cpp"
    [blockcache_test]="$CORE/blockcache.cpp"
    [ptrcheck_test]="$CORE/ptrcheck.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp host_task_stub.cpp"
    [excframe_test]="$CORE/excframe.cpp"
    [tui_test]="$CORE/tui.cpp"
    [vmem_test]="$CORE/vmem.cpp"
    [rpctui_test]=""
    [swapcard_test]="$CORE/swapcard.cpp $CORE/vmem.cpp"
    [tuilist_test]="$CORE/tuilist.cpp $CORE/tui.cpp"
    [rps_test]="$CORE/rps.cpp"
    [b64_test]="$CORE/b64.cpp"
    [linkreq_test]="$CORE/linkreq.cpp"
    [tuikey_test]="$CORE/tuikey.cpp"
    [iostat_test]="$CORE/iostat.cpp host_task_stub.cpp"
    [vterm_test]="$CORE/vterm.cpp"
    [tabbar_test]="$CORE/tabbar.cpp"
    [scrollback_test]="$CORE/scrollback.cpp"
    [httpfetch_test]="$CORE/httpfetch.cpp $CORE/httpparse.cpp"
    # The network bridge (LINK.md protocol 3): the device's transport driven
    # through http_fetch against a fake host, and the console's input door.
    [bridge_test]="$CORE/bridge.cpp $CORE/scanint.cpp $CORE/b64.cpp $CORE/httpfetch.cpp $CORE/httpparse.cpp"
    [cmdline_test]="$CORE/cmdline.cpp"
    [lineedit_test]="$CORE/lineedit.cpp $CORE/interrupt.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp host_task_stub.cpp"
    [fmt_test]="$CORE/fmt.cpp $CORE/civil.cpp"
    [civil_test]="$CORE/civil.cpp"
    [sysapps_test]="$CORE/sysapps.cpp"
    [scanint_test]="$CORE/scanint.cpp"
    [blackbox_test]="$CORE/blackbox.cpp"
    [logring_test]="$CORE/logring.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp host_task_stub.cpp"
    [crashlog_test]="$CORE/crashlog.cpp $CORE/logring.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp host_task_stub.cpp"
    [idle_test]="$CORE/idle.cpp"
    [residency_test]="$CORE/residency.cpp $CORE/pkgcache.cpp $CORE/sbxladder.cpp"
    [phasetrace_test]="$CORE/phasetrace.cpp"
    [latency_test]="$CORE/latency.cpp"
    [clockcfg_test]="$CORE/clockcfg.cpp"
    [governor_test]="$CORE/governor.cpp"
    [advice_test]="$CORE/advice.cpp"
    # Plug and play (core/pnp): what `driver scan` reads and writes on an I2C bus,
    # against pretend devices that log every byte.
    [pnp_test]="$CORE/pnp.cpp"
    # What Driver.<Class> may hold, and so what the boot may run (core/drvcfg).
    [drvcfg_test]="$CORE/drvcfg.cpp"
    # Pausing a driver for a download (shell/drvpause.h): whose scope, what it stopped.
    [drvpstate_test]="$CORE/drvpstate.cpp"
    # The display hub behind fw_display_* (PACKAGES.md "The display"): drivers, owners,
    # frames and controls, and the console mirror's text and pixels.
    [disphub_test]="$CORE/disphub.cpp $CORE/framebuf.cpp"
    [tunes_test]="$CORE/framebuf.cpp"
    # The oled driver's panel bytes against Phylax D1's display.cpp, byte for byte.
    [oled_test]=""
    # Who has paired for the Bluetooth link: the credential file and who may revoke what.
    [btcred_test]="$CORE/btcred.cpp"
    [ask_test]=""
    # Mutation fuzzing of the parsers that read other people's bytes: HTTP
    # responses, package indexes, the installed-package list and FAT volumes.
    # RPC_FUZZ_ITERS=2000000 for a long run; see the header of fuzz_test.cpp.
    # The same for the package loader, which reads ELF objects somebody else built.
    # Needs the packages build.sh produces as its seeds, like realapp_test.
    [fuzz_loader_test]="$SPIKE/loader.cpp $SPIKE/pkgslot.cpp"
    [fuzz_test]="$CORE/httpparse.cpp $CORE/repoindex.cpp $CORE/fatapp.cpp $CORE/pkgindex.cpp $CORE/fatro.cpp $CORE/cmdline.cpp $CORE/lineedit.cpp $CORE/clockcfg.cpp $CORE/linkreq.cpp $CORE/b64.cpp $CORE/path.cpp $CORE/interrupt.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp host_task_stub.cpp"
    [secret_test]="$CORE/secret.cpp $CORE/sha256.cpp"
    [protect_test]="$CORE/protect.cpp $CORE/path.cpp"
    [fsguard_test]="$SHELL_DIR/fsguard.cpp $CORE/ident.cpp $CORE/protect.cpp $CORE/path.cpp $CORE/out.cpp $CORE/lock.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp $CORE/logring.cpp host_task_stub.cpp"
    [task_test]="$CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp"
    [smp_test]="$CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp"
    [calc_test]=""
    [pio_test]=""
    [wav_test]="$CORE/wav.cpp"
    [pcmring_test]="$CORE/pcmring.cpp"
    [btname_test]="$CORE/btname.cpp"
    [btpair_test]=""
    # The advertising payload builders (from shell/bt.cpp via BT_ADV_BUILDER_ONLY)
    # and a render check for the Ping screen, which is reached by a gesture and so
    # is the one screen novashots cannot photograph on its own.
    [btadv_test]=""
    # The two contact readers. Their bus transactions need a chip on the end and
    # cannot be run here at all; the frames and the checksum those transactions
    # carry are arithmetic, and every way one can be wrong is reachable.
    [nfcframe_test]="$CORE/nfcframe.cpp"
    # The per-radio scan list, which the shell's name-merged one cannot stand in for.
    [scanlist_test]="$CORE/scanlist.cpp"
    # An update streamed straight into the staging area, against a model flash.
    [stagesink_test]="$CORE/stagesink.cpp $CORE/sha256.cpp"
    # Whether a stopped service is started again, and when.
    [svcpolicy_test]="$CORE/svcpolicy.cpp"
    [onewire_test]="$CORE/onewire.cpp"
    # The two SPI radios: frequency->register maths, band limits, LoRa modem-config
    # packing and its LDRO threshold, hex/timing parsing, and the exact shell text
    # the mesh agent and the Phylax D1 screens parse. Pure sections of shell/cc1101,
    # shell/sx1276 and apps/phylaxd1/novagui_radios are INCLUDED via RADIO_HOST_TEST /
    # RADIO_PARSE_ONLY, the same as btadv_test does with bt.cpp.
    [radio_test]=""
    [power_test]="$CORE/powerpolicy.cpp"
    [framebuf_test]="$CORE/framebuf.cpp"
    # The Phylax D1 canvas is INCLUDED by its test, the same as the packages above:
    # it is a package source with no firmware behind it, which is exactly what
    # lets the drawing code be checked here at all.
    [novacanvas_test]=""
    [novacore_test]=""
    # Third-party apps, with a filesystem the test rewrites between cases: most
    # of what can go wrong with an app is a directory whose contents are wrong.
    [novaapps_test]=""
    # The runner, with the hardware faked. Catches what is logic rather than
    # electrons: screen lifetimes, a stack pushed past its pool, navigation that
    # traps, and a runner started twice — which is what took a board down.
    [novagui_test]=""
    # Not a test — it renders the UI to a page. Built here so it cannot rot
    # unnoticed: a change to the canvas that stops it compiling is a change
    # somebody wants to know about on the same run.
    [novasim]=""
    # Opens every screen the app catalogue can reach and looks at the panel it
    # produced. Fails on a screen that draws nothing — which on the device is
    # indistinguishable from a hang — and on one painting into the status bar's
    # rows, which the runner overwrites every frame.
    #
    # Deliberately not a pixel comparison against stored frames: every one of
    # these screens is meant to change, and a test that fails when a label is
    # reworded is a test somebody turns off. Run it with no arguments to get the
    # frames as characters and actually look at a layout.
    [novashots]=""
    # The simulator the website runs, built natively and driven through the same
    # exported entry points the page uses (sim_init / sim_key / sim_frame): it boots,
    # every app opens by key and draws something, and no worker is left queued.
    [sim_wasm_test]=""
    # The .sub / .ir / .nfc codecs, held byte for byte to what the MicroPython modules
    # that wrote those files first answered. codec_vectors.inc is generated from them
    # (gen_codec_vectors.py) and committed, so this needs only a compiler.
    [novacodec_test]=""
    # The USB personality stack, in its three pure pieces: the ASCII->keycode
    # map (a wrong entry types the wrong letter with no error), the DuckyScript
    # reader (a typo must never become keystrokes), and the mode arithmetic that
    # keeps the drive and the keyboard from ever being present at once. All three
    # are hardware-free by design so the safety rules are provable off-device;
    # usbmode.h and hidkey.h are header-only, ducky.cpp is a real source.
    [hidkey_test]=""
    [ducky_test]="$CORE/ducky.cpp"
    [usbmode_test]=""
    [packages_test]="fakehw.cpp"
    [lock_test]="$CORE/lock.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp"
    [interrupt_test]="$CORE/interrupt.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp host_task_stub.cpp"
    [pkgindex_test]="$CORE/pkgindex.cpp"
    [joblist_test]="$CORE/joblist.cpp"
    [detach_test]="$CORE/detach.cpp"
    [textcore_test]="$CORE/textcore.cpp $CORE/interrupt.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp host_task_stub.cpp"
    [history_test]="$CORE/history.cpp"
    [core_test]="$CORE/sha256.cpp $CORE/registry.cpp $CORE/users.cpp $CORE/lock.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp host_task_stub.cpp"
    # Saving the registry while another task changes it: persist.cpp is included.
    [persist_test]="$CORE/sha256.cpp $CORE/registry.cpp $CORE/users.cpp $CORE/lock.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp host_task_stub.cpp"
    [out_test]="$CORE/out.cpp $CORE/lock.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp $CORE/logring.cpp host_task_stub.cpp"
    # host_describe.cpp is what makes the region checks bind to the real thing:
    # it includes shell/apps.cpp so realapp_test can call describe() and compare
    # its own shadow of the protection map against it. Everything after it is
    # what apps.cpp needs to link, and nothing this test calls.
    [realapp_test]="$SPIKE/loader.cpp $CORE/rheap.cpp $CORE/fatapp.cpp $CORE/sha256.cpp $CORE/mpu.cpp $SPIKE/pkgslot.cpp host_describe.cpp $CORE/residency.cpp $CORE/pkgcache.cpp $CORE/sbxladder.cpp $CORE/arena.cpp host_sandbox_stub.cpp $SHELL_DIR/command.cpp $CORE/out.cpp $CORE/lock.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp $CORE/logring.cpp host_task_stub.cpp"
    # The flash slot a package runs from: the format, and the write order that
    # makes an interrupted install safe. Proved against a fake chip, because the
    # interesting cases all involve losing power at a chosen moment.
    [pkgslot_test]="$SPIKE/pkgslot.cpp $SPIKE/loader.cpp"
    [os_test]="$SHELL_DIR/command.cpp $CORE/lock.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp host_task_stub.cpp $SPIKE/loader.cpp"
    [apps_test]="$CORE/fatapp.cpp $CORE/sha256.cpp $CORE/mpu.cpp $CORE/arena.cpp $CORE/detach.cpp host_sandbox_stub.cpp $SHELL_DIR/command.cpp $SHELL_DIR/apps.cpp $CORE/residency.cpp $CORE/pkgcache.cpp $CORE/sbxladder.cpp $CORE/out.cpp $CORE/lock.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp $CORE/logring.cpp host_task_stub.cpp $SPIKE/loader.cpp"
)

# Extra flags for tests that need them. smp_test runs two real threads.
declare -A FLAGS=( [smp_test]="-pthread" )
# The device's multiply (tn_mul.h), not the PC's, so the code that runs on a
# Cortex-M0+ is the code these vectors check.
FLAGS[tailnet_crypto_test]="-DTN_SOFT_MUL"

# --- SSH: the suites that need mbedTLS ---------------------------------------
#
# Built from the SDK's mbedTLS sources with the DEVICE's configuration, as
# cacerts_test.sh does, so a primitive the device does not have cannot pass
# here. Compiled once per run into $OUT, in parallel (about two seconds), and
# under the same sanitizers as everything else. Without an SDK checkout the
# SSH suites say SKIPPED rather than failing to build.
SDK_DIR="${PICO_SDK_PATH:-$PWD/../../sdk}"
MBED_OK=0
# Set even without an SDK: SSH_FLAGS below names it, and under set -u an unset one
# stopped the whole run instead of letting the SSH suites say SKIPPED.
MBED_CFG=""
if [ -d "$SDK_DIR/lib/mbedtls/library" ]; then
    mkdir -p "$OUT/mbed"
    MBED_CFG="-DMBEDTLS_CONFIG_FILE=\"$PWD/../mbedtls_config.h\""
    mbed_one() {
        gcc -c -O1 -g -w -fsanitize=address,undefined -DRPC_HAS_SSH=1 "$MBED_CFG" \
            -I "$SDK_DIR/lib/mbedtls/include" -o "$OUT/mbed/$(basename "$1" .c).o" "$1"
    }
    export -f mbed_one; export MBED_CFG SDK_DIR OUT
    if ls "$SDK_DIR"/lib/mbedtls/library/*.c | xargs -P "$(nproc)" -I{} bash -c 'mbed_one "$1"' _ {} \
            2>"$OUT/mbed.err" && ar rcs "$OUT/libmbed.a" "$OUT"/mbed/*.o; then
        MBED_OK=1
    fi
fi
SSH_FLAGS="-DRPC_HAS_SSH=1 $MBED_CFG -I$SDK_DIR/lib/mbedtls/include"
SSH_CORE="$CORE/sshwire.cpp $CORE/sshcrypto.cpp $CORE/ed25519.cpp $CORE/sha512.cpp $CORE/sshtrans.cpp $CORE/sshserver.cpp $CORE/sshclient.cpp $CORE/sshkeys.cpp $CORE/lock.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp host_task_stub.cpp"
# The protocol core against published vectors and a misbehaving peer.
SRC[ssh_test]="$SSH_CORE $CORE/sshsess.cpp $CORE/sha256.cpp $OUT/libmbed.a"
FLAGS[ssh_test]="$SSH_FLAGS"
# Mutation fuzzing of everything a peer can send, before and after login.
SRC[ssh_fuzz_test]="$SSH_CORE $OUT/libmbed.a"
FLAGS[ssh_fuzz_test]="$SSH_FLAGS"
# Ed25519 verification on its own: RFC 8032's vectors and its strict rules.
SRC[ed25519_test]="$CORE/ed25519.cpp $CORE/sha512.cpp $OUT/libmbed.a"
FLAGS[ed25519_test]="$SSH_FLAGS"
# The Bluetooth link's channel (LINK.md "Over Bluetooth"): vectors made on
# WebCrypto, every bad record and handshake, framing, and a short fuzz.
# btstack's AES-128 on mbedtls (core/btaes.c) against rijndael.c, which it replaces.
SRC[btaes_test]="$CORE/btaes.c $SDK_DIR/lib/btstack/3rd-party/rijndael/rijndael.c $OUT/libmbed.a"
FLAGS[btaes_test]="$SSH_FLAGS -I$SDK_DIR/lib/btstack/3rd-party/rijndael"
SRC[blechan_test]="$CORE/blechan.cpp $CORE/sha256.cpp $OUT/libmbed.a"
FLAGS[blechan_test]="$SSH_FLAGS"
# The TLS pump's yield points (shell/tlspump.cpp): Mbed TLS as the firmware builds
# it, with os/patches/mbedtls-yield.patch applied to a copy of bignum_core.c,
# linked with the firmware's wraps. Not under the sanitizers: what the suite
# checks is how finely the work is cut, which is a timing, and ASan's cost per
# memory access is not spread evenly over the code.
TLSY_OK=0
if [ "$MBED_OK" -eq 1 ]; then
    rm -rf "$OUT/tlsy"; mkdir -p "$OUT/tlsy/core" "$OUT/tlsy/o"
    cp "$SDK_DIR/lib/mbedtls/library/bignum_core.c" "$SDK_DIR/lib/mbedtls/library/bignum.c" "$OUT/tlsy/core/"
    tlsy_one() {
        gcc -c -O2 -w -DRPC_HAS_SSH=1 "$MBED_CFG" -I "$SDK_DIR/lib/mbedtls/include" \
            -I "$SDK_DIR/lib/mbedtls/library" -o "$OUT/tlsy/o/$(basename "$1" .c).o" "$1"
    }
    export -f tlsy_one
    TLSY_PATCH="$PWD/../patches/mbedtls-yield.patch"
    TLSY_DIV="$PWD/../patches/mbedtls-div-yield.patch"
    if (cd "$OUT/tlsy/core" && patch -s -p1 -N -t -F 0 -i "$TLSY_PATCH" &&
            patch -s -p1 -N -t -F 0 -i "$TLSY_DIV") >"$OUT/tlsy/gen.out" 2>&1 &&
       { ls "$SDK_DIR"/lib/mbedtls/library/*.c | grep -v '/bignum\(_core\)\?\.c$'; ls "$OUT"/tlsy/core/*.c; } |
            xargs -P "$(nproc)" -I{} bash -c 'tlsy_one "$1"' _ {} 2>>"$OUT/tlsy/gen.out" &&
       ar rcs "$OUT/libmbed_plain.a" "$OUT"/tlsy/o/*.o; then
        TLSY_OK=1
    fi
fi
SRC[tlsyield_test]="$OUT/libmbed_plain.a"
FLAGS[tlsyield_test]="-O2 $SSH_FLAGS ${TLSYIELD_WRAP--Wl,--wrap=mbedtls_mpi_mul_mpi -Wl,--wrap=mbedtls_mpi_exp_mod -Wl,--wrap=mbedtls_mpi_exp_mod_unsafe}"
NEEDS_MBED="ssh_test ssh_fuzz_test ed25519_test blechan_test tlsyield_test btaes_test"
# help's packed records (tools_helppack.py): unpacked with the firmware's uzlib,
# byte for byte the compiler's table, with and without the longer pages.
python3 ../tools_helppack.py ../shell/help_db.inc 1 "$OUT/helppack1.h" kFullPacked
python3 ../tools_helppack.py ../shell/help_db.inc 0 "$OUT/helppack0.h" kShortPacked
# uzlib is C: compiled as C here, as the radio firmware's test does below.
mkdir -p "$OUT/hp"
for f in tinflate crc32 adler32; do
    gcc -c -std=c99 -g -fsanitize=address,undefined -I../uzlib ../uzlib/$f.c -o "$OUT/hp/$f.o" 2>>"$OUT/hp/gen.out"
done
SRC[helppack_test]="$OUT/hp/tinflate.o $OUT/hp/crc32.o $OUT/hp/adler32.o"
FLAGS[helppack_test]="-I$OUT -I../uzlib -I../shell"
# The display calls in an image without the drivers feature: -2 for a driver.
SRC[drivers_off_test]="$SHELL_DIR/drivers_off.cpp"
# Update channels (core/updchan): which release list a board follows.
SRC[updchan_test]="$CORE/updchan.cpp"
# The features table on the device (core/featset), against the table and the image
# names tools/features.py gives, for every board: generated here, so a change to
# either side that the other does not follow fails.
mkdir -p "$OUT/ft"
for b in pico2_w pico_w pico2 pico esp32s3; do
    RPC_FEATURE_SIZES=/dev/null python3 ../../tools/features.py ctable "$b" --cases --out "$OUT/ft/ft_$b.inc"
done
SRC[featset_test]="$CORE/featset.cpp"
FLAGS[featset_test]="-I$OUT/ft"
# Who a command runs as: a remote login carries its own user, so a guest logged
# in over SSH is a guest whoever is at the console, and the other way round.
# The real ident, users, perms, fsguard, protect and interrupt code, on real
# task switches (its own ucontext seam, like task_test).
SRC[identity_test]="$SHELL_DIR/fsguard.cpp $CORE/ident.cpp $CORE/users.cpp $CORE/sha256.cpp $CORE/perms.cpp $CORE/protect.cpp $CORE/path.cpp $CORE/out.cpp $CORE/logring.cpp $CORE/interrupt.cpp $CORE/lock.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp"
# What each command needs (user, admin, or sudo), the commands whose level
# depends on their arguments, the settings that decide who gets in, and that
# each rule is attached to its command in the shell's own sources.
SRC[perms_test]="$CORE/perms.cpp $CORE/users.cpp $CORE/sha256.cpp $CORE/lock.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp host_task_stub.cpp"
# help: every command the shell's sources register has a topic, search words and
# a description, every page fits 80 columns, and search finds swap for "paging".
# shell/help.cpp is included by the test; the nodetail run is the RP2040 build.
HELP_SRC="$SHELL_DIR/command.cpp $CORE/sysapps.cpp $CORE/perms.cpp $CORE/users.cpp $CORE/sha256.cpp $CORE/out.cpp $CORE/logring.cpp $CORE/lock.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp host_task_stub.cpp host_sandbox_stub.cpp"
SRC[help_test]="$HELP_SRC"
SRC[help_nodetail_test]="$HELP_SRC"
# sudo end to end: the gate, the password, the grace, who can be asked (the
# console, a background job, a service, SSH with and without a pty, link's
# AUTH), the maintenance boot, and the file guard's line between a user's
# command and the OS's own writes. Real tasks on ucontext, like identity_test.
SRC[sudo_test]="$CORE/sudo.cpp $CORE/perms.cpp $SHELL_DIR/fsguard.cpp $CORE/ident.cpp $CORE/users.cpp $CORE/sha256.cpp $CORE/protect.cpp $CORE/path.cpp $CORE/out.cpp $CORE/logring.cpp $CORE/interrupt.cpp $CORE/lock.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp $CORE/registry.cpp $CORE/persist.cpp"

# --- the radio firmware, stored deflated ---------------------------------------
#
# fwstream_test reads the deflated CYW43 firmware back the way the patched
# driver does and compares it with the SDK's own copy, so it needs that copy and
# a stream made from it by the generator the build runs. uzlib is C and is
# compiled as C here; g++ would take it for C++ and refuse it. Without an SDK
# checkout the suite says SKIPPED. With one, a generator that fails is a failure.
CYW43_FWDIR="$SDK_DIR/lib/cyw43-driver/firmware"
FW_OK=0
if [ -f "$CYW43_FWDIR/wb43439A0_7_95_49_00_combined.h" ]; then
    mkdir -p "$OUT/fw"
    FW_CC="gcc -c -std=c99 -g -fsanitize=address,undefined -DUZLIB_CONF_PARANOID_CHECKS=1 -I../uzlib -I$OUT/fw"
    if python3 ../tools_cyw43fw.py --pad 4 "$CYW43_FWDIR/wb43439A0_7_95_49_00_combined.h" \
            "$OUT/fw/cyw43_fw_data" > "$OUT/fw/gen.out" 2>&1 \
        && $FW_CC ../uzlib/tinflate.c -o "$OUT/fw/tinflate.o" 2>>"$OUT/fw/gen.out" \
        && $FW_CC ../uzlib/crc32.c -o "$OUT/fw/crc32.o" 2>>"$OUT/fw/gen.out" \
        && $FW_CC ../uzlib/adler32.c -o "$OUT/fw/adler32.o" 2>>"$OUT/fw/gen.out" \
        && $FW_CC "$OUT/fw/cyw43_fw_data.c" -o "$OUT/fw/cyw43_fw_data.o" 2>>"$OUT/fw/gen.out"; then
        FW_OK=1
    else
        FW_OK=2
    fi
fi
SRC[fwstream_test]="$CORE/fwstream.cpp $OUT/fw/tinflate.o $OUT/fw/crc32.o $OUT/fw/adler32.o $OUT/fw/cyw43_fw_data.o"

# btstack's key store in RAM (core/btbank.c), against btstack's own TLV code from
# the SDK. Both are C and compiled as C, like uzlib above; without an SDK checkout
# the suite says SKIPPED.
BT_DIR="$SDK_DIR/lib/btstack"
BT_OK=0
if [ -f "$BT_DIR/platform/embedded/btstack_tlv_flash_bank.c" ]; then
    mkdir -p "$OUT/bt"
    BT_CC="gcc -c -std=c99 -g -fsanitize=address,undefined -I.. -I$BT_DIR/src -I$BT_DIR/platform/embedded"
    if $BT_CC ../core/btbank.c -o "$OUT/bt/btbank.o" > "$OUT/bt/gen.out" 2>&1 \
        && $BT_CC "$BT_DIR/platform/embedded/btstack_tlv_flash_bank.c" -o "$OUT/bt/tlv.o" 2>>"$OUT/bt/gen.out" \
        && $BT_CC "$BT_DIR/src/btstack_util.c" -o "$OUT/bt/util.o" 2>>"$OUT/bt/gen.out"; then
        BT_OK=1
    else
        BT_OK=2
    fi
fi
SRC[btbank_test]="$OUT/bt/btbank.o $OUT/bt/tlv.o $OUT/bt/util.o"
FLAGS[btbank_test]="-I.. -I$BT_DIR/src -I$BT_DIR/platform/embedded"
FLAGS[fwstream_test]="-I../uzlib -I$OUT/fw -I$CYW43_FWDIR"

# The gzip package's core (apps/gzip): its compressor and uzlib's inflater, C and
# compiled as C like the two above, against the computer's own gzip. Needs no SDK.
GZ_DIR=../apps/gzip
mkdir -p "$OUT/gz"
GZ_OBJS=""
for f in gzcore gzdeflate tarcore uzlib/tinflate uzlib/crc32 uzlib/header uzlib/adler32; do
    gcc -c -std=gnu11 -g -O1 -fsanitize=address,undefined -I$GZ_DIR "$GZ_DIR/$f.c" \
        -o "$OUT/gz/$(basename $f).o" 2>>"$OUT/gz/gen.out"
    GZ_OBJS="$GZ_OBJS $OUT/gz/$(basename $f).o"
done
SRC[gzip_test]="$GZ_OBJS"
FLAGS[gzip_test]="-I$GZ_DIR"

# The WebAssembly runtime (os/apps/wasm): WAMR, vendored in os/wamr, is C and is
# compiled as C here, with the one header that says how it is configured, the
# same one the package and the ESP32 build use. Alignment is not sanitized in it:
# WAMR reads unaligned on purpose on CPUs that allow it (x86 does). Nor does it
# get AddressSanitizer's "fake stack": WAMR's native-stack check compares the
# address of a local with the stack's end, and a local on that fake stack is a
# heap address, so every call looked like an overflow.
WAMR_CORE=../wamr/core
WAMR_INC="-include ../apps/wasm/platform/rpc_wamr_config.h -I../apps/wasm/platform -I$WAMR_CORE/shared/platform/include -I$WAMR_CORE/shared/utils -I$WAMR_CORE/shared/mem-alloc -I$WAMR_CORE/iwasm/include -I$WAMR_CORE/iwasm/common -I$WAMR_CORE/iwasm/interpreter -I$WAMR_CORE"
WAMR_OK=0
if want wasmrt_test || want wasmapps_test; then
    mkdir -p "$OUT/wamr"
    WAMR_CC="gcc -c -std=gnu11 -g -O1 -w -fsanitize=address,undefined -fno-sanitize=alignment --param asan-use-after-return=0 $WAMR_INC"
    WAMR_OK=1
    for c in $(find "$WAMR_CORE" -name '*.c' | sort); do
        $WAMR_CC "$c" -o "$OUT/wamr/$(echo "$c" | tr '/.' '__').o" 2>>"$OUT/wamr/gen.out" || { WAMR_OK=2; break; }
    done
    [ "$WAMR_OK" -eq 1 ] && ar rcs "$OUT/libwamr.a" "$OUT"/wamr/*.o
fi
SRC[wasmrt_test]="../apps/wasm/imports.cpp ../apps/wasm/wasmrt.cpp ../apps/wasm/wamr_platform.cpp $CORE/wasmcheck.cpp $OUT/libwamr.a"
FLAGS[wasmrt_test]="-DRPCW_HOST_TEST -fno-sanitize=alignment $WAMR_INC"

# Native packages built as WebAssembly apps (tools/pkgwasm.py and the layer in
# wasm-sdk/c/rpc_app_wasm.cpp), run under the same runtime, built as the ESP32-S3
# has it. The modules are built here from the packages' sources; with no wasm32
# clang (wasi-sdk at WASI_SDK_PATH, or clang and wasm-ld) the suite is skipped.
WASMAPPS_OK=0
if want wasmapps_test && python3 ../../tools/pkgwasm.py --have-compiler; then
    WASMAPPS_OK=1
    rm -rf "$OUT/wasmapps"; mkdir -p "$OUT/wasmapps"
    for a in greet calc rpcmark tuidemo comet-search backup fileexp wasmapps/fmtcheck; do
        d=../apps/$a; [ -d "$d" ] || d=$a
        python3 ../../tools/pkgwasm.py "$d" -o "$OUT/wasmapps/$(basename $a).wasm" \
            >>"$OUT/wasmapps/gen.out" 2>&1 || WASMAPPS_OK=2
    done
    python3 ../../tools/pkgwasm.py $GZ_DIR -o "$OUT/wasmapps/gzip.wasm" \
        --c-src gzcore.c gzdeflate.c tarcore.c uzlib/tinflate.c uzlib/crc32.c uzlib/header.c uzlib/adler32.c \
        --flags =-I$GZ_DIR =-DNDEBUG >>"$OUT/wasmapps/gen.out" 2>&1 || WASMAPPS_OK=2
    [ "$WASMAPPS_OK" -eq 1 ] && { python3 ../../tools/wasmcheck.py "$OUT"/wasmapps/*.wasm \
        >>"$OUT/wasmapps/gen.out" 2>&1 || WASMAPPS_OK=2; }
fi
SRC[wasmapps_test]="${SRC[wasmrt_test]}"
FLAGS[wasmapps_test]="-DRPCW_HOST_TEST -DRPC_WASM_BUILTIN=1 -DWASMAPPS_DIR=\"$OUT/wasmapps\" -fno-sanitize=alignment $WAMR_INC"

# Power cuts (powercut_test): the real storage layer and littlefs over a pretend
# flash chip, rebuilt at every erase and program a scenario made. littlefs is C
# and is compiled as C, like uzlib above. Its own messages are left out: a mount
# after a cut is expected to find a half-written commit, and says so.
LFS_DIR=../../littlefs
mkdir -p "$OUT/lfs"
LFS_CC="gcc -c -std=c99 -g -fsanitize=address,undefined -DLFS_NO_DEBUG -DLFS_NO_WARN -DLFS_NO_ERROR -I$LFS_DIR"
LFS_OK=1
if want powercut_test; then
    { $LFS_CC $LFS_DIR/lfs.c -o "$OUT/lfs/lfs.o" && $LFS_CC $LFS_DIR/lfs_util.c -o "$OUT/lfs/lfs_util.o"; } \
        > "$OUT/lfs/gen.out" 2>&1 || LFS_OK=2
fi
SRC[powercut_test]="$CORE/out.cpp $CORE/logring.cpp $CORE/redirect.cpp $CORE/cmdline.cpp $CORE/persist.cpp $CORE/registry.cpp $CORE/users.cpp $CORE/sha256.cpp $CORE/lock.cpp $CORE/task.cpp $CORE/latency.cpp $CORE/blackbox.cpp $CORE/iostat.cpp host_task_stub.cpp $OUT/lfs/lfs.o $OUT/lfs/lfs_util.o"
FLAGS[powercut_test]="-Ipcshim -I$LFS_DIR -Wno-type-limits"

# Tests worth running a SECOND time with no sanitizer.
#
# AddressSanitizer replaces malloc with its own allocator, and that allocator
# aligns every block generously — so code that over-allocates and aligns inside
# what it got can free the wrong pointer and ASan will never notice, because the
# two pointers are equal under it. Real glibc hands back something 16-byte
# aligned about half the time, and freeing a pointer it did not issue aborts on
# the spot. task_spawn does exactly that alignment for the stack guard, so the
# uninstrumented run is the one that can catch it.
PLAIN="task_test ptrcheck_test"

pass=0; fail=0; skip=0
for t in "${!SRC[@]}"; do
    [ -f "$t.cpp" ] || continue
    want "$t" || continue
    printf '  %-16s ' "$t"
    if [ "$MBED_OK" -eq 0 ] && [[ " $NEEDS_MBED " == *" $t "* ]]; then
        echo "SKIPPED (no mbedTLS at $SDK_DIR/lib/mbedtls)"
        skip=$((skip+1)); continue
    fi
    if [ "$t" = btbank_test ] && [ "$BT_OK" -ne 1 ]; then
        if [ "$BT_OK" -eq 0 ]; then
            echo "SKIPPED (no btstack at $BT_DIR)"
            skip=$((skip+1))
        else
            echo "FAILED (compiling btstack's TLV)"; sed 's/^/      /' "$OUT/bt/gen.out" | tail -8
            fail=$((fail+1))
        fi
        continue
    fi
    if [ "$t" = powercut_test ] && [ "$LFS_OK" -ne 1 ]; then
        echo "FAILED (compiling littlefs)"; sed 's/^/      /' "$OUT/lfs/gen.out" | tail -8
        fail=$((fail+1)); continue
    fi
    if [ "$t" = wasmrt_test ] && [ "$WAMR_OK" -ne 1 ]; then
        echo "FAILED (compiling WAMR)"; sed 's/^/      /' "$OUT/wamr/gen.out" | tail -8
        fail=$((fail+1)); continue
    fi
    if [ "$t" = wasmapps_test ]; then
        if [ "$WASMAPPS_OK" -eq 0 ]; then
            echo "SKIPPED (no wasm32 clang: wasi-sdk at WASI_SDK_PATH)"
            skip=$((skip+1)); continue
        fi
        if [ "$WASMAPPS_OK" -ne 1 ] || [ "$WAMR_OK" -ne 1 ]; then
            echo "FAILED (building the apps, or WAMR)"
            sed 's/^/      /' "$OUT/wasmapps/gen.out" "$OUT/wamr/gen.out" 2>/dev/null | tail -12
            fail=$((fail+1)); continue
        fi
    fi
    if [ "$t" = fwstream_test ] && [ "$FW_OK" -ne 1 ]; then
        if [ "$FW_OK" -eq 0 ]; then
            echo "SKIPPED (no cyw43-driver firmware at $CYW43_FWDIR)"
            skip=$((skip+1))
        else
            echo "FAILED (making the stream)"; sed 's/^/      /' "$OUT/fw/gen.out" | tail -8
            fail=$((fail+1))
        fi
        continue
    fi
    if [ "$t" = tlsyield_test ] && [ "$TLSY_OK" -ne 1 ]; then
        echo "FAILED (building Mbed TLS with the yield patch)"; sed 's/^/      /' "$OUT/tlsy/gen.out" | tail -8
        fail=$((fail+1)); continue
    fi
    CXX_T="$CXX"
    [ "$t" = tlsyield_test ] && CXX_T="${CXX%% -std*} -std=c++17 -Wall -Wextra -Wno-unused-parameter"
    if ! $CXX_T $INC ${FLAGS[$t]:-} "$t.cpp" ${SRC[$t]} -o "$OUT/$t" 2>"$OUT/$t.err"; then
        echo "BUILD FAILED"; sed 's/^/      /' "$OUT/$t.err" | head -15
        fail=$((fail+1)); continue
    fi
    if "$OUT/$t" >"$OUT/$t.out" 2>&1; then
        echo "ok   $(grep -oE '[0-9]+ checks?' "$OUT/$t.out" | tail -1)"
        pass=$((pass+1))
    else
        echo "FAILED"; sed 's/^/      /' "$OUT/$t.out" | tail -20
        fail=$((fail+1))
    fi
done

for t in $PLAIN; do
    want "$t" || continue
    printf '  %-16s ' "$t (plain)"
    if ! ${CXX%% -std*} -std=c++17 -w $INC ${FLAGS[$t]:-} "$t.cpp" ${SRC[$t]} \
            -o "$OUT/$t.plain" 2>"$OUT/$t.perr"; then
        echo "BUILD FAILED"; sed 's/^/      /' "$OUT/$t.perr" | head -10
        fail=$((fail+1)); continue
    fi
    if "$OUT/$t.plain" >"$OUT/$t.pout" 2>&1; then
        echo "ok   real allocator"
        pass=$((pass+1))
    else
        echo "FAILED"; sed 's/^/      /' "$OUT/$t.pout" | tail -12
        fail=$((fail+1))
    fi
done

# The tailnet package against a real Headscale and tailscaled, on 127.0.0.1 with
# its own state and ports (tailnet_interop_test.sh). Exit 77: the programs are
# not on this machine, reported as skipped.
if want tailnet_interop; then
    printf '  %-16s ' "tailnet_interop"
    ./tailnet_interop_test.sh > "$OUT/tailnet_interop.out" 2>&1
    rc=$?
    if [ $rc -eq 0 ]; then
        echo "ok   $(grep -oE '[0-9]+ checks' "$OUT/tailnet_interop.out" | tail -1)"
        pass=$((pass+1))
    elif [ $rc -eq 77 ]; then
        echo "SKIPPED $(grep -o 'SKIPPED: .*' "$OUT/tailnet_interop.out" | head -1 | cut -c10-)"
        skip=$((skip+1))
    else
        echo "FAILED"; sed 's/^/      /' "$OUT/tailnet_interop.out" | tail -20
        fail=$((fail+1))
    fi
fi

# Named suites only: the checks below (the CA bundle, the lock rule, the ABI order,
# the Studio and interop tests) are the whole run's.
if [ -n "$ONLY" ]; then
    echo
    echo "  $pass passed, $fail failed (only: $ONLY)"
    [ "$fail" -eq 0 ]; exit
fi

# The CA bundle is not a C++ test — it needs mbedtls compiled with the DEVICE
# config, since the host's own build would parse a bundle the device cannot.
printf '  %-16s ' "cacerts"
if PICO_SDK_PATH="${PICO_SDK_PATH:-$PWD/../../sdk}" ./cacerts_test.sh > "$OUT/cacerts.out" 2>&1; then
    echo "ok  $(tail -1 "$OUT/cacerts.out" | tr -s ' ')"
    pass=$((pass+1))
else
    echo "FAILED"; sed 's/^/      /' "$OUT/cacerts.out" | tail -6
    fail=$((fail+1))
fi

# littlefs is not safe to enter from two tasks at once, and nothing at run time
# says when a call slipped outside the lock - it surfaces days later as a disk
# that reads full (PAR-63). So the rule is checked in the source.
printf '  %-16s ' "fslock"
if python3 ../../tools/check-fslock.py > "$OUT/fslock.out" 2>&1; then
    echo "ok"
    pass=$((pass+1))
else
    echo "FAILED"; sed 's/^/      /' "$OUT/fslock.out" | tail -12
    fail=$((fail+1))
fi

# A package calls the firmware by INDEX into the ABI table, and the flash slot
# keeps a package across updates only while those indices hold. The table grows
# at the end and nowhere else; a symbol inserted in the middle cost Phylax D1 its
# slot (and the board most of its memory) before this check existed.
printf '  %-16s ' "abi_order"
if python3 ../../tools/check-abi-order.py ../.. > "$OUT/abi_order.out" 2>&1; then
    echo "ok"
    pass=$((pass+1))
else
    echo "FAILED"; sed 's/^/      /' "$OUT/abi_order.out" | tail -6
    fail=$((fail+1))
fi

# The release tooling decides what a release is called and what it says, so it is
# held to the same standard as the firmware.
printf '  %-16s ' "release_py"
if python3 ../../tools/test_release.py > "$OUT/release_py.out" 2>&1; then
    echo "ok  $(grep -o 'Ran [0-9]* tests' "$OUT/release_py.out")"
    pass=$((pass+1))
else
    echo "FAILED"; sed 's/^/      /' "$OUT/release_py.out" | tail -8
    fail=$((fail+1))
fi

# The workflow tools: check.py (what is built, the room table, a failing build's
# own error on the screen), boards.py (the config, finding boards, claims) and
# soak.py --all (reading a soak log) and pretest.py --wifi-off. No board, no pyserial.
printf '  %-16s ' "workflow_py"
if (cd ../../tools && python3 -m unittest test_check test_boards test_soak test_pretest) > "$OUT/workflow_py.out" 2>&1; then
    echo "ok  $(grep -o 'Ran [0-9]* tests' "$OUT/workflow_py.out")"
    pass=$((pass+1))
else
    echo "FAILED"; sed 's/^/      /' "$OUT/workflow_py.out" | tail -12
    fail=$((fail+1))
fi

# The package checker (tools/pkgcheck.py), against packages compiled to do one
# forbidden thing each, and the float constants and array loops that must pass.
printf '  %-16s ' "wasmcheck_py"
if python3 ../../tools/test_wasmcheck.py > "$OUT/wasmcheck_py.out" 2>&1; then
    echo "ok  $(grep -o 'Ran [0-9]* tests' "$OUT/wasmcheck_py.out")"
    pass=$((pass+1))
else
    echo "FAILED"; sed 's/^/      /' "$OUT/wasmcheck_py.out" | tail -8
    fail=$((fail+1))
fi

printf '  %-16s ' "pkgcheck_py"
if python3 ../../tools/test_pkgcheck.py > "$OUT/pkgcheck_py.out" 2>&1; then
    echo "ok  $(grep -o 'Ran [0-9]* tests' "$OUT/pkgcheck_py.out")"
    pass=$((pass+1))
else
    echo "FAILED"; sed 's/^/      /' "$OUT/pkgcheck_py.out" | tail -8
    fail=$((fail+1))
fi

# One source, a build per target, one fat file (tools/pkgbuild.py, tools/fatapp.py):
# a package written outside this tree is built for armv6m and armv8m and checked.
printf '  %-16s ' "pkgbuild_py"
if python3 ../../tools/test_pkgbuild.py > "$OUT/pkgbuild_py.out" 2>&1; then
    echo "ok  $(grep -o 'Ran [0-9]* tests' "$OUT/pkgbuild_py.out")"
    pass=$((pass+1))
else
    echo "FAILED"; sed 's/^/      /' "$OUT/pkgbuild_py.out" | tail -8
    fail=$((fail+1))
fi

# Feature selection: what each board's standard image has, what --with and
# --without turn into for CMake, what a custom image is called, and the marker
# a release reads back out of an image. build.sh, os/CMakeLists.txt,
# tools/buildconf.py and tools/release.py all go through tools/features.py.
printf '  %-16s ' "features_py"
if python3 ../../tools/test_features.py > "$OUT/features_py.out" 2>&1; then
    echo "ok  $(grep -o 'Ran [0-9]* tests' "$OUT/features_py.out")"
    pass=$((pass+1))
else
    echo "FAILED"; sed 's/^/      /' "$OUT/features_py.out" | tail -12
    fail=$((fail+1))
fi

# The computer's side, RPCortex Studio (rpc, rpc tui, the bridge's host end),
# against its mock devices, with this repository as its RPCORTEX_DIR so its
# tests also check it against the firmware's own files. Studio is its own
# repository: RPC_STUDIO_DIR names a checkout, by default one beside this
# repository. Without one it is not run, and counts as neither a pass nor a
# failure: a skipped test is not a passed one.
STUDIO="${RPC_STUDIO_DIR:-../../../rpcortex-studio}"
printf '  %-16s ' "rpc_tools"
if [ ! -d "$STUDIO/tests" ]; then
    echo "not run: no rpcortex-studio checkout at $STUDIO (set RPC_STUDIO_DIR)"
elif RPCORTEX_DIR="$(cd ../.. && pwd)" python3 -m unittest discover -s "$STUDIO/tests" > "$OUT/rpc_tools.out" 2>&1; then
    echo "ok  $(grep -o 'Ran [0-9]* tests' "$OUT/rpc_tools.out")"
    pass=$((pass+1))
else
    echo "FAILED"; sed 's/^/      /' "$OUT/rpc_tools.out" | tail -12
    fail=$((fail+1))
fi

# Needs a JavaScript runtime. Without one it says so and counts as neither a
# pass nor a failure: a skipped test is not a passed one.
JSRUN=""
if command -v node > /dev/null 2>&1; then JSRUN="node"
elif command -v deno > /dev/null 2>&1; then JSRUN="deno run --allow-net=127.0.0.1"
fi
# Every *.test.js in the browser tool, web/test in the same Studio checkout
# (it moved there from tools/web here): the protocol client, the version
# comparison, the update and package flows, the network bridge), each in its
# own process. The bridge's test serves its URLs from 127.0.0.1, which is all
# the network Deno is allowed.
printf '  %-16s ' "web_link_js"
if [ -z "$JSRUN" ]; then
    echo "not run: no node or deno on PATH"
elif [ ! -d "$STUDIO/web/test" ]; then
    echo "not run: no rpcortex-studio checkout with web/test at $STUDIO (set RPC_STUDIO_DIR)"
else
    : > "$OUT/web_link_js.out"
    web_ok=1; web_n=0; web_pass=0
    for t in "$STUDIO"/web/test/*.test.js; do
        web_n=$((web_n+1))
        echo "== $(basename "$t")" >> "$OUT/web_link_js.out"
        if $JSRUN "$t" >> "$OUT/web_link_js.out" 2>&1; then
            # "N passed, ..." when the file says so; any other last line counts nothing.
            n=$(tail -1 "$OUT/web_link_js.out" | awk '{print $1}')
            case "$n" in ''|*[!0-9]*) n=0 ;; esac
            web_pass=$((web_pass + n))
        else
            web_ok=0
        fi
    done
    if [ "$web_ok" = 1 ] && [ "$web_n" -gt 0 ]; then
        echo "ok  $web_pass passed in $web_n files"
        pass=$((pass+1))
    else
        echo "FAILED"; grep -B1 -A3 "FAIL\|error" "$OUT/web_link_js.out" | sed 's/^/      /' | tail -16
        fail=$((fail+1))
    fi
fi

# SSH against the system's real OpenSSH, client and (when installed) sshd.
# Exit 77 is "could not run here": no ssh, no mbedTLS. That is counted as
# skipped and said so, never as passed.
printf '  %-16s ' "ssh_interop"
PICO_SDK_PATH="$SDK_DIR" ./ssh_interop_test.sh > "$OUT/ssh_interop.out" 2>&1
rc=$?
if [ $rc -eq 0 ]; then
    echo "ok   $(grep -oE '[0-9]+ checks' "$OUT/ssh_interop.out" | tail -1)"
    grep '^  (' "$OUT/ssh_interop.out" | sed 's/^/    /'
    pass=$((pass+1))
elif [ $rc -eq 77 ]; then
    echo "SKIPPED $(grep -o 'SKIPPED: .*' "$OUT/ssh_interop.out" | head -1 | cut -c10-)"
    skip=$((skip+1))
else
    echo "FAILED"; sed 's/^/      /' "$OUT/ssh_interop.out" | tail -20
    fail=$((fail+1))
fi

echo
skipped=""
[ "$skip" -gt 0 ] && skipped=", $skip skipped"
echo "  $pass passed, $fail failed$skipped"
[ "$fail" -eq 0 ]
