#!/usr/bin/env bash
#
# Build a Zigbee OTA upgrade image for zigbee2mqtt from the firmware binary.
#
# Reads the OTA parameters (manufacturer code, image type, file version)
# directly from firmware/main/app_config.h so they cannot drift from the
# client-side constants.
#
#   ./tools/make_ota_image.sh
#
# Output (in firmware/dist/):
#   - <manuf>-<image>-<version>-ota-file.zigbee   the OTA image
#   - index.json                                  a z2m OTA override index entry
#
# To publish an update:
#   1. Bump VEDGA_FW_VERSION and VEDGA_OTA_FILE_VERSION in
#      firmware/main/app_config.h (OTA version must be higher than the
#      version currently running on the devices).
#   2. Rebuild:  idf.py build
#   3. Run this script.
#   4a. Frontend: upload the .zigbee file in the z2m OTA page.
#   4b. Or: copy index.json + .zigbee into the z2m data dir and run a
#       per-request check/update with the index path (no global config).
#
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
SDK_ROOT="${ESP_ZIGBEE_SDK:-/opt/esp-zigbee-sdk}"
TOOL="${SDK_ROOT}/tools/image_builder_tool/image_builder_tool.py"
BUILD_DIR="${ROOT}/build"
OUT_DIR="${ROOT}/dist"
CFG="${ROOT}/main/app_config.h"
BIN="${BUILD_DIR}/vedga_water_meter.bin"

# Model string used in the OTA header (max 32 bytes) and the index modelId.
HEADER_STRING="${OTA_HEADER_STRING:-Vedga Smart Meter}"

die() { echo "error: $*" >&2; exit 1; }

[ -f "$TOOL" ] || die "image_builder_tool.py not found at $TOOL (set ESP_ZIGBEE_SDK)"
[ -f "$CFG" ]  || die "app_config.h not found at $CFG"
[ -f "$BIN" ]  || die "firmware binary not found: $BIN — run 'idf.py build' first"

read_hex() {
    sed -n "s/^#define $1[[:space:]]\+\(0x[0-9a-fA-F]\+\).*/\1/p" "$CFG" | head -n1
}

MANUF_ID="$(read_hex VEDGA_MANUFACTURER_CODE)"
IMAGE_TYPE="$(read_hex VEDGA_OTA_IMAGE_TYPE)"
FILE_VERSION="$(read_hex VEDGA_OTA_FILE_VERSION)"

[ -n "$MANUF_ID" ]     || die "VEDGA_MANUFACTURER_CODE not found in app_config.h"
[ -n "$IMAGE_TYPE" ]   || die "VEDGA_OTA_IMAGE_TYPE not found in app_config.h"
[ -n "$FILE_VERSION" ] || die "VEDGA_OTA_FILE_VERSION not found in app_config.h"

mkdir -p "$OUT_DIR"

echo "Building OTA image: manuf=$MANUF_ID image=$IMAGE_TYPE version=$FILE_VERSION"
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
python3 - "$OUT_FILE" "$MANUF_ID" "$IMAGE_TYPE" "$FILE_VERSION" "$HEADER_STRING" > "$OUT_DIR/index.json" <<'PY'
import sys, hashlib, json, os

path, manuf_hex, image_hex, ver_hex, header = sys.argv[1:6]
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
echo "Wrote $OUT_DIR/index.json"
