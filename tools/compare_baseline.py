"""Capture a scenario run as a baseline or compare a later run against it."""

from __future__ import annotations

import argparse
import json
import math
import re
import sys
from pathlib import Path

MOVE = re.compile(
    r"^\[(?P<module>\d+)\] (?:at flap (?P<flap>\d+): showing -?\d+\.\d+,|move done:)"
    r" error (?P<error>[+-]\d+) counts, lead now (?P<lead>-?\d+), peak \d+ mA$"
)
# What a calibration measures and keeps, compared exactly: the counts per
# revolution `cal` measured, and the flap offset `here` saved.
CPR = re.compile(r"^\[(?P<module>\d+)\] cpr (?P<value>\d+) counts/rev \(was ")
FOFF = re.compile(
    r"^\[(?P<module>\d+)\] was reading flap -?\d+\.\d+; foff -?\d+ -> (?P<value>-?\d+), "
    r"so this is now flap \d+ \(saved\)$"
)
IDENTITY = ("scenario", "mode", "speed", "seed")
METRICS = ("error_counts", "lead_counts", "step_seconds")


def read_object(path: Path) -> dict:
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or type(data.get("schema")) is not int or data["schema"] != 1:
        raise ValueError(f"{path}: expected a schema 1 object")
    return data


def measure(run: Path) -> dict:
    report = read_object(run / "report.json")
    if report.get("status") != "passed":
        raise ValueError(f"{run}: only passing scenario runs can be compared or captured")
    identity = {key: report[key] for key in IDENTITY}
    timeline = read_object(run / "timeline.json")["events"]
    if not isinstance(timeline, list) or not timeline:
        raise ValueError(f"{run}: expected a nonempty step timeline")
    steps = []
    for index, event in enumerate(timeline, 1):
        if event["step"] != index or event["status"] != "passed":
            raise ValueError(f"{run}: invalid timeline at step {index}")
        elapsed = event["ended_s"] - event["started_s"]
        if not math.isfinite(elapsed) or elapsed < 0:
            raise ValueError(f"{run}: invalid duration at step {index}")
        steps.append({"action": event["action"], "step_seconds": elapsed})
    moves = []
    calibrations = []
    for line in (run / "console.log").read_text(encoding="utf-8").splitlines():
        for kind, pattern in (("counts_per_revolution", CPR), ("flap_offset", FOFF)):
            if found := pattern.match(line.strip()):
                calibrations.append(
                    {"module": int(found["module"]), "kind": kind, "value": int(found["value"])}
                )
        if match := MOVE.fullmatch(line.strip()):
            moves.append(
                {
                    "module": int(match["module"]),
                    "flap": int(match["flap"]) if match["flap"] is not None else None,
                    "error_counts": int(match["error"]),
                    "lead_counts": int(match["lead"]),
                }
            )
    return {
        "schema": 1,
        "identity": identity,
        "steps": steps,
        "moves": moves,
        "calibrations": calibrations,
    }


def compare(baseline: dict, actual: dict) -> list[str]:
    tolerance = baseline["tolerances"]
    if (
        not isinstance(tolerance, dict)
        or set(tolerance) != set(METRICS)
        or any(
            not (key == "step_seconds" and value is None)
            and (type(value) not in (int, float) or not math.isfinite(value) or value < 0)
            for key, value in tolerance.items()
        )
    ):
        raise ValueError("baseline requires finite, nonnegative tolerances")
    if baseline["identity"] != actual["identity"]:
        raise ValueError("scenario, backend, speed or seed differs from the baseline")

    differences = []
    collections = (
        ("steps", ("action",)),
        ("moves", ("module", "flap")),
        ("calibrations", ("module", "kind", "value")),
    )
    for collection, keys in collections:
        # A baseline from before calibrations were recorded has none; a run that
        # prints one then differs, so the baseline is re-captured, not skipped.
        expected = (
            baseline.get(collection, []) if collection == "calibrations" else baseline[collection]
        )
        observed = actual[collection]
        if not isinstance(expected, list):
            raise ValueError(f"baseline {collection} must be an array")
        if len(expected) != len(observed):
            differences.append(f"{collection}: expected {len(expected)}, observed {len(observed)}")
        for index, (old, new) in enumerate(zip(expected, observed, strict=False), 1):
            subject = f"{collection}[{index}]"
            if any(old[key] != new[key] for key in keys):
                differences.append(
                    f"{subject}: expected {tuple(old[k] for k in keys)!r}, "
                    f"observed {tuple(new[k] for k in keys)!r}"
                )
                continue
            for metric in sorted(new.keys() - set(keys)):
                limit, expected_value, actual_value = tolerance[metric], old[metric], new[metric]
                if type(expected_value) not in (int, float) or not math.isfinite(expected_value):
                    raise ValueError(f"{subject}.{metric}: invalid baseline value")
                if limit is not None and abs(actual_value - expected_value) > limit:
                    differences.append(
                        f"{subject}.{metric}: expected {expected_value:g} ± {limit:g}, "
                        f"observed {actual_value:g}"
                    )
    return differences


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    capture = commands.add_parser("capture", help="write a proposed baseline to a new file")
    capture.add_argument("run", type=Path)
    capture.add_argument("baseline", type=Path)
    capture.add_argument("--error-counts", required=True, type=int)
    capture.add_argument("--lead-counts", required=True, type=int)
    capture.add_argument("--step-seconds", type=float)
    check = commands.add_parser("check", help="compare a passing run against a baseline")
    check.add_argument("run", type=Path)
    check.add_argument("baseline", type=Path)
    args = parser.parse_args(argv)
    try:
        actual = measure(args.run)
        if args.command == "capture":
            actual["tolerances"] = {metric: getattr(args, metric) for metric in METRICS}
            compare(actual, actual)
            with args.baseline.open("x", encoding="utf-8") as output:
                json.dump(actual, output, indent=2, allow_nan=False)
                output.write("\n")
            return 0
        differences = compare(read_object(args.baseline), actual)
        for difference in differences:
            print(difference)
        return int(bool(differences))
    except (OSError, ValueError, KeyError, TypeError, OverflowError) as exc:
        print(f"compare_baseline: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
