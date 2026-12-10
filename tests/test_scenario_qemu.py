"""Exercise the scenario executor against the real controller and three module processes."""

from dataclasses import replace
from pathlib import Path

import pytest

from split_flap_emulator.qemu_console import launch_scenario, missing_pieces
from split_flap_emulator.scenario import Executor, ScenarioFailure, Step, load

ROOT = Path(__file__).resolve().parents[1]


@pytest.mark.skipif(
    bool(missing_pieces("SFEMU_MODULE")),
    reason="needs the QEMU controller image, library, launcher and native module executable",
)
def test_three_module_scenario(tmp_path):
    scenario = load(ROOT / "scenarios" / "three-modules.yaml")
    hardware = ROOT / "qemu" / "tests" / "hardware-3.json"
    with launch_scenario(hardware, tmp_path / "flash.bin") as transport:
        executor = Executor(transport)
        executor.run(scenario)
        before = transport.observe(scenario.timeout_s, module=3)
        reset_at = before.time_ns // 1_000_000 + 1_000
        reset = Step("inject_fault", {"module": 3, "kind": "reset", "at_ms": reset_at})
        executor.run(replace(scenario, steps=(reset, Step("advance", 1_050))))
        after = transport.observe(scenario.timeout_s, module=3)
        assert after.time_ns >= reset_at * 1_000_000
        assert after.generation == before.generation + 1
        failure = replace(scenario, steps=(Step("assert_console", "never produced"),))
        with pytest.raises(ScenarioFailure, match="step 1.*never produced"):
            executor.run(failure)
