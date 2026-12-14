#!/usr/bin/env bash
# Build the controller firmware from source, for the environment named in
# controller.json, at the commit in firmware.json, and assemble the flash image
# QEMU boots (plan phase P8.2): 4 MiB for an ESP32 unless controller.json names
# another `chip` and `flash_mib`.
#
# CI does not use this script: it boots the firmware repository's released
# image (tools/fetch_controller_release.py). This is for trying a controller
# change that is not released yet; it needs PlatformIO and a lot of downloads.
#
# The firmware tree is fetched by tools/fetch_firmware.py and is never
# modified; PlatformIO builds in it, and its outputs land in the tree's own
# ignored `.pio` directory. Only the image and a derived config are written
# elsewhere.
#
# The firmware leaves `platform = espressif32` unpinned, so the emulator pins
# the platform itself (qemu/controller.json): tools/pin_platform.py writes a
# copy of the firmware's platformio.ini with only that line changed, and the
# build uses the copy. A pin bump therefore also reviews the platform version.
#
# Usage (inside the development container; tools/dev.sh bash qemu/build-controller.sh):
#   qemu/build-controller.sh [--out DIR]       default DIR: build/controller
#
# Result: DIR/flash.bin. PlatformIO's toolchains and packages are cached in
# build/pio (PLATFORMIO_CORE_DIR), so only the first build downloads them.
#
# The firmware tree must live on a case-sensitive filesystem: its own
# lib/sfctl/src/network.h would otherwise shadow the Arduino core's Network.h
# (`#include "Network.h"` in the core's WebServer). A Windows or macOS bind
# mount is case-insensitive, so there set SFEMU_FIRMWARE_CACHE to a path on the
# container's own filesystem, for example
#   SFEMU_FIRMWARE_CACHE=/tmp/firmware bash qemu/build-controller.sh

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="$REPO_ROOT/build/controller"

while [ $# -gt 0 ]; do
    case "$1" in
        --out)
            OUT="$(mkdir -p "$2" && cd "$2" && pwd)"
            shift 2
            ;;
        *)
            echo "usage: qemu/build-controller.sh [--out DIR]" >&2
            exit 2
            ;;
    esac
done

mkdir -p "$OUT"
export PLATFORMIO_CORE_DIR="${PLATFORMIO_CORE_DIR:-$REPO_ROOT/build/pio}"
FIRMWARE_CACHE="${SFEMU_FIRMWARE_CACHE:-$REPO_ROOT/build/firmware-linux}"

setting() { python3 -c "import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])" \
    "$REPO_ROOT/qemu/controller.json" "$1"; }
setting_or() { python3 -c "import json,sys; print(json.load(open(sys.argv[1])).get(sys.argv[2], sys.argv[3]))" \
    "$REPO_ROOT/qemu/controller.json" "$1" "$2"; }
ENVIRONMENT="$(setting environment)"
PLATFORM="$(setting platform)"
# The chip and flash size of the controller's board; an ESP32 with 4 MiB unless
# controller.json says otherwise.
CHIP="$(setting_or chip esp32)"
FLASH_MIB="$(setting_or flash_mib 4)"

# The pinned firmware, verified against firmware.json by the fetch script.
python3 "$REPO_ROOT/tools/fetch_firmware.py" --pin "$REPO_ROOT/firmware.json" \
    --cache-dir "$FIRMWARE_CACHE" > "$OUT/firmware-source.json"
PROJECT="$FIRMWARE_CACHE/firmware/controller"

python3 "$REPO_ROOT/tools/pin_platform.py" "$PROJECT/platformio.ini" "$OUT/platformio.ini" \
    "$PLATFORM"
(cd "$PROJECT" && pio run -c "$OUT/platformio.ini" -e "$ENVIRONMENT")

BUILD="$PROJECT/.pio/build/$ENVIRONMENT"
BOOT_APP0="$PLATFORMIO_CORE_DIR/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin"
python3 "$REPO_ROOT/tools/make_flash_image.py" \
    --bootloader "$BUILD/bootloader.bin" \
    --partitions "$BUILD/partitions.bin" \
    --boot-app0 "$BOOT_APP0" \
    --app "$BUILD/firmware.bin" \
    --chip "$CHIP" \
    --size-mib "$FLASH_MIB" \
    --out "$OUT/flash.bin"
echo "built $OUT/flash.bin"
