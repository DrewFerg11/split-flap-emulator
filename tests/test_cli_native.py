"""Verify the cooperative controller can run a YAML wall and produce artifacts."""

import json
import os
import re
from pathlib import Path

import pytest

from split_flap_emulator import cli
from split_flap_emulator.qemu_console import launch_native
from split_flap_emulator.scenario import Executor, Scenario, Step

ROOT = Path(__file__).resolve().parents[1]


pytestmark = pytest.mark.skipif(
    not all(
        os.environ.get(key)
        for key in (
            "SFEMU_NATIVE_WALL",
            "SFEMU_MODULE",
            "SFEMU_NATIVE_BUILD_INFO",
        )
    ),
    reason="needs a cooperative controller build, module executable and build identity",
)


@pytest.mark.parametrize(
    ("scenario", "hardware", "expected"),
    [
        ("three-modules", "three-modules", "[3] at flap 12:"),
        ("mixed-wall-enumeration", "mixed-sizes", "3 modules placed"),
        ("stall-and-recover", "three-modules", "[1] stopped: STALL"),
        ("calibrate-module", "three-modules", "so this is now flap 0 (saved)"),
    ],
)
def test_native_yaml_wall(tmp_path, scenario, hardware, expected):
    output = tmp_path / "run"
    assert (
        cli.main(
            [
                "run",
                str(ROOT / "scenarios" / f"{scenario}.yaml"),
                "--hardware",
                str(ROOT / "hardware" / f"{hardware}.yaml"),
                "--mode",
                "native",
                "--out",
                str(output),
                "--build-info",
                os.environ["SFEMU_NATIVE_BUILD_INFO"],
            ]
        )
        == 0
    )
    report = json.loads((output / "report.json").read_text())
    assert report["mode"] == "native" and report["status"] == "passed"
    state = json.loads((output / "state.json").read_text())
    assert [m["module"] for m in state["modules"]] == [1, 2, 3]
    assert expected in (output / "console.log").read_text()


def test_reset_restores_saved_setting(tmp_path):
    hardware = ROOT / "qemu" / "tests" / "hardware-3.json"
    with launch_native(hardware, tmp_path / "settings", 1) as transport:
        executor = Executor(transport)
        executor.run(
            Scenario(
                "Save a non-default duty",
                (
                    Step("wait_for", "selected module"),
                    Step("send", "1 set slow 24"),
                    Step("wait_for", "[1] saved"),
                ),
            )
        )
        before = transport.observe(10, module=1)
        reset_at = before.time_ns // 1_000_000 + 2_000
        executor.run(
            Scenario(
                "Reset and confirm the saved duty",
                (
                    Step("inject_fault", {"module": 1, "kind": "reset", "at_ms": reset_at}),
                    Step("advance", 2_050),
                    Step("send", "enum"),
                    Step("wait_for", "3 modules placed"),
                    Step("send", "1 s"),
                    Step("wait_for", "[1] idle"),
                    Step("send", "1 cfg"),
                    Step("wait_for", "slow"),
                ),
            )
        )
        assert transport.observe(10, module=1).generation == before.generation + 1
        assert re.search(r"^\s+slow\s+24\s", "\n".join(executor.transcript), re.MULTILINE)
