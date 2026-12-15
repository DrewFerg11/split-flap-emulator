"""Tests for the seed soak driver and for the scenarios it runs."""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO_ROOT / "tools"))

import soak  # noqa: E402

from split_flap_emulator import scenario  # noqa: E402


def run_soak(status_for=lambda name, seed: 0, **kwargs):
    calls = []

    def run(scenario_path, hardware, out, build_info, seed):
        calls.append((scenario_path.stem, hardware.stem, out.name, seed))
        return status_for(scenario_path.stem, seed)

    results = soak.soak(
        seeds=kwargs.pop("seeds", range(5, 8)),
        out=Path("out"),
        build_info=Path("identity.json"),
        run=run,
        **kwargs,
    )
    return results, calls


def test_every_scenario_runs_once_per_seed_on_its_own_wall():
    results, calls = run_soak()
    assert len(results) == len(soak.SOAK) * 3
    assert {r["status"] for r in results} == {"passed"}
    assert ("py32-encoder-wrap", "three-modules", "py32-encoder-wrap-seed6", 6) in calls
    assert ("mixed-wall-enumeration", "mixed-sizes", "mixed-wall-enumeration-seed5", 5) in calls


def test_only_limits_the_scenarios():
    results, _ = run_soak(only=["stall-and-recover"])
    assert {r["scenario"] for r in results} == {"stall-and-recover"}


@pytest.mark.parametrize(
    ("status", "verdict", "exit_code"),
    [(0, "passed", 0), (1, "failed", 1), (2, "error", 2), (64, "error", 2)],
)
def test_run_status_maps_to_a_verdict_and_an_exit_status(status, verdict, exit_code):
    results, _ = run_soak(lambda name, seed: status, only=["three-modules"], seeds=range(1))
    assert [r["status"] for r in results] == [verdict]
    assert soak.exit_status(results) == exit_code


def test_an_error_outranks_a_failure():
    results = [
        {"scenario": "a", "seed": 1, "status": "failed"},
        {"scenario": "b", "seed": 2, "status": "error"},
    ]
    assert soak.exit_status(results) == 2


def test_the_table_names_the_seed_and_the_command_to_repeat_a_failure():
    results, _ = run_soak(
        lambda name, seed: 1 if (name, seed) == ("three-modules", 6) else 0,
    )
    table = soak.markdown(results)
    assert "| three-modules | 3 | 2 | 1 | 0 |" in table
    assert "seed 6 (failed)" in table
    assert "--seed 6" in table and "--hardware hardware/three-modules.yaml" in table
    assert "Runs to repeat" not in soak.markdown(run_soak()[0])


@pytest.mark.parametrize(
    "argv",
    [
        ["--seeds", "0", "--first-seed", "1"],
        ["--seeds", "5", "--first-seed", "-1"],
        ["--seeds", "5", "--first-seed", str(0xFFFFFFFF)],
        ["--seeds", "1", "--first-seed", "1", "--scenario", "no-such-scenario"],
    ],
)
def test_bad_arguments_are_refused_before_anything_runs(argv, capsys):
    assert soak.main(["--build-info", "identity.json", *argv]) == 2
    assert "soak:" in capsys.readouterr().err


def test_the_soak_scenarios_and_their_walls_exist_and_validate():
    for name, wall in soak.SOAK:
        path = REPO_ROOT / "scenarios" / f"{name}.yaml"
        assert (REPO_ROOT / "hardware" / f"{wall}.yaml").is_file()
        assert scenario.load(path).name


def test_the_wrap_scenario_covers_three_wraps_and_ends_homed():
    """About twenty revolutions of forward moves, then a home after the wraps."""
    steps = scenario.load(REPO_ROOT / "scenarios" / "py32-encoder-wrap.yaml").steps
    moves = [s.value for s in steps if s.action == "send" and s.value.startswith("1 f ")]
    revolutions = len(moves) / 2  # each move is about half a drum turn: flap 26 of 52, then 0
    wraps = revolutions * 10856 / 65536
    assert wraps >= 3
    sends = [s.value for s in steps if s.action == "send"]
    assert sends[-1] == "1 home" and sends.index("1 home") < sends.index(moves[0])
