#!/usr/bin/env python3
"""Run the checked-in native scenarios and compare each run with its reviewed baseline.

``scenarios/baselines/index.json`` lists the scenarios that have a baseline, the
wall description each runs on, and whether it is slow. Each one is run in native
mode (the same backend, speed and seed its baseline was captured with), and the
run is checked with ``tools/compare_baseline.py``. The result is a table; CI
puts it in the job summary.

Slow scenarios (the 21 by 3 table takes minutes) are skipped unless
``--include-slow`` is given or the scenario is named with ``--only``.

``--reuse`` compares the runs already in ``--out`` with their baselines and runs
nothing, so a drift can be looked at again without paying for the build and the
run.

The native wall and module programs come from ``SFEMU_NATIVE_WALL`` and
``SFEMU_MODULE``, as for ``sfemu run --mode native``.

Usage: check_baselines.py --build-info FILE [--out DIR] [--include-slow]
           [--only NAME ...] [--reuse] [--index FILE]

Exit codes: 0 when every checked scenario matches its baseline, 1 when one has
drifted, 2 when a scenario could not be run or compared.
"""

from __future__ import annotations

import argparse
import contextlib
import io
import json
import shutil
import sys
from collections.abc import Callable
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import compare_baseline  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parents[1]
INDEX = REPO_ROOT / "scenarios" / "baselines" / "index.json"


def load_index(path: Path) -> list[dict]:
    try:
        entries = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise ValueError(f"{path}: cannot read the baseline index: {error}") from error
    if not isinstance(entries, list) or not entries:
        raise ValueError(f"{path}: expected a nonempty list")
    seen: set[str] = set()
    for entry in entries:
        if (
            not isinstance(entry, dict)
            or set(entry) != {"scenario", "hardware", "slow"}
            or not all(
                isinstance(entry[key], str) and entry[key] for key in ("scenario", "hardware")
            )
            or not isinstance(entry["slow"], bool)
            or entry["scenario"] in seen
        ):
            raise ValueError(f"{path}: bad or duplicate entry {entry!r}")
        seen.add(entry["scenario"])
    return entries


def paths(entry: dict, root: Path = REPO_ROOT) -> tuple[Path, Path, Path]:
    """The scenario, the wall description and the baseline of an index entry."""
    return (
        root / "scenarios" / f"{entry['scenario']}.yaml",
        root / "hardware" / f"{entry['hardware']}.yaml",
        root / "scenarios" / "baselines" / f"{entry['scenario']}.json",
    )


def run_scenario(scenario: Path, hardware: Path, out: Path, build_info: Path) -> int:
    from split_flap_emulator import cli

    if out.exists():
        shutil.rmtree(out)
    return cli.main(
        [
            "run",
            str(scenario),
            "--hardware",
            str(hardware),
            "--mode",
            "native",
            "--out",
            str(out),
            "--build-info",
            str(build_info),
        ]
    )


def check_run(run: Path, baseline: Path) -> tuple[int, str]:
    """Compare a run with its baseline; return the tool's status and what it printed."""
    captured, errors = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(captured), contextlib.redirect_stderr(errors):
        status = compare_baseline.main(["check", str(run), str(baseline)])
    return status, (captured.getvalue() + errors.getvalue()).strip()


def check_all(
    entries: list[dict],
    *,
    out: Path,
    build_info: Path,
    include_slow: bool,
    only: list[str] | None,
    reuse: bool = False,
    run: Callable[[Path, Path, Path, Path], int] = run_scenario,
    check: Callable[[Path, Path], tuple[int, str]] = check_run,
    root: Path = REPO_ROOT,
) -> list[dict]:
    results = []
    # Naming scenarios with --only selects just those, in index order.
    for entry in [e for e in entries if not only or e["scenario"] in only]:
        name = entry["scenario"]
        if entry["slow"] and not include_slow and not only:
            results.append({"scenario": name, "status": "skipped", "detail": "slow"})
            continue
        scenario, hardware, baseline = paths(entry, root)
        run_dir = out / name
        if reuse:
            if not (run_dir / "report.json").is_file():
                results.append(
                    {"scenario": name, "status": "error", "detail": f"no run in {run_dir}"}
                )
                continue
            status = 0
        else:
            status = run(scenario, hardware, run_dir, build_info)
        if status != 0:
            results.append(
                {"scenario": name, "status": "error", "detail": f"the run exited with {status}"}
            )
            continue
        status, text = check(run_dir, baseline)
        label = {0: "match", 1: "drift"}.get(status, "error")
        results.append({"scenario": name, "status": label, "detail": " ".join(text.split("\n"))})
    return results


def markdown(results: list[dict]) -> str:
    lines = ["| Scenario | Baseline | Detail |", "| --- | --- | --- |"]
    for result in results:
        lines.append(f"| {result['scenario']} | {result['status']} | {result['detail']} |")
    return "\n".join(lines) + "\n"


def exit_status(results: list[dict]) -> int:
    statuses = {result["status"] for result in results}
    if "error" in statuses:
        return 2
    return 1 if "drift" in statuses else 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--build-info", type=Path, required=True)
    parser.add_argument("--out", type=Path, default=REPO_ROOT / "build" / "baseline-runs")
    parser.add_argument("--index", type=Path, default=INDEX)
    parser.add_argument("--include-slow", action="store_true")
    parser.add_argument(
        "--reuse", action="store_true", help="check the runs already in --out; run nothing"
    )
    parser.add_argument("--only", nargs="+", metavar="NAME", help="check only these scenarios")
    args = parser.parse_args(argv)
    try:
        entries = load_index(args.index)
        names = {entry["scenario"] for entry in entries}
        unknown = sorted(set(args.only or []) - names)
        if unknown:
            raise ValueError(f"no baseline for {', '.join(unknown)}")
        results = check_all(
            entries,
            out=args.out,
            build_info=args.build_info,
            include_slow=args.include_slow,
            only=args.only,
            reuse=args.reuse,
        )
    except ValueError as error:
        print(f"check_baselines: {error}", file=sys.stderr)
        return 2
    sys.stdout.write(markdown(results))
    return exit_status(results)


if __name__ == "__main__":
    sys.exit(main())
