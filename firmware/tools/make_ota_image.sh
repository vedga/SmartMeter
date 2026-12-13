#!/usr/bin/env bash
#
# Build a Zigbee OTA upgrade image for zigbee2mqtt from the firmware binary.
#
# Reads the OTA parameters (manufacturer code, file version) from
# main/app_config.h and the image type from the board header, so they cannot
# drift from the client-side constants. The image type is unique per board,
# which keeps z2m from delivering an image to the wrong board variant.
#
#   ./tools/make_ota_image.sh <devkitc1|supermini>
#
# Output (in firmware/dist/):
#   - <manuf>-<image>-<version>-ota-file.zigbee   the OTA image
#   - index-<board>.json                          a z2m OTA override index entry
#   - index.json                                  merged index of both boards
#                                                 (absolute urls; attached to
#                                                 the GitHub release and used
#                                                 as the z2m override index,
#                                                 task 27)
#
# To publish an update:
#   1. Bump VEDGA_FW_VERSION and VEDGA_OTA_FILE_VERSION in
#      firmware/main/app_config.h (OTA version must be higher than the
#      version currently running on the devices).
#   2. Rebuild both boards: tools/build.sh devkitc1 build
#                           tools/build.sh supermini build
#   3. Run this script per board (the merged dist/index.json appears after
#      both boards are done).
#   4. Publish a GitHub release with the images + dist/index.json attached
#      (the z2m override index points to releases/latest/download/index.json,
#      so the image urls use the releases/latest/download base too).
#   5. In z2m: "Schedule update" for the device (the automatic check runs
#      once per ota.update_check_interval, default 1 day, and only marks the
#      state; the install itself needs one click).
#
set -euo pipefail

BOARD="${1:-}"
case "$BOARD" in
devkitc1|supermini) ;;
*)
    echo "usage: $0 <devkitc1|supermini>" >&2
    exit 1
    ;;
esac

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
SDK_ROOT="${ESP_ZIGBEE_SDK:-/opt/esp-zigbee-sdk}"
TOOL="${SDK_ROOT}/tools/image_builder_tool/image_builder_tool.py"
BUILD_DIR="${ROOT}/build-${BOARD}"
OUT_DIR="${ROOT}/dist"
CFG="${ROOT}/main/app_config.h"
BOARD_CFG="${ROOT}/main/boards/board_${BOARD}.h"
BIN="${BUILD_DIR}/vedga_water_meter.bin"

# Model string used in the OTA header (max 32 bytes) and the index modelId.
HEADER_STRING="${OTA_HEADER_STRING:-Vedga Smart Meter}"

die() { echo "error: $*" >&2; exit 1; }

[ -f "$TOOL" ]      || die "image_builder_tool.py not found at $TOOL (set ESP_ZIGBEE_SDK)"
[ -f "$CFG" ]       || die "app_config.h not found at $CFG"
[ -f "$BOARD_CFG" ] || die "board header not found at $BOARD_CFG"
[ -f "$BIN" ]       || die "firmware binary not found: $BIN — run 'tools/build.sh ${BOARD} build' first"

read_hex_from() {
    sed -n "s/^#define $2[[:space:]]\+\(0x[0-9a-fA-F]\+\).*/\1/p" "$1" | head -n1
}

MANUF_ID="$(read_hex_from "$CFG" VEDGA_MANUFACTURER_CODE)"
IMAGE_TYPE="$(read_hex_from "$BOARD_CFG" VEDGA_OTA_IMAGE_TYPE)"
FILE_VERSION="$(read_hex_from "$CFG" VEDGA_OTA_FILE_VERSION)"

[ -n "$MANUF_ID" ]     || die "VEDGA_MANUFACTURER_CODE not found in app_config.h"
[ -n "$IMAGE_TYPE" ]   || die "VEDGA_OTA_IMAGE_TYPE not found in $BOARD_CFG"
[ -n "$FILE_VERSION" ] || die "VEDGA_OTA_FILE_VERSION not found in app_config.h"

# AGENTS.md section 17: a release image is built only with green tests. The
# host tests cover the pure LP-counter logic, the Node tests cover the z2m
# converter; the on-target tests run on the bench (tools/test.sh target).
echo "Running host tests ..."
"$ROOT/tools/test.sh" host
echo "Running z2m converter tests ..."
"$ROOT/tools/test.sh" z2m

mkdir -p "$OUT_DIR"

echo "Building OTA image for ${BOARD}: manuf=$MANUF_ID image=$IMAGE_TYPE version=$FILE_VERSION"
python3 "$TOOL" \
    --manuf-id "$MANUF_ID" \
    --image-type "$IMAGE_TYPE" \
    --file-version "$FILE_VERSION" \
    --header-string "$HEADER_STRING" \
    --tag 0x0000 "$BIN"

# The tool writes into the current directory.
OUT="$(find . -maxdepth 1 -name '*-ota-file.zigbee' -print | head -n1)"
[ -n "$OUT" ] || die "image_builder_tool produced no output file"
mv -f "$OUT" "$OUT_DIR/"
OUT_FILE="$OUT_DIR/$(basename "$OUT")"

# Generate a z2m OTA override index entry with the file metadata.
python3 - "$OUT_FILE" "$MANUF_ID" "$IMAGE_TYPE" "$FILE_VERSION" "$HEADER_STRING" "$BOARD" > "$OUT_DIR/index-${BOARD}.json" <<'PY'
import sys, hashlib, json, os

path, manuf_hex, image_hex, ver_hex, header, board = sys.argv[1:7]
manuf = int(manuf_hex, 0)
image = int(image_hex, 0)
version = int(ver_hex, 0)

data = open(path, 'rb').read()
entry = {
    "fileName": os.path.basename(path),
    "fileVersion": version,
    "fileSize": len(data),
    "url": "ota/" + os.path.basename(path),
    "imageType": image,
    "manufacturerCode": manuf,
    "sha512": hashlib.sha512(data).hexdigest(),
    "otaHeaderString": header,
    "modelId": header,
}
json.dump([entry], sys.stdout, indent=2)
PY

echo "Wrote $OUT_FILE"
echo "Wrote $OUT_DIR/index-${BOARD}.json"

# Task 27: after BOTH boards are built, merge the per-board indexes into one
# dist/index.json with ABSOLUTE urls. The z2m override index points to
# https://github.com/vedga/SmartMeter/releases/latest/download/index.json
# (always the latest release), so the image urls use the same base and
# resolve to the assets of that release. The base is overridable for forks.
if [ "$(find "$OUT_DIR" -maxdepth 1 -name 'index-*.json' | wc -l)" -ge 2 ]; then
    python3 - "$OUT_DIR" "${VEDGA_OTA_URL_BASE:-https://github.com/vedga/SmartMeter/releases/latest/download}" <<'PY'
import sys, json, glob, os

out, base = sys.argv[1:3]
base = base.rstrip('/')
entries = []
for idx_path in sorted(glob.glob(os.path.join(out, 'index-*.json'))):
    if os.path.basename(idx_path) == 'index.json':
        continue
    entry = json.load(open(idx_path, encoding='utf-8'))[0]
    entry['url'] = f"{base}/{entry['fileName']}"
    entries.append(entry)
json.dump(entries, open(os.path.join(out, 'index.json'), 'w', encoding='utf-8'),
          indent=2, ensure_ascii=False)
print(f"Wrote {os.path.join(out, 'index.json')} ({len(entries)} entries, base {base})")
PY
fi
