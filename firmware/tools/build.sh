#!/usr/bin/env bash
#
# Build / flash a specific board variant.
#
# Each board gets its own build directory and generated sdkconfig, so
# devkitc1 and supermini never overwrite each other's configuration.
#
# VEDGA_SELFTEST=1 builds the bench self-test variant (build-<board>-selftest).
# VEDGA_DEBUG=1 builds the debug variant (build-<board>-debug): the USB
# console, logs and test hooks the release build turns off (field safety and
# power). The self-test implies the debug settings (it prints a verdict).
#
#   ./tools/build.sh <devkitc1|supermini> [idf.py action...]
#
# Examples:
#   ./tools/build.sh supermini build                      # release
#   VEDGA_DEBUG=1 ./tools/build.sh supermini openocd-flash  # debug, live attach
#   ./tools/build.sh devkitc1 flash            # esptool (USB-UART bridge)
#   ./tools/build.sh supermini openocd-flash   # release: only until the first
#                                              # reboot of a release build —
#                                              # afterwards use boot mode or OTA
#   VEDGA_SELFTEST=1 ./tools/build.sh devkitc1 build flash   # bench self-test
#
# Flashing notes:
#   - devkitc1: flash/monitor via the CH343 bridge (/dev/ttyACM0).
#   - supermini release: the USB Serial/JTAG is off — flash via OTA, or enter
#     download mode (hold BOOT, tap RESET, release BOOT) and run
#     ./tools/build.sh supermini flash (esptool, --before no_reset).
#   - supermini debug: 'openocd-flash' works any time via the USB JTAG.
#
set -euo pipefail

BOARD="${1:-}"
if [ -z "$BOARD" ]; then
    BOARD=devkitc1
else
    shift
fi

case "$BOARD" in
# NB: sdkconfig.defaults (and sdkconfig.mbedtls_minimal) are prepended by
# CMakeLists.txt automatically — do not duplicate them here.
devkitc1)  DEFAULTS="sdkconfig.defaults.devkitc1"  ;;
supermini) DEFAULTS="sdkconfig.defaults.supermini" ;;
*)
    echo "error: unknown board '$BOARD' (expected devkitc1 or supermini)" >&2
    exit 1
    ;;
esac

if [ $# -eq 0 ]; then
    set -- build
fi

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
BUILD_DIR="build-${BOARD}"

if [ "${VEDGA_SELFTEST:-0}" = "1" ]; then
    DEFAULTS="${DEFAULTS};sdkconfig.defaults.deepsleep_selftest"
    BUILD_DIR="build-${BOARD}-selftest"
fi

# Debug build: the per-board debug fragment restores what the release build
# turns off (USB console / logs on the Super Mini) and enables the test hooks.
# The self-test needs the same settings, so it implies the debug fragment.
DEBUG_FRAGMENT="sdkconfig.defaults.${BOARD}_debug"
if [ -f "${DEBUG_FRAGMENT}" ] && { [ "${VEDGA_DEBUG:-0}" = "1" ] || [ "${VEDGA_SELFTEST:-0}" = "1" ]; }; then
    DEFAULTS="${DEFAULTS};${DEBUG_FRAGMENT}"
    [ "${VEDGA_SELFTEST:-0}" = "1" ] || BUILD_DIR="build-${BOARD}-debug"
fi

# Sensor probe build (task 22 diagnostic): sweep the JHM1200 command grid on
# both sensors every wakeup. Its fragment carries the debug console settings
# so openocd-flash keeps working.
if [ "${VEDGA_SENSOR_PROBE:-0}" = "1" ]; then
    DEFAULTS="${DEFAULTS};sdkconfig.defaults.${BOARD}_probe"
    BUILD_DIR="build-${BOARD}-probe"
fi

# A fresh build directory has no target configured (it would default to
# esp32): run set-target first so the requested action uses the right chip.
if [ ! -f "${BUILD_DIR}/CMakeCache.txt" ] && [ "${1}" != "openocd-flash" ]; then
    idf.py -B "${BUILD_DIR}" \
        -D "SDKCONFIG=${BUILD_DIR}/sdkconfig" \
        -D "SDKCONFIG_DEFAULTS=${DEFAULTS}" \
        set-target esp32c6 >/dev/null
fi

FLASH_NOTE=""
case "$BOARD" in
    supermini)
        # esptool --after hard_reset over USB Serial/JTAG does NOT reboot the
        # chip out of download mode (it stays in "wait usb download", USB
        # permanently visible). Press RESET after flashing to boot the app.
        FLASH_NOTE="NOTE: press RESET on the board — esptool's hard reset does not leave download mode."
        ;;
esac

if [ "$1" = "openocd-flash" ]; then
    BIN="${BUILD_DIR}/vedga_water_meter.bin"
    [ -f "$BIN" ] || { echo "error: $BIN not found — build first" >&2; exit 1; }
    # Take the partition offsets from the build output instead of hardcoding
    # them: app partitions are 64 KB-aligned, so offsets differ per table.
    eval "$(python3 - "$BUILD_DIR/flasher_args.json" <<'PY'
import json, sys

files = json.load(open(sys.argv[1]))["flash_files"]
def offset(image_name):
    for off, name in files.items():
        if name.endswith(image_name):
            return off
    raise SystemExit(f"error: {image_name} not in flasher_args.json")

print(f'BL_OFF={offset("bootloader.bin")}')
print(f'PT_OFF={offset("partition-table.bin")}')
print(f'APP_OFF={offset("vedga_water_meter.bin")}')
PY
)"
    exec openocd -f board/esp32c6-builtin.cfg \
        -c "program_esp ${BUILD_DIR}/bootloader/bootloader.bin ${BL_OFF} verify" \
        -c "program_esp ${BUILD_DIR}/partition_table/partition-table.bin ${PT_OFF} verify" \
        -c "program_esp ${BIN} ${APP_OFF} verify reset exit"
fi

# The Super Mini is flashed from download mode (release build: the app USB
# is off; debug: live attach uses openocd instead) — a plain esptool reset
# sequence there is pointless and can wedge the port.
EXTRA_ARGS=""
if [ "$BOARD" = "supermini" ]; then
    EXTRA_ARGS="-D ESPTOOLPY_BEFORE=no_reset"
fi

if [ -n "$FLASH_NOTE" ] && [ "$1" = "flash" ]; then
    idf.py -B "$BUILD_DIR" \
        -D "SDKCONFIG=${BUILD_DIR}/sdkconfig" \
        -D "SDKCONFIG_DEFAULTS=${DEFAULTS}" \
        ${EXTRA_ARGS} \
        "$@"
    echo ""
    echo "$FLASH_NOTE"
    exit 0
fi

exec idf.py -B "$BUILD_DIR" \
    -D "SDKCONFIG=${BUILD_DIR}/sdkconfig" \
    -D "SDKCONFIG_DEFAULTS=${DEFAULTS}" \
    ${EXTRA_ARGS} \
    "$@"
