"""Verify the actual CLI can write artifacts for a source-built controller."""

import json
import os
import subprocess
from pathlib import Path

import pytest

from split_flap_emulator import buildinfo, cli
from split_flap_emulator.qemu_console import missing_pieces

ROOT = Path(__file__).resolve().parents[1]


@pytest.mark.skipif(
    bool(missing_pieces("SFEMU_MODULE")),
    reason="needs the pinned controller image, QEMU library, launcher and native module",
)
def test_cli_realtime_run(tmp_path):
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
    output = tmp_path / "run"
    assert (
        cli.main(
            [
                "run",
                str(ROOT / "scenarios" / "three-modules.yaml"),
                "--hardware",
                str(ROOT / "qemu" / "tests" / "hardware-3.json"),
                "--speed",
                "realtime",
                "--out",
                str(output),
                "--build-info",
                str(identity),
            ]
        )
        == 0
    )
    assert json.loads((output / "report.json").read_text())["status"] == "passed"
    assert len(json.loads((output / "state.json").read_text())["modules"]) == 3
