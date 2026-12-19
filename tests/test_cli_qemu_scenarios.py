"""Run the core scenarios in QEMU mode and, where the native wall exists, report parity."""

import importlib.util
import json
import os
import re
import subprocess
import sys
from pathlib import Path

import pytest

from split_flap_emulator import buildinfo, cli
from split_flap_emulator.qemu_console import missing_pieces

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("check_parity", ROOT / "tools" / "check_parity.py")
check_parity = importlib.util.module_from_spec(spec)
sys.modules["check_parity"] = check_parity
spec.loader.exec_module(check_parity)

NATIVE_PIECES = ("SFEMU_NATIVE_WALL", "SFEMU_NATIVE_BUILD_INFO")

pytestmark = pytest.mark.skipif(
    bool(missing_pieces("SFEMU_MODULE")),
    reason="needs the pinned controller image, QEMU library, launcher and native module",
)

# The same scenarios and wall descriptions the native mode runs
# (tests/test_cli_native.py), with the console line each one must reach.
CORE = [
    ("three-modules", "three-modules", "[3] at flap 12:"),
    ("mixed-wall-enumeration", "mixed-sizes", "3 modules placed"),
    ("stall-and-recover", "three-modules", "[1] stopped: STALL"),
    ("calibrate-module", "three-modules", "so this is now flap 0 (saved)"),
    ("bus-timeouts-and-recovery", "three-modules", "[1] no reply"),
]

# Scenarios that run in QEMU mode alone, and why. The controller finds a
# hot-plugged module from its console task, which only the real firmware image
# runs: the cooperative loop native mode builds has no hot-plug check, so there
# is no native run to compare with. Each names the modules the controller must
# home by itself, and no others: a recovery that also moved healthy modules
# would still end with module 2 in place.
QEMU_ONLY = [
    ("hot-plug", "three-modules", {2}),
]
AUTO_HOME = re.compile(r"^\[(\d+)\] homing \(new or reset since the last placement\)$")


def qemu_identity(tmp_path):
    fetch_path = Path(os.environ["SFEMU_FLASH_IMAGE"]).with_name("firmware-source.json")
    if not fetch_path.is_file():
        pytest.skip("needs controller build provenance beside the flash image")
    identity = tmp_path / "identity.json"
    identity.write_text(
        json.dumps(
            buildinfo.build_identity(
                fetch=json.loads(fetch_path.read_text(encoding="utf-8")),
                defines={},
                compiler=subprocess.check_output(["gcc", "--version"], text=True).splitlines()[0],
                core_root=ROOT / "core",
                shims_root=ROOT / "shims",
            )
        ),
        encoding="utf-8",
    )
    return identity


def run(scenario, hardware, mode, output, identity):
    return cli.main(
        [
            "run",
            str(ROOT / "scenarios" / f"{scenario}.yaml"),
            "--hardware",
            str(ROOT / "hardware" / f"{hardware}.yaml"),
            "--mode",
            mode,
            "--out",
            str(output),
            "--build-info",
            str(identity),
        ]
    )


def write_parity(directory, scenario, hardware, qemu_run, tmp_path):
    """Compare against a native run, or record why there is nothing to compare."""
    directory = Path(directory)
    directory.mkdir(parents=True, exist_ok=True)
    missing = [name for name in NATIVE_PIECES if not os.environ.get(name)]
    if missing:
        report = check_parity.skipped(
            scenario, "the native wall is unavailable at this firmware pin or build"
        )
    else:
        native_run = tmp_path / "native"
        status = run(
            scenario, hardware, "native", native_run, os.environ["SFEMU_NATIVE_BUILD_INFO"]
        )
        assert status == 0, "the scenario passes in QEMU mode but fails in native mode"
        report = check_parity.compare(qemu_run, native_run)
    (directory / f"{scenario}.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
    return report


@pytest.mark.parametrize(("scenario", "hardware", "expected"), CORE)
def test_core_scenario_in_qemu_mode(tmp_path, scenario, hardware, expected):
    identity = qemu_identity(tmp_path)
    output = tmp_path / "qemu"
    assert run(scenario, hardware, "qemu", output, identity) == 0
    report = json.loads((output / "report.json").read_text(encoding="utf-8"))
    assert report["mode"] == "qemu" and report["status"] == "passed"
    state = json.loads((output / "state.json").read_text(encoding="utf-8"))
    assert [module["module"] for module in state["modules"]] == [1, 2, 3]
    assert expected in (output / "console.log").read_text(encoding="utf-8")
    if os.environ.get("SFEMU_PARITY_DIR"):
        parity = write_parity(os.environ["SFEMU_PARITY_DIR"], scenario, hardware, output, tmp_path)
        assert parity["status"] != "differs", parity["differences"]


@pytest.mark.parametrize(("scenario", "hardware", "rehomed"), QEMU_ONLY)
def test_qemu_only_scenario(tmp_path, scenario, hardware, rehomed):
    identity = qemu_identity(tmp_path)
    output = tmp_path / "qemu"
    assert run(scenario, hardware, "qemu", output, identity) == 0
    report = json.loads((output / "report.json").read_text(encoding="utf-8"))
    assert report["mode"] == "qemu" and report["status"] == "passed"
    console = (output / "console.log").read_text(encoding="utf-8").splitlines()
    homed = {int(match[1]) for line in console if (match := AUTO_HOME.match(line.strip()))}
    assert homed == rehomed, f"homed by itself: {sorted(homed)}, expected {sorted(rehomed)}"
