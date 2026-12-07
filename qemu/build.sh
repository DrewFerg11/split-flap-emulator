#!/usr/bin/env bash
# Build the pinned QEMU as an unmodified shared library (plan phase P8.1).
#
# Fetches exactly the commit in qemu/qemu.json, configures the Xtensa system
# emulator only, builds it, then links the objects QEMU itself produced into
# libqemu-xtensa.so without the executable's main(): the launcher
# (qemu/launcher.c) supplies the entry point. Nothing in the QEMU source is
# patched, and the script writes only below the output directory.
#
# Usage (inside the development container; tools/dev.sh bash qemu/build.sh):
#   qemu/build.sh [--out DIR]          default DIR: build/qemu
#
# Result: DIR/lib/libqemu-xtensa.so, with the verified source in DIR/src. The
# callback ABI is checked against that source before the script succeeds.
#
# Linux only: the library link step is specific to the ELF toolchain.

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="$REPO_ROOT/build/qemu"

while [ $# -gt 0 ]; do
    case "$1" in
        --out)
            OUT="$(mkdir -p "$2" && cd "$2" && pwd)"
            shift 2
            ;;
        *)
            echo "usage: qemu/build.sh [--out DIR]" >&2
            exit 2
            ;;
    esac
done

if [ "$(uname -s)" != "Linux" ]; then
    echo "qemu/build.sh: Linux only; run it through tools/dev.sh" >&2
    exit 2
fi

pin() { python3 -c "import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])" \
    "$REPO_ROOT/qemu/qemu.json" "$1"; }

REPOSITORY="$(pin repository)"
COMMIT="$(pin commit)"
TARGET="$(pin target)"
LIBRARY="$(pin library)"
SRC="$OUT/src"
BUILD="$OUT/build"
LIB_DIR="$OUT/lib"

# Source: the pinned commit only, and a tree that is not exactly it is refused
# rather than silently built.
if [ ! -d "$SRC/.git" ]; then
    mkdir -p "$SRC"
    git -C "$SRC" init -q
    git -C "$SRC" remote add origin "$REPOSITORY"
fi
if [ "$(git -C "$SRC" rev-parse --verify -q HEAD 2>/dev/null || true)" != "$COMMIT" ]; then
    git -C "$SRC" fetch -q --depth 1 origin "$COMMIT"
    git -C "$SRC" checkout -q --detach FETCH_HEAD
fi
HEAD_COMMIT="$(git -C "$SRC" rev-parse HEAD)"
if [ "$HEAD_COMMIT" != "$COMMIT" ]; then
    echo "qemu/build.sh: source is $HEAD_COMMIT but qemu/qemu.json pins $COMMIT" >&2
    exit 2
fi
if [ -n "$(git -C "$SRC" status --porcelain)" ]; then
    echo "qemu/build.sh: $SRC has local changes; remove it and rebuild" >&2
    exit 2
fi

# The ABI the launcher compiles against must be the one this source defines;
# checked before the long build so a bad pin fails in seconds.
python3 "$REPO_ROOT/tools/check_qemu_abi.py" --source "$SRC" \
    --record "$REPO_ROOT/qemu/abi.json" --header "$REPO_ROOT/qemu/abi.h"

JOBS="$(nproc)"
mkdir -p "$BUILD" "$LIB_DIR"
cd "$BUILD"

# Only what the ESP32 machine needs: TCG system emulation, gcrypt for the
# crypto peripherals and slirp for the Wi-Fi device model. -fPIC is required
# because the objects end up in a shared library, and PIE is off because its
# local-exec thread-local model cannot be linked into one.
if [ ! -f build.ninja ]; then
    "$SRC/configure" \
        --target-list="$TARGET" \
        --without-default-features \
        --enable-tcg --enable-system --enable-gcrypt --enable-slirp \
        --enable-fdt=system \
        --disable-pie --extra-cflags=-fPIC \
        --disable-werror
fi
ninja -j"$JOBS" qemu-system-xtensa

# Link the shared library from the objects and flags QEMU used for its own
# executable, minus the executable's main object. Removing the executable and
# rebuilding it makes ninja print the exact link command it runs.
EXECUTABLE="qemu-system-xtensa"
MAIN_OBJECT="$EXECUTABLE.p/system_main.c.o"
rm -f "$EXECUTABLE"
ninja -j"$JOBS" -v "$EXECUTABLE" > link.log
LINK_LINE="$(grep -E "^\[[0-9]+/[0-9]+\] .* -o $EXECUTABLE " link.log | tail -n 1 || true)"
if [ -z "$LINK_LINE" ]; then
    echo "qemu/build.sh: could not find the executable's link step in $BUILD/link.log" >&2
    exit 1
fi
LINK_CMD="${LINK_LINE#*] }"
# Objects and flags carry no spaces in their names, so word splitting is the
# intended way to rebuild the command; -pie belongs to executables only.
LINK_ARGS=()
for word in $LINK_CMD; do
    case "$word" in
        "$MAIN_OBJECT" | -pie) ;;
        "$EXECUTABLE") LINK_ARGS+=("$LIB_DIR/$LIBRARY") ;;
        *) LINK_ARGS+=("$word") ;;
    esac
done
LINK_ARGS+=(-shared)
"${LINK_ARGS[@]}"

# Prove the result: the recorded exports are all defined symbols.
python3 "$REPO_ROOT/tools/check_qemu_abi.py" --source "$SRC" \
    --record "$REPO_ROOT/qemu/abi.json" --header "$REPO_ROOT/qemu/abi.h" \
    --library "$LIB_DIR/$LIBRARY"
echo "built $LIB_DIR/$LIBRARY from $COMMIT"
