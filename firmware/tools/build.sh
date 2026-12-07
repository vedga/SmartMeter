#!/usr/bin/env bash
#
# Build / flash a specific board variant.
#
# Each board gets its own build directory and generated sdkconfig, so
# devkitc1 and supermini never overwrite each other's configuration.
#
# VEDGA_DEEP=1 adds the deep-sleep cycle variant (task 19): a separate build
# directory build-<board>-deep with CONFIG_VEDGA_DEEP_SLEEP=y.
#
#   ./tools/build.sh <devkitc1|supermini> [idf.py action...]
#
# Examples:
#   ./tools/build.sh supermini build
#   ./tools/build.sh devkitc1 flash            # esptool (USB-UART bridge)
#   ./tools/build.sh supermini openocd-flash   # native USB JTAG, no boot mode needed
#   ./tools/build.sh supermini build flash monitor
#   VEDGA_DEEP=1 ./tools/build.sh devkitc1 build flash   # deep-sleep cycle build
#
# Flashing notes:
#   - devkitc1: flash/monitor via the CH343 bridge (/dev/ttyACM0).
#   - supermini: 'flash' uses the native USB Serial/JTAG (enter download mode
#     with BOOT+RESET first if the port is busy); 'openocd-flash' works any
#     time via the USB JTAG interface.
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

# The self-test variant is a deep-sleep build too.
if [ "${VEDGA_SELFTEST:-0}" = "1" ]; then
    VEDGA_DEEP=1
fi

if [ "${VEDGA_DEEP:-0}" = "1" ]; then
    DEFAULTS="${DEFAULTS};sdkconfig.defaults.deepsleep"
    BUILD_DIR="build-${BOARD}-deep"
fi

if [ "${VEDGA_SELFTEST:-0}" = "1" ]; then
    DEFAULTS="${DEFAULTS};sdkconfig.defaults.deepsleep_selftest"
    BUILD_DIR="build-${BOARD}-selftest"
fi

# A fresh build directory has no target configured (it would default to
# esp32): run set-target first so the requested action uses the right chip.
if [ ! -f "${BUILD_DIR}/CMakeCache.txt" ] && [ "${1}" != "openocd-flash" ]; then
    idf.py -B "${BUILD_DIR}" \
        -D "SDKCONFIG=${BUILD_DIR}/sdkconfig" \
        -D "SDKCONFIG_DEFAULTS=${DEFAULTS}" \
        set-target esp32c6 >/dev/null
fi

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

exec idf.py -B "$BUILD_DIR" \
    -D "SDKCONFIG=${BUILD_DIR}/sdkconfig" \
    -D "SDKCONFIG_DEFAULTS=${DEFAULTS}" \
    "$@"
