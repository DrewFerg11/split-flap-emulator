"""Verify the cooperative controller can run a YAML wall and produce artifacts."""

import json
import os
from pathlib import Path

import pytest

from split_flap_emulator import cli

ROOT = Path(__file__).resolve().parents[1]


@pytest.mark.skipif(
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
def test_native_yaml_wall(tmp_path):
    output = tmp_path / "run"
    assert (
        cli.main(
            [
                "run",
                str(ROOT / "scenarios" / "three-modules.yaml"),
                "--hardware",
                str(ROOT / "hardware" / "three-modules.yaml"),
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
    assert "[3] at flap 12:" in (output / "console.log").read_text()
