import json
import subprocess
import sys
from pathlib import Path

TOOL = Path(__file__).resolve().parents[1] / "tools" / "compare_baseline.py"


def invoke(*args):
    return subprocess.run(
        [sys.executable, TOOL, *args], capture_output=True, text=True, check=False
    )


def make_run(path, *, error=3, lead=64, duration=0.25, status="passed"):
    path.mkdir()
    (path / "report.json").write_text(
        json.dumps(
            {
                "schema": 1,
                "status": status,
                "scenario": "Example",
                "mode": "native",
                "speed": "max",
                "seed": 1,
            }
        ),
        encoding="utf-8",
    )
    (path / "timeline.json").write_text(
        json.dumps(
            {
                "schema": 1,
                "events": [
                    {
                        "step": 1,
                        "action": "wait_for",
                        "started_s": 0.25,
                        "ended_s": 0.25 + duration,
                        "status": "passed",
                    }
                ],
            }
        ),
        encoding="utf-8",
    )
    (path / "console.log").write_text(
        f"[1] at flap 5: showing 5.02, error {error:+d} counts, lead now {lead}, peak 89 mA\n",
        encoding="utf-8",
    )
    return path


def test_capture_detects_behavior_change(tmp_path):
    reference = make_run(tmp_path / "reference")
    baseline = tmp_path / "baseline.json"
    assert (
        invoke(
            "capture", reference, baseline, "--error-counts", "2", "--lead-counts", "0"
        ).returncode
        == 0
    )
    within = make_run(tmp_path / "within", error=5, duration=3)
    assert invoke("check", within, baseline).returncode == 0
    changed = make_run(tmp_path / "changed", error=-4, lead=66)
    result = invoke("check", changed, baseline)
    assert result.returncode == 1
    assert "moves[1].error_counts" in result.stdout
    assert "moves[1].lead_counts" in result.stdout


def test_timing_and_missing_move(tmp_path):
    reference = make_run(tmp_path / "reference")
    baseline = tmp_path / "baseline.json"
    result = invoke(
        "capture",
        reference,
        baseline,
        "--error-counts",
        "0",
        "--lead-counts",
        "0",
        "--step-seconds",
        "0.1",
    )
    assert result.returncode == 0
    changed = make_run(tmp_path / "changed", duration=1)
    (changed / "console.log").write_text("", encoding="utf-8")
    result = invoke("check", changed, baseline)
    assert result.returncode == 1
    assert "steps[1].step_seconds" in result.stdout
    assert "moves: expected 1, observed 0" in result.stdout


def test_failed_run_and_existing_baseline_are_rejected(tmp_path):
    baseline = tmp_path / "baseline.json"
    args = ["--error-counts", "0", "--lead-counts", "0"]
    failed = make_run(tmp_path / "failed", status="failed")
    assert invoke("capture", failed, baseline, *args).returncode == 2
    assert not baseline.exists()
    passing = make_run(tmp_path / "passing")
    baseline.write_text("keep this", encoding="utf-8")
    assert invoke("capture", passing, baseline, *args).returncode == 2
    assert baseline.read_text() == "keep this"


def test_hand_edited_tolerances_and_missing_baseline_are_rejected(tmp_path):
    reference = make_run(tmp_path / "reference")
    baseline = tmp_path / "baseline.json"
    assert (
        invoke(
            "capture", reference, baseline, "--error-counts", "2", "--lead-counts", "0"
        ).returncode
        == 0
    )
    original = json.loads(baseline.read_text(encoding="utf-8"))
    for metric, bad in (
        ("error_counts", None),
        ("lead_counts", True),
        ("error_counts", False),
        ("lead_counts", -1),
        ("step_seconds", True),
    ):
        edited = json.loads(json.dumps(original))
        edited["tolerances"][metric] = bad
        baseline.write_text(json.dumps(edited), encoding="utf-8")
        result = invoke("check", reference, baseline)
        assert result.returncode == 2, (metric, bad)
        assert "tolerances" in result.stderr
    result = invoke("check", reference, tmp_path / "missing.json")
    assert result.returncode == 2
    assert "missing.json" in result.stderr


def add_calibration(run, cpr=10856, offset=10862):
    with (run / "console.log").open("a", encoding="utf-8") as log:
        log.write(f"[1] cpr {cpr} counts/rev (was 10856; revs agree within 0 counts)\n")
        log.write(
            f"[1] was reading flap 13.03; foff 8142 -> {offset}, so this is now flap 0 (saved)\n"
        )


def test_calibration_results_are_pinned_exactly(tmp_path):
    run = make_run(tmp_path / "run")
    add_calibration(run)
    baseline = tmp_path / "baseline.json"
    result = invoke("capture", run, baseline, "--error-counts", "0", "--lead-counts", "0")
    assert result.returncode == 0, result.stderr
    data = json.loads(baseline.read_text(encoding="utf-8"))
    assert data["calibrations"] == [
        {"module": 1, "kind": "counts_per_revolution", "value": 10856},
        {"module": 1, "kind": "flap_offset", "value": 10862},
    ]
    assert invoke("check", run, baseline).returncode == 0

    for name, options in (("cpr", {"cpr": 10855}), ("offset", {"offset": 10863})):
        other = make_run(tmp_path / name)
        add_calibration(other, **options)
        result = invoke("check", other, baseline)
        assert result.returncode == 1, name
        assert "calibrations[" in result.stdout


def test_a_baseline_without_calibrations_reports_a_run_that_has_them(tmp_path):
    run = make_run(tmp_path / "run")
    baseline = tmp_path / "baseline.json"
    assert (
        invoke("capture", run, baseline, "--error-counts", "0", "--lead-counts", "0").returncode
        == 0
    )
    data = json.loads(baseline.read_text(encoding="utf-8"))
    del data["calibrations"]
    baseline.write_text(json.dumps(data), encoding="utf-8")
    assert invoke("check", run, baseline).returncode == 0
    calibrated = make_run(tmp_path / "calibrated")
    add_calibration(calibrated)
    result = invoke("check", calibrated, baseline)
    assert result.returncode == 1
    assert "calibrations: expected 0, observed 2" in result.stdout
