"""Tests for the baseline driver and for the checked-in baselines themselves."""

from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest
import yaml

REPO_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO_ROOT / "tools"))

import check_baselines as driver  # noqa: E402

ENTRIES = [
    {"scenario": "fast-one", "hardware": "wall", "slow": False},
    {"scenario": "fast-two", "hardware": "wall", "slow": False},
    {"scenario": "big", "hardware": "table", "slow": True},
]


def check_all(*, run=None, check=None, include_slow=False, only=None):
    ran = []

    def default_run(scenario, hardware, out, build_info):
        ran.append(scenario.stem)
        return 0

    results = driver.check_all(
        ENTRIES,
        out=Path("runs"),
        build_info=Path("id.json"),
        include_slow=include_slow,
        only=only,
        run=run or default_run,
        check=check or (lambda run_dir, baseline: (0, "")),
        root=Path("root"),
    )
    return results, ran


def test_scenarios_that_match_pass_and_slow_ones_are_skipped_by_default():
    results, ran = check_all()
    assert [(r["scenario"], r["status"]) for r in results] == [
        ("fast-one", "match"),
        ("fast-two", "match"),
        ("big", "skipped"),
    ]
    assert ran == ["fast-one", "fast-two"]
    assert driver.exit_status(results) == 0


def test_the_slow_scenarios_run_when_asked_or_named():
    assert [r["status"] for r in check_all(include_slow=True)[0]] == ["match"] * 3
    results, ran = check_all(only=["big"])
    assert [r["scenario"] for r in results] == ["big"] and ran == ["big"]


def test_drift_is_reported_with_the_tools_words_and_exits_one():
    def check(run_dir, baseline):
        if run_dir.name == "fast-two":
            return 1, "moves[2].error_counts: expected 10 ± 0, observed 99"
        return 0, ""

    results, _ = check_all(check=check)
    drifted = next(r for r in results if r["status"] == "drift")
    assert drifted["scenario"] == "fast-two" and "expected 10" in drifted["detail"]
    assert driver.exit_status(results) == 1


def test_a_failed_run_or_an_unusable_baseline_is_an_error_that_outranks_drift():
    results, _ = check_all(run=lambda s, h, o, b: 1 if s.stem == "fast-one" else 0)
    assert results[0] == {
        "scenario": "fast-one",
        "status": "error",
        "detail": "the run exited with 1",
    }
    assert driver.exit_status(results) == 2

    results, _ = check_all(check=lambda run_dir, baseline: (2, "baseline unreadable"))
    assert {r["status"] for r in results if r["status"] != "skipped"} == {"error"}
    mixed = [
        {"status": "drift"},
        {"status": "error"},
        {"status": "match"},
    ]
    assert driver.exit_status(mixed) == 2


def test_the_table_lists_every_result():
    table = driver.markdown(check_all()[0])
    assert "| fast-one | match |" in table and "| big | skipped | slow |" in table


def test_an_unknown_name_is_an_error(tmp_path, capsys):
    assert driver.main(["--build-info", str(tmp_path / "id.json"), "--only", "nonesuch"]) == 2
    assert "no baseline for nonesuch" in capsys.readouterr().err


@pytest.mark.parametrize(
    "text",
    [
        "[]",
        "{}",
        '[{"scenario": "a", "hardware": "w"}]',
        '[{"scenario": "a", "hardware": "w", "slow": "no"}]',
        '[{"scenario": "a", "hardware": "w", "slow": false}, '
        '{"scenario": "a", "hardware": "w", "slow": false}]',
        "not json",
    ],
)
def test_a_malformed_index_is_refused(tmp_path, text):
    index = tmp_path / "index.json"
    index.write_text(text, encoding="utf-8")
    with pytest.raises(ValueError):
        driver.load_index(index)


@pytest.mark.parametrize("entry", driver.load_index(driver.INDEX), ids=lambda e: e["scenario"])
def test_every_checked_in_baseline_belongs_to_its_scenario(entry):
    scenario, hardware, baseline = driver.paths(entry)
    assert scenario.is_file() and hardware.is_file() and baseline.is_file()
    name = yaml.safe_load(scenario.read_text(encoding="utf-8"))["name"]
    data = json.loads(baseline.read_text(encoding="utf-8"))
    assert data["schema"] == 1
    # The baseline was captured from this scenario, natively, with the defaults.
    assert data["identity"]["scenario"] == name
    assert data["identity"]["mode"] == "native"
    assert data["steps"], "a baseline records the scenario's steps"
    tolerance = data["tolerances"]
    assert tolerance["step_seconds"] is None, "wall time varies with the runner"
    # The learned brake lead follows each move's own overshoot, which can differ
    # by a count or two with when a command lands; anything wider would hide a
    # change in the firmware's lead learning.
    assert tolerance["lead_counts"] <= 2


def test_every_baseline_file_is_in_the_index():
    indexed = {entry["scenario"] for entry in driver.load_index(driver.INDEX)}
    on_disk = {path.stem for path in driver.INDEX.parent.glob("*.json")} - {"index"}
    assert on_disk == indexed


def test_reuse_checks_the_existing_runs_and_runs_nothing(tmp_path):
    (tmp_path / "fast-one").mkdir()
    (tmp_path / "fast-one" / "report.json").write_text("{}", encoding="utf-8")

    def must_not_run(*args):
        raise AssertionError("--reuse must not run a scenario")

    results = driver.check_all(
        ENTRIES,
        out=tmp_path,
        build_info=Path("id.json"),
        include_slow=False,
        only=["fast-one", "fast-two"],
        reuse=True,
        run=must_not_run,
        check=lambda run_dir, baseline: (1, "moves[1].error_counts: expected 1, observed 9"),
        root=Path("root"),
    )
    assert [(r["scenario"], r["status"]) for r in results] == [
        ("fast-one", "drift"),
        ("fast-two", "error"),
    ]
    assert "no run in" in results[1]["detail"]
    assert driver.exit_status(results) == 2


def test_a_comparison_the_tool_could_not_make_is_an_error_not_drift(tmp_path):
    # The real comparison tool, on a directory with no run in it, exits 2.
    status, text = driver.check_run(tmp_path, driver.paths(driver.load_index(driver.INDEX)[0])[2])
    assert status == 2 and "report.json" in text
    results = driver.check_all(
        ENTRIES[:1],
        out=Path("runs"),
        build_info=Path("id.json"),
        include_slow=False,
        only=None,
        run=lambda *args: 0,
        check=lambda run_dir, baseline: (status, text),
        root=Path("root"),
    )
    assert results[0]["status"] == "error" and driver.exit_status(results) == 2


def test_naming_scenarios_selects_exactly_those_in_index_order():
    results, ran = check_all(only=["fast-two", "fast-one"])
    assert [r["scenario"] for r in results] == ["fast-one", "fast-two"]
    assert ran == ["fast-one", "fast-two"]
