#!/usr/bin/env bash
# The release gate's checks (plan P10.1), run inside the development container:
#
#   bash tools/dev.sh bash tools/run_release_gate.sh EVIDENCE_DIR TAG SHA
#
# It runs every step, records each result, and exits nonzero if any failed.
# EVIDENCE_DIR receives the logs, the test reports, the baseline runs and a
# summary (summary.md, summary.json). The workflow uploads it as an artifact and
# attaches it to the release.
#
# The steps check that the firmware pin is a released controller; fetch that
# controller's image and verify it against the pinned checksums; boot it in
# QEMU, drive its console and run the core scenarios against it, each compared
# with a native run (the parity report in EVIDENCE_DIR/parity); run every
# native scenario and compare each with its reviewed baseline
# (the slow 21 by 3 table included); and run the Python test suite.
#
# A test that is skipped has checked nothing, so a step that relies on a test
# fails if the report shows it skipped.
#
# Needs: build/qemu/lib/libqemu-xtensa.so and build/qemu/src/pc-bios (qemu/build.sh,
# cached by CI / QEMU), and network access for the release assets, the
# firmware fetch and pip.

set -uo pipefail

EVIDENCE="${1:?usage: run_release_gate.sh EVIDENCE_DIR TAG SHA}"
TAG="${2:?usage: run_release_gate.sh EVIDENCE_DIR TAG SHA}"
SHA="${3:?usage: run_release_gate.sh EVIDENCE_DIR TAG SHA}"

mkdir -p "$EVIDENCE/logs"
: > "$EVIDENCE/steps.tsv"
failed=0

step() {
    local name="$1" status=passed started=$SECONDS
    shift
    local log="$EVIDENCE/logs/$name.log"
    echo "::group::$name"
    if ! "$@" > "$log" 2>&1; then
        status=failed
        failed=1
        tail -n 40 "$log"
    fi
    echo "::endgroup::"
    echo "$name: $status"
    printf '%s\t%s\t%s\n' "$name" "$status" "$((SECONDS - started))" >> "$EVIDENCE/steps.tsv"
}

# Fail unless the pytest report REPORT ran at least one test and skipped none.
require_ran() {
    python3 - "$1" <<'PY'
import sys
import xml.etree.ElementTree as ET

root = ET.parse(sys.argv[1]).getroot()
suites = [root] if root.tag == "testsuite" else list(root.iter("testsuite"))
tests = sum(int(s.get("tests", 0)) for s in suites)
skipped = sum(int(s.get("skipped", 0)) for s in suites)
failures = sum(int(s.get("failures", 0)) + int(s.get("errors", 0)) for s in suites)
print(f"{tests} tests, {skipped} skipped, {failures} failed")
sys.exit(0 if tests > 0 and skipped == 0 and failures == 0 else 1)
PY
}

PY=/tmp/venv/bin/python
PYTEST=/tmp/venv/bin/pytest

firmware_pin() { python3 tools/release.py pin; }

controller_image() {
    python3 tools/fetch_controller_release.py --out build/controller --cache-dir build/release-cache
}

build() {
    python3 -m venv /tmp/venv &&
        /tmp/venv/bin/pip install -q -e ".[dev]" &&
        python3 tools/fetch_firmware.py --cache-dir build/release/firmware > build/release-source.json &&
        cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release &&
        cmake --build build/release --target sfemu-qemu-launcher sfemu-module sfemu-native-wall &&
        $PY tools/build_info.py --fetch build/release-source.json --compiler gcc --out build/identity.json
}

native_env() {
    SFEMU_NATIVE_WALL=/workspace/build/release/shims/native/sfemu-native-wall \
        SFEMU_MODULE=/workspace/build/release/shims/module/sfemu-module \
        SFEMU_NATIVE_BUILD_INFO=/workspace/build/identity.json \
        "$@"
}

# The released image in QEMU mode: boot, console, native modules, and the core
# scenarios, each compared with a native run (the parity report).
qemu_mode() {
    test -f build/qemu/lib/libqemu-xtensa.so ||
        { echo "the QEMU library is missing; build it with qemu/build.sh"; return 1; }
    native_env env \
        SFEMU_QEMU_LAUNCHER=/workspace/build/release/qemu/sfemu-qemu-launcher \
        SFEMU_QEMU_LIB=/workspace/build/qemu/lib/libqemu-xtensa.so \
        SFEMU_QEMU_SRC=/workspace/build/qemu/src \
        SFEMU_FLASH_IMAGE=/workspace/build/controller/flash.bin \
        SFEMU_QEMU_CHIP=esp32s3 \
        SFEMU_PARITY_DIR="$EVIDENCE/parity" \
        $PYTEST tests/test_qemu_boot_s3.py tests/test_qemu_boot.py tests/test_qemu_native_modules.py \
        tests/test_scenario_qemu.py tests/test_cli_qemu.py tests/test_cli_qemu_scenarios.py \
        -v -rs --junitxml="$EVIDENCE/qemu-mode.xml"
    local status=$?
    [ $status -eq 0 ] && require_ran "$EVIDENCE/qemu-mode.xml"
}

native_scenarios() {
    native_env $PYTEST tests/test_cli_native.py -v -rs --junitxml="$EVIDENCE/native-scenarios.xml"
    local status=$?
    [ $status -eq 0 ] && require_ran "$EVIDENCE/native-scenarios.xml"
}

baselines() {
    native_env $PY tools/check_baselines.py --build-info build/identity.json \
        --out "$EVIDENCE/baseline-runs" --include-slow | tee "$EVIDENCE/baselines.md"
}

python_suite() {
    native_env $PYTEST -q -rs --junitxml="$EVIDENCE/python-suite.xml"
}

step firmware-pin firmware_pin
step controller-image controller_image
step build build
step qemu-mode qemu_mode
step native-scenarios native_scenarios
step baselines baselines
step python-suite python_suite

# What the gate looked at, kept with the results.
cp qemu/controller-release.json firmware.json "$EVIDENCE/" 2>/dev/null
cp build/controller/firmware-source.json "$EVIDENCE/controller-source.json" 2>/dev/null
(cd build/controller 2>/dev/null && sha256sum flash.bin > "$OLDPWD/$EVIDENCE/flash.bin.sha256") 2>/dev/null

python3 tools/release.py summary --evidence "$EVIDENCE" --tag "$TAG" --sha "$SHA"
cat "$EVIDENCE/summary.md"
exit "$failed"
