#!/usr/bin/env bash
# The nightly checks (plan P10.2), run inside the development container:
#
#   bash tools/dev.sh bash tools/run_nightly.sh EVIDENCE_DIR FIRMWARE SEEDS FIRST_SEED
#
# FIRMWARE is "pinned" (the commit in firmware.json) or "main" (the head of the
# firmware repository's main branch, so a firmware change that breaks the
# emulator shows up the next night and not at the next pin bump).
#
# It runs every step, records each result, and exits nonzero if any failed:
#
#   native-scenarios  the native scenario tests: sensor and motor faults, resets,
#                     bus noise and clashes
#   baselines         every checked-in scenario against its reviewed baseline,
#                     the slow 21 by 3 table (63 modules) included
#   soak              the scenarios again with SEEDS consecutive random seeds
#                     from FIRST_SEED, including the PY32 encoder wrap and the
#                     power loss and brownout scenario
#
# A test that is skipped has checked nothing, so native-scenarios fails if the
# report shows a skip. Against "main" the baselines are expected to move when
# the firmware's behaviour does; that failure is the signal.
#
# EVIDENCE_DIR receives the logs, the reports and summary.md.

set -uo pipefail

EVIDENCE="${1:?usage: run_nightly.sh EVIDENCE_DIR FIRMWARE SEEDS FIRST_SEED}"
FIRMWARE="${2:?usage: run_nightly.sh EVIDENCE_DIR FIRMWARE SEEDS FIRST_SEED}"
SEEDS="${3:?usage: run_nightly.sh EVIDENCE_DIR FIRMWARE SEEDS FIRST_SEED}"
FIRST_SEED="${4:?usage: run_nightly.sh EVIDENCE_DIR FIRMWARE SEEDS FIRST_SEED}"

case "$FIRMWARE" in
    pinned | main) ;;
    *) echo "FIRMWARE must be 'pinned' or 'main', not '$FIRMWARE'" >&2; exit 2 ;;
esac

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
PIN=firmware.json

# For "main": a pin file naming the commit main has right now, written beside
# the evidence so the summary shows exactly what was tested.
resolve_main() {
    local repository sha
    repository=$(python3 -c 'import json; print(json.load(open("firmware.json"))["repository"])') &&
        sha=$(git ls-remote "$repository" refs/heads/main | cut -f1) &&
        [ -n "$sha" ] || { echo "could not resolve the firmware repository's main branch"; return 1; }
    printf '{"repository": "%s", "ref": "main", "commit": "%s"}\n' "$repository" "$sha" \
        > "$EVIDENCE/firmware-main.json"
}

firmware_pin() {
    [ "$FIRMWARE" = main ] && { resolve_main || return 1; }
    echo "firmware under test: $(cat "$PIN")"
}

build() {
    # A fresh checkout has no build/ yet, and the fetch below writes into it.
    mkdir -p build &&
        python3 -m venv /tmp/venv &&
        /tmp/venv/bin/pip install -q -e ".[dev]" &&
        python3 tools/fetch_firmware.py --pin "$PIN" --cache-dir build/release/firmware \
            > build/nightly-source.json &&
        cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release &&
        cmake --build build/release --target sfemu-module sfemu-native-wall &&
        $PY tools/build_info.py --fetch build/nightly-source.json --compiler gcc \
            --out build/identity.json
}

native_env() {
    SFEMU_NATIVE_WALL=/workspace/build/release/shims/native/sfemu-native-wall \
        SFEMU_MODULE=/workspace/build/release/shims/module/sfemu-module \
        SFEMU_NATIVE_BUILD_INFO=/workspace/build/identity.json \
        "$@"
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

soak() {
    native_env $PY tools/soak.py --build-info build/identity.json --seeds "$SEEDS" \
        --first-seed "$FIRST_SEED" --out "$EVIDENCE/soak-runs" | tee "$EVIDENCE/soak.md"
}

# Which pin file the build fetches.
[ "$FIRMWARE" = main ] && PIN="$EVIDENCE/firmware-main.json"

step firmware-pin firmware_pin
# Nothing after the build can run without it.
step build build
if [ "$(awk -F'\t' '$1 == "build" {print $2}' "$EVIDENCE/steps.tsv")" = passed ]; then
    step native-scenarios native_scenarios
    step baselines baselines
    step soak soak
fi

# Everything that was run, in one page for the job summary and the tracking issue.
python3 - "$EVIDENCE" "$FIRMWARE" "$SEEDS" "$FIRST_SEED" <<'PY'
import sys
from pathlib import Path

evidence, firmware, seeds, first = Path(sys.argv[1]), *sys.argv[2:5]
lines = [f"## Nightly run against the {firmware} firmware", ""]
pin = evidence / "firmware-main.json"
if pin.is_file():
    lines += [f"Firmware: `{pin.read_text().strip()}`", ""]
lines += [f"Soak: {seeds} seeds from {first}.", "", "| Step | Result | Seconds |", "| --- | --- | --- |"]
for row in (evidence / "steps.tsv").read_text().splitlines():
    name, status, seconds = row.split("\t")
    lines.append(f"| {name} | {status} | {seconds} |")
for title, name in (("Baselines", "baselines.md"), ("Soak", "soak.md")):
    path = evidence / name
    if path.is_file():
        lines += ["", f"### {title}", "", path.read_text().rstrip()]
(evidence / "summary.md").write_text("\n".join(lines) + "\n")
PY
cat "$EVIDENCE/summary.md"
exit "$failed"
