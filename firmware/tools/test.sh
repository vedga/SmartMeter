#!/usr/bin/env bash
#
# Test runner of the project (AGENTS.md section 17).
#
#   ./tools/test.sh host                 LP counter and wake-cycle logic (Linux target)
#   ./tools/test.sh z2m                  z2m external converter (Node)
#   ./tools/test.sh target [board] [port]
#                                        on-target tests on a connected board
#                                        board: devkitc1 (default) | supermini
#                                        port:  /dev/ttyACM0 by default
#   ./tools/test.sh all                  host + z2m
#
# The on-target run flashes the standalone test app (firmware/test_app) and
# waits for ALL_TESTS_PASS or TESTS_FAILED in the serial log. It takes about
# four minutes: the watchdog tests wait for the LP core to be declared dead
# (LPC_WATCHDOG_S) on purpose.
#
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export IDF_PATH="${IDF_PATH:-/opt/esp/idf}"

# Node.js is a user-local install in the agent container (see AGENTS.md).
find_node() {
    if command -v node >/dev/null 2>&1; then
        command -v node
    else
        echo "$HOME/.local/bin/node"
    fi
}

run_host() {
    # shellcheck disable=SC1091
    . "$IDF_PATH/export.sh" >/dev/null
    for suite in lpc_core wake_core calib_core ripple_core; do
        echo "== host tests: ${suite} =="
        (
            cd "$ROOT/components/${suite}/host_test"
            idf.py -DIDF_TARGET=linux -B build build
        ) || return 1
        # Absolute path: the script may be started from any directory (CI
        # runs it from the repository root, not from firmware/).
        "$ROOT/components/${suite}/host_test/build/${suite}_host_test.elf" || return 1
    done
}

run_z2m() {
    local node npm
    node="$(find_node)"
    npm="$(dirname "$node")/npm"
    (
        cd "$ROOT/z2m"
        if [ ! -d node_modules ]; then
            "$npm" install --no-audit --no-fund
        fi
        PATH="$(dirname "$node"):$PATH" "$npm" test
    )
}

run_target() {
    local board="${1:-devkitc1}"
    local port="${2:-/dev/ttyACM0}"
    local defaults="sdkconfig.defaults"

    if [ "$board" = "supermini" ]; then
        defaults="sdkconfig.defaults;sdkconfig.defaults.supermini"
    fi

    # shellcheck disable=SC1091
    . "$IDF_PATH/export.sh" >/dev/null

    echo "Building the test app for ${board} ..."
    (
        cd "$ROOT/test_app"
        SDKCONFIG_DEFAULTS="$defaults" idf.py -B "build-$board" set-target esp32c6
        SDKCONFIG_DEFAULTS="$defaults" idf.py -B "build-$board" build
    )

    if [ "$board" = "supermini" ]; then
        cat <<'EOF'
Super Mini is not flashed automatically (the USB-Serial/JTAG CDC port cannot
be opened by a terminal without resetting the chip into download mode):

  1. BOOT + RESET to enter download mode, then:
       cd firmware/test_app
       SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.supermini" \
         idf.py -B build-supermini -p /dev/ttyACM0 flash
  2. Read the log without touching the line state:
       python3 tools/usj_host.py --log /tmp/opencode/target_tests.log
  3. Wait for ALL_TESTS_PASS or TESTS_FAILED (about four minutes).
EOF
        return 0
    fi

    echo "Flashing the test app to ${port} ..."
    (
        cd "$ROOT/test_app"
        idf.py -B "build-$board" -p "$port" flash >/dev/null
    )

    echo "Running the tests ..."
    python3 - "$port" <<'PY'
import sys
import time

import serial

port = serial.Serial(sys.argv[1], 115200, timeout=0.5)
deadline = time.time() + 420
buf = b""
while time.time() < deadline:
    data = port.read(4096)
    if not data:
        continue
    sys.stdout.write(data.decode("utf-8", "replace"))
    sys.stdout.flush()
    buf = (buf + data)[-4096:]
    if b"ALL_TESTS_PASS" in buf:
        sys.exit(0)
    if b"TESTS_FAILED" in buf:
        sys.exit(1)

print("timeout waiting for the test verdict")
sys.exit(2)
PY
}

case "${1:-}" in
host)
    run_host
    ;;
z2m)
    run_z2m
    ;;
target)
    shift
    run_target "$@"
    ;;
all)
    run_host
    run_z2m
    ;;
*)
    echo "usage: $0 {host|z2m|target [board] [port]|all}" >&2
    exit 1
    ;;
esac
