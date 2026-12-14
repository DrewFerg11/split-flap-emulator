#!/usr/bin/env bash
# Smoke-test the emulator image before it is published (plan P10.1):
#
#   tools/container-smoke.sh IMAGE [VERSION]
#
# 1. The tool runs, and reports VERSION when one is given (PEP 440 spells a
#    release candidate 1.2.3rc1, so 1.2.3-rc.1 is compared in that form).
# 2. The image holds no firmware and no firmware-linked build.
# 3. From an empty cache, a core scenario runs: the run fetches the pinned
#    firmware, builds the native wall and module, and the report must say the
#    scenario passed in native mode. The output goes to SFEMU_SMOKE_OUT if set
#    (a directory the Docker daemon can mount; the default is a temporary one).

set -euo pipefail

IMAGE="${1:?usage: container-smoke.sh IMAGE [VERSION]}"
VERSION="${2:-}"

reported="$(docker run --rm "$IMAGE" --version)"
echo "$reported"
if [ -n "$VERSION" ]; then
    expected="${VERSION/-rc./rc}"
    if [ "$reported" != "sfemu $expected" ]; then
        echo "::error::the image reports '$reported', expected 'sfemu $expected'"
        exit 1
    fi
fi
docker run --rm "$IMAGE" validate /opt/sfemu/scenarios/three-modules.yaml

# find exits 1 when it meets a directory the image user cannot read, which says
# nothing about firmware, so the check reads its output and ignores its status.
found="$(docker run --rm --entrypoint sh "$IMAGE" -c \
    'find / -xdev \( -name node.cpp -o -name sfemu-module -o -name sfemu-native-wall -o -name bench.h \) 2>/dev/null || true')"
if [ -n "$found" ]; then
    echo "::error::firmware or a firmware-linked build is inside the image:"
    echo "$found"
    exit 1
fi

# The container user is uid 1000, so the output directory must be writable by it
# (docs/container.md, "File ownership").
out="${SFEMU_SMOKE_OUT:-$(mktemp -d)}"
mkdir -p "$out"
chmod 777 "$out"
docker run --rm -v "$out:/out" "$IMAGE" run /opt/sfemu/scenarios/three-modules.yaml \
    --hardware /opt/sfemu/hardware/three-modules.yaml --out /out/run
python3 - "$out/run/report.json" <<'PY'
import json
import sys

report = json.load(open(sys.argv[1]))
assert report["status"] == "passed" and report["mode"] == "native", report
print("scenario", repr(report["scenario"]), "passed in", report["mode"], "mode")
PY
