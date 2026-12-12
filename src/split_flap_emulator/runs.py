"""Run one scenario and write its state, timeline and report artifacts."""

from __future__ import annotations

import json
from pathlib import Path
from tempfile import TemporaryDirectory

from split_flap_emulator import buildinfo, scenario, viewer
from split_flap_emulator.hardware import load as load_wall
from split_flap_emulator.panel import Panel
from split_flap_emulator.qemu_console import launch_native, launch_scenario, native_programs


def _write_json(directory: Path, name: str, value: dict) -> None:
    (directory / name).write_text(
        json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8"
    )


def _module_count(hardware: Path) -> int:
    data = json.loads(hardware.read_text(encoding="utf-8"))
    if (
        not isinstance(data, dict)
        or type(data.get("schema")) is not int
        or data["schema"] != 1
        or not isinstance(data.get("modules"), list)
        or not data["modules"]
    ):
        raise ValueError(f"{hardware}: expected a versioned hardware JSON file with modules")
    return len(data["modules"])


def _observer(transport, module_count: int, timeout_s: float, panel: Panel | None):
    """Sample every drum after each step, then hand the step to the panel.

    A module that has not reported yet (no flaps) leaves its sample out, and a
    transport that cannot be read leaves the whole sample out, with the reason
    added to the step's console lines so a run that stopped sampling says why.
    The run itself is never failed by its own instrumentation. A step that did
    not pass is not sampled: its failure is reported at once instead of after
    one wait per module on a transport that may already be stalled.
    """

    def observe(event: dict) -> None:
        drums = []
        if event.get("status") == "passed":
            try:
                for module in range(1, module_count + 1):
                    seen = transport.observe(min(timeout_s, 5.0), module)
                    if seen.flaps:
                        drums.append(
                            {
                                "module": module,
                                "flaps": seen.flaps,
                                "position_flaps": seen.microflaps / 1_000_000,
                            }
                        )
            except (scenario.BackendError, scenario.ScenarioFailure, OSError) as exc:
                drums = []
                event.setdefault("console", []).append(f"[sfemu] drum sampling failed: {exc}")
        if drums:
            event["drums"] = drums
        if panel is not None:
            panel.publish(event)

    return observe


def run_case(
    source: Path,
    hardware: Path,
    output: Path,
    identity: Path,
    *,
    mode: str,
    speed: str,
    seed: int | None,
    panel: Panel | None = None,
) -> tuple[int, str | None]:
    """Use a private runtime directory and save artifacts on assertion failure."""
    if mode == "native":
        native_programs()
    case = scenario.load(source)
    wall = load_wall(hardware) if hardware.suffix.lower() in {".yaml", ".yml"} else None
    module_count = len(wall.core["modules"]) if wall else _module_count(hardware)
    if seed is None:
        seed = wall.seed if wall else 1
    provenance = buildinfo.load(identity)
    output.mkdir(parents=True, exist_ok=False)
    _write_json(output, "build-info.json", provenance)

    report = {
        "schema": 1,
        "scenario": case.name,
        "mode": mode,
        "speed": speed,
        "seed": seed,
        "status": "passed",
        "error": None,
    }
    state = {"schema": 1, "time_ns": None, "modules": []}
    events = []
    status = 0
    transport = None
    try:
        with TemporaryDirectory(prefix="sfemu-run-") as directory:
            scratch = Path(directory)
            if wall:
                _write_json(scratch, "hardware.json", wall.core)
                hardware = scratch / "hardware.json"
            launch = launch_native if mode == "native" else launch_scenario
            with launch(
                hardware.resolve(),
                scratch / ("settings" if mode == "native" else "flash.bin"),
                seed,
                realtime=speed == "realtime",
            ) as transport:
                executor = scenario.Executor(
                    transport, observer=_observer(transport, module_count, case.timeout_s, panel)
                )
                events = executor.events
                executor.run(case)
                for module in range(1, module_count + 1):
                    observed = transport.observe(case.timeout_s, module)
                    if not observed.flaps:
                        raise scenario.BackendError(f"no physical state for module {module}")
                    state["modules"].append(
                        {
                            "module": module,
                            "time_ns": observed.time_ns,
                            "flaps": observed.flaps,
                            "position_flaps": observed.microflaps / 1_000_000,
                            "generation": observed.generation,
                        }
                    )
                    state["time_ns"] = observed.time_ns
    except scenario.ScenarioFailure as exc:
        status, report["status"], report["error"] = 1, "failed", str(exc)
    except (scenario.BackendError, OSError) as exc:
        status, report["status"], report["error"] = 2, "error", str(exc)

    _write_json(output, "state.json", state)
    _write_json(output, "timeline.json", {"schema": 1, "events": events})
    _write_json(output, "report.json", report)
    if panel is not None:
        panel.finish(report, state)
    lines = transport.console.output if transport is not None else []
    (output / "console.log").write_text("".join(f"{line}\n" for line in lines), encoding="utf-8")
    summary = [
        "# Scenario run",
        "",
        f"Scenario **{case.name}**",
        "",
        f"Result **{report['status']}** with {mode} mode, {speed} speed and seed {seed}.",
    ]
    if report["error"]:
        summary.extend(
            ["", "## Failure details", "", *[f"    {s}" for s in report["error"].splitlines()]]
        )
    (output / "report.md").write_text("\n".join(summary) + "\n", encoding="utf-8")
    viewer.write_replay(output)
    return status, report["error"]
