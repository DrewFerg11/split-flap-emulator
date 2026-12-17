import json
import subprocess
import sys
from pathlib import Path

TOOL = Path(__file__).resolve().parents[1] / "tools" / "check_parity.py"


def invoke(*args):
    return subprocess.run(
        [sys.executable, TOOL, *args], capture_output=True, text=True, check=False
    )


def make_run(path, mode, *, positions=(5.0, 12.0), flaps=40, actions=("send", "wait_settled")):
    path.mkdir()
    base = {"schema": 1, "scenario": "Example", "speed": "max", "seed": 1}
    (path / "report.json").write_text(
        json.dumps({**base, "mode": mode, "status": "passed"}), encoding="utf-8"
    )
    (path / "timeline.json").write_text(
        json.dumps({"schema": 1, "events": [{"action": action} for action in actions]}),
        encoding="utf-8",
    )
    modules = [
        {"module": number, "flaps": flaps, "position_flaps": position}
        for number, position in enumerate(positions, 1)
    ]
    (path / "state.json").write_text(
        json.dumps({"schema": 1, "modules": modules}), encoding="utf-8"
    )
    return path


def test_runs_that_agree_match(tmp_path):
    qemu = make_run(tmp_path / "qemu", "qemu", positions=(5.0, 12.0))
    native = make_run(tmp_path / "native", "native", positions=(5.4, 11.7))
    report = tmp_path / "report.json"
    result = invoke("compare", qemu, native, "--report", report)
    assert result.returncode == 0, result.stderr
    assert "| Example | match |" in result.stdout
    data = json.loads(report.read_text(encoding="utf-8"))
    assert data["status"] == "match"
    assert abs(data["largest_position_gap_flaps"] - 0.4) < 1e-9


def test_position_distance_wraps_at_the_end_of_the_drum(tmp_path):
    qemu = make_run(tmp_path / "qemu", "qemu", positions=(39.8,))
    native = make_run(tmp_path / "native", "native", positions=(0.2,))
    assert invoke("compare", qemu, native).returncode == 0


def test_differences_are_reported(tmp_path):
    qemu = make_run(tmp_path / "qemu", "qemu", positions=(5.0, 12.0))
    native = make_run(tmp_path / "native", "native", positions=(8.0, 12.0))
    result = invoke("compare", qemu, native)
    assert result.returncode == 1
    assert "module 1" in result.stdout and "differs" in result.stdout
    assert invoke("compare", qemu, native, "--position-tolerance", "3").returncode == 0


def test_different_steps_modules_and_flap_counts_differ(tmp_path):
    qemu = make_run(tmp_path / "qemu", "qemu")
    for name, options in (
        ("steps", {"actions": ("send",)}),
        ("modules", {"positions": (5.0,)}),
        ("flaps", {"flaps": 45}),
    ):
        native = make_run(tmp_path / name, "native", **options)
        result = invoke("compare", qemu, native)
        assert result.returncode == 1, name


def test_mismatched_inputs_are_errors(tmp_path):
    qemu = make_run(tmp_path / "qemu", "qemu")
    wrong_mode = make_run(tmp_path / "wrong", "qemu")
    assert invoke("compare", qemu, wrong_mode).returncode == 2
    other = make_run(tmp_path / "other", "native")
    report = json.loads((other / "report.json").read_text(encoding="utf-8"))
    report["seed"] = 2
    (other / "report.json").write_text(json.dumps(report), encoding="utf-8")
    result = invoke("compare", qemu, other)
    assert result.returncode == 2 and "differs between" in result.stderr
    native = make_run(tmp_path / "native", "native")
    assert invoke("compare", qemu, native, "--position-tolerance", "-1").returncode == 2
    assert invoke("compare", qemu, native, "--position-tolerance", "nan").returncode == 2
    assert invoke("compare", qemu, tmp_path / "missing").returncode == 2


def test_failed_runs_are_not_compared(tmp_path):
    qemu = make_run(tmp_path / "qemu", "qemu")
    native = make_run(tmp_path / "native", "native")
    report = json.loads((native / "report.json").read_text(encoding="utf-8"))
    report["status"] = "failed"
    (native / "report.json").write_text(json.dumps(report), encoding="utf-8")
    assert invoke("compare", qemu, native).returncode == 2


def test_summary_lists_skipped_matching_and_differing_reports(tmp_path):
    reports = tmp_path / "reports"
    reports.mkdir()
    (reports / "a.json").write_text(
        json.dumps(
            {"schema": 1, "scenario": "A", "status": "skipped", "reason": "native unavailable"}
        ),
        encoding="utf-8",
    )
    (reports / "b.json").write_text(
        json.dumps(
            {
                "schema": 1,
                "scenario": "B",
                "status": "match",
                "largest_position_gap_flaps": 0.25,
                "differences": [],
            }
        ),
        encoding="utf-8",
    )
    result = invoke("summary", reports)
    assert result.returncode == 0
    assert "| A | skipped | native unavailable |" in result.stdout
    assert "| B | match | largest position gap 0.25 flaps |" in result.stdout
    (reports / "c.json").write_text(
        json.dumps(
            {"schema": 1, "scenario": "C", "status": "differs", "differences": ["module 1 moved"]}
        ),
        encoding="utf-8",
    )
    assert invoke("summary", reports).returncode == 1
    empty = tmp_path / "none"
    empty.mkdir()
    assert "No parity reports." in invoke("summary", empty).stdout


def load_tool():
    import importlib.util

    spec = importlib.util.spec_from_file_location("check_parity_module", TOOL)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_positions_left_unchecked_still_compare_everything_else(tmp_path):
    tool = load_tool()
    qemu = make_run(tmp_path / "qemu", "qemu", positions=(5.0, 12.0))
    native = make_run(tmp_path / "native", "native", positions=(14.0, 12.0))
    report = tool.compare(qemu, native, positions_unchecked="known overshoot")
    # The 9-flap gap is measured and reported, but does not make the runs differ.
    assert report["status"] == "match"
    assert report["positions_unchecked"] == "known overshoot"
    assert abs(report["largest_position_gap_flaps"] - 9.0) < 1e-9
    assert "positions not compared: known overshoot" in tool.markdown([report])
    # Steps, modules and flap counts are still compared.
    other = make_run(tmp_path / "fewer", "native", positions=(14.0,))
    assert tool.compare(qemu, other, positions_unchecked="known overshoot")["status"] == "differs"
    # Without the reason, the same gap differs.
    assert tool.compare(qemu, native)["status"] == "differs"
