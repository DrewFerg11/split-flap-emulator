"""Compare a QEMU-mode run with a native-mode run of the same scenario."""

from __future__ import annotations

import argparse
import json
import math
import sys
from pathlib import Path

# The two modes run the same firmware against the same drum model. What can
# differ is the controller's timing, so the comparison uses the end state of
# each drum and the shape of the run, not the count of console status lines.
DEFAULT_POSITION_TOLERANCE = 1.0
IDENTITY = ("scenario", "speed", "seed")


def _read(path: Path) -> dict:
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or data.get("schema") != 1 or isinstance(data["schema"], bool):
        raise ValueError(f"{path}: expected a schema 1 object")
    return data


def _load(run: Path, mode: str) -> dict:
    report = _read(run / "report.json")
    if report.get("mode") != mode or report.get("status") != "passed":
        raise ValueError(f"{run}: expected a passing {mode} run")
    events = _read(run / "timeline.json")["events"]
    modules = _read(run / "state.json")["modules"]
    if not isinstance(events, list) or not isinstance(modules, list) or not modules:
        raise ValueError(f"{run}: expected a timeline and at least one module state")
    return {
        "identity": {key: report[key] for key in IDENTITY},
        "actions": [event["action"] for event in events],
        "modules": {state["module"]: state for state in modules},
    }


def _distance(left: float, right: float, flaps: int) -> float:
    gap = abs(left - right) % flaps
    return min(gap, flaps - gap)


def compare(
    qemu: Path,
    native: Path,
    position_tolerance: float = DEFAULT_POSITION_TOLERANCE,
    positions_unchecked: str | None = None,
):
    """Return a parity report; `differences` is empty when the two runs agree.

    `positions_unchecked`, when given, is why the drum positions of this
    scenario are not compared; the gap is still measured and reported, and the
    steps, modules and flap counts are compared as usual.
    """
    if not math.isfinite(position_tolerance) or position_tolerance < 0:
        raise ValueError("the position tolerance must be finite and nonnegative")
    left, right = _load(qemu, "qemu"), _load(native, "native")
    if left["identity"] != right["identity"]:
        raise ValueError("scenario, speed or seed differs between the two runs")
    differences = []
    if left["actions"] != right["actions"]:
        differences.append("the two runs executed different steps")
    if left["modules"].keys() != right["modules"].keys():
        differences.append(
            f"modules differ: qemu {sorted(left['modules'])}, native {sorted(right['modules'])}"
        )
    worst = 0.0
    for number in sorted(left["modules"].keys() & right["modules"].keys()):
        one, two = left["modules"][number], right["modules"][number]
        if one["flaps"] != two["flaps"]:
            differences.append(
                f"module {number}: {one['flaps']} flaps in qemu, {two['flaps']} in native"
            )
            continue
        gap = _distance(one["position_flaps"], two["position_flaps"], one["flaps"])
        worst = max(worst, gap)
        if positions_unchecked is None and gap > position_tolerance:
            differences.append(
                f"module {number}: ends {one['position_flaps']:.2f} flaps in qemu and "
                f"{two['position_flaps']:.2f} in native "
                f"({gap:.2f} apart, limit {position_tolerance:g})"
            )
    report = {
        "schema": 1,
        "scenario": left["identity"]["scenario"],
        "status": "differs" if differences else "match",
        "position_tolerance_flaps": position_tolerance,
        "largest_position_gap_flaps": worst,
        "differences": differences,
    }
    if positions_unchecked is not None:
        report["positions_unchecked"] = positions_unchecked
    return report


def skipped(scenario: str, reason: str) -> dict:
    """A report for a scenario whose native side could not run."""
    return {"schema": 1, "scenario": scenario, "status": "skipped", "reason": reason}


def markdown(reports: list[dict]) -> str:
    lines = ["| Scenario | Parity | Detail |", "| --- | --- | --- |"]
    for report in sorted(reports, key=lambda item: item["scenario"]):
        if report["status"] == "skipped":
            detail = report["reason"]
        elif report["status"] == "match":
            detail = f"largest position gap {report['largest_position_gap_flaps']:.2f} flaps"
            if report.get("positions_unchecked"):
                detail += f" (positions not compared: {report['positions_unchecked']})"
        else:
            detail = "; ".join(report["differences"])
        lines.append(f"| {report['scenario']} | {report['status']} | {detail} |")
    return "\n".join(lines) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    one = commands.add_parser("compare", help="compare two run directories")
    one.add_argument("qemu_run", type=Path)
    one.add_argument("native_run", type=Path)
    one.add_argument("--position-tolerance", type=float, default=DEFAULT_POSITION_TOLERANCE)
    one.add_argument("--report", type=Path, help="write the JSON report here")
    table = commands.add_parser("summary", help="print a table of every report in a directory")
    table.add_argument("directory", type=Path)
    args = parser.parse_args(argv)
    try:
        if args.command == "summary":
            reports = [_read(path) for path in sorted(args.directory.glob("*.json"))]
            sys.stdout.write(markdown(reports) if reports else "No parity reports.\n")
            return 1 if any(report["status"] == "differs" for report in reports) else 0
        report = compare(args.qemu_run, args.native_run, args.position_tolerance)
        if args.report:
            args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        sys.stdout.write(markdown([report]))
        return int(report["status"] == "differs")
    except (OSError, ValueError, KeyError, TypeError, ZeroDivisionError) as exc:
        print(f"check_parity: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
