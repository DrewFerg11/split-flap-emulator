#!/usr/bin/env bash
# Entrypoint of the emulator image.
#
#   sfemu-container run SCENARIO --hardware FILE --out DIR [sfemu run options]
#       fetch and build the pinned firmware if needed, then run the scenario
#       in native mode
#   sfemu-container build
#       only fetch and build
#   sfemu-container <anything else>
#       passed to sfemu (or any program, for `bash`)
#
# The firmware is fetched at the commit in firmware.json into the cache
# directory and built there, never into the image. Mount a volume on the cache
# directory to keep the fetch and the build between runs.

set -euo pipefail

home="${SFEMU_HOME:-/opt/sfemu}"
cache="${SFEMU_CACHE:-$HOME/.cache/sfemu}"
build="$cache/build"

build_native() {
    mkdir -p "$cache"
    # The build looks for the firmware tree at <build>/firmware/firmware.
    python3 "$home/tools/fetch_firmware.py" --pin "$home/firmware.json" \
        --cache-dir "$build/firmware" > "$cache/firmware-source.json"
    cmake -S "$home" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        > "$cache/configure.log" 2>&1 || { cat "$cache/configure.log" >&2; return 1; }
    cmake --build "$build" --target sfemu-module
    if [ -f "$build/firmware/firmware/controller/lib/sfctl/src/bench.h" ]; then
        cmake --build "$build" --target sfemu-native-wall
    else
        echo "sfemu-container: this firmware revision has no cooperative controller" \
            "entry point, so the native wall is unavailable" >&2
        # A cache volume that outlives a pin change can hold the wall built
        # from the previous pin. The build identity below names this pin, so
        # a leftover binary would run under the wrong provenance: remove it,
        # and a run then fails because there is no wall.
        rm -f "$build/shims/native/sfemu-native-wall"
    fi
    python3 "$home/tools/build_info.py" --fetch "$cache/firmware-source.json" \
        --compiler gcc --out "$cache/build-info.json"
}

case "${1:-}" in
    build)
        build_native
        ;;
    run)
        shift
        build_native
        export SFEMU_MODULE="$build/shims/module/sfemu-module"
        export SFEMU_NATIVE_WALL="$build/shims/native/sfemu-native-wall"
        if [ ! -x "$SFEMU_NATIVE_WALL" ]; then
            echo "sfemu-container: run needs the native wall, which the pinned firmware" \
                "cannot build; nothing was run" >&2
            exit 2
        fi
        exec sfemu run "$@" --mode native --build-info "$cache/build-info.json"
        ;;
    "")
        exec sfemu --help
        ;;
    *)
        # sfemu subcommands pass through; anything else is run as given.
        if command -v "$1" > /dev/null 2>&1; then exec "$@"; fi
        exec sfemu "$@"
        ;;
esac
