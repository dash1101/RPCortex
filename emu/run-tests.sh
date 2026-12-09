#!/usr/bin/env bash
# Run the emulator test suites in emu/tests/.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
V2="$(dirname "$HERE")"

[ -d "$HERE/Renode_RP2040" ] || { echo "Run emu/run.sh once first."; exit 1; }
[ -f "$V2/os/build_pico-emu/rpcortex_v2.elf" ] || (cd "$V2" && ./build.sh pico --emu) || exit 1

# Renode's Robot runner needs its own Python dependencies, which are not the
# ones Renode itself installs. A venv beside the platform keeps them out of the
# system and out of the repo.
#
# The requirements come from Renode's own install: $RENODE_DIR, else the directory
# renode-test runs from, else /opt/renode (where Renode's Linux packages put it).
VENV="$HERE/.venv"
if [ ! -x "$VENV/bin/python" ]; then
    if [ -z "${RENODE_DIR:-}" ] && command -v renode-test >/dev/null 2>&1; then
        RENODE_DIR="$(dirname "$(readlink -f "$(command -v renode-test)")")"
        [ -f "$RENODE_DIR/tests/requirements.txt" ] || RENODE_DIR=""
    fi
    RENODE_DIR="${RENODE_DIR:-/opt/renode}"
    REQ="$RENODE_DIR/tests/requirements.txt"
    [ -f "$REQ" ] || { echo "No $REQ: set RENODE_DIR to where Renode is installed."; exit 1; }
    python3 -m venv "$VENV" || exit 1
    "$VENV/bin/pip" install -q -r "$REQ" || exit 1
fi

# Every suite in tests/, unless suites are named:
#     emu/run-tests.sh                              all of them
#     emu/run-tests.sh emu/tests/fs_concurrency.robot   one
# Anything else on the line is passed through to renode-test.
SUITES=()
for a in "$@"; do case "$a" in *.robot) SUITES+=("$a") ;; esac; done
[ ${#SUITES[@]} -eq 0 ] && set -- "$HERE"/tests/*.robot "$@"

PATH="$VENV/bin:$PATH" renode-test "$@"
