#!/usr/bin/env python3
"""Run the native scenarios again and again with different seeds (plan P10.2).

The checked-in baselines pin the default seed, so they cannot find a failure
that only some seeds reach. This runs each soak scenario once per seed and
checks only what the scenario itself asserts, not a baseline: a different seed
changes the modules' simulated tolerances and timing on purpose.

The seeds are ``--first-seed``, ``--first-seed + 1`` and so on. The nightly
workflow derives ``--first-seed`` from its run number, so a failure names the
seed and can be repeated with the command the table prints.

The native wall and module programs come from ``SFEMU_NATIVE_WALL`` and
``SFEMU_MODULE``, as for ``sfemu run --mode native``.

Usage: soak.py --build-info FILE --seeds N --first-seed S [--out DIR]
           [--scenario NAME ...]

Exit codes: 0 when every run passed, 1 when a scenario failed for some seed,
2 when a run could not be made at all.
"""

from __future__ import annotations

import argparse
import shutil
import sys
from collections.abc import Callable
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]

# Scenario and the wall it runs on. The slow 21 by 3 table is left to the
# baseline check, which runs it nightly; repeating it for every seed would take hours.
SOAK = (
    ("three-modules", "three-modules"),
    ("mixed-wall-enumeration", "mixed-sizes"),
    ("stall-and-recover", "three-modules"),
    ("bus-timeouts-and-recovery", "three-modules"),
    ("py32-encoder-wrap", "three-modules"),
    ("power-loss-and-recovery", "three-modules"),
    ("self-test", "self-test"),
)


def run_scenario(scenario: Path, hardware: Path, out: Path, build_info: Path, seed: int) -> int:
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
            "--seed",
            str(seed),
            "--out",
            str(out),
            "--build-info",
            str(build_info),
        ]
    )


def soak(
    *,
    seeds: range,
    out: Path,
    build_info: Path,
    only: list[str] | None = None,
    run: Callable[[Path, Path, Path, Path, int], int] = run_scenario,
    root: Path = REPO_ROOT,
) -> list[dict]:
    """One result per scenario and seed: passed, failed, or error."""
    results = []
    for name, wall in SOAK:
        if only and name not in only:
            continue
        for seed in seeds:
            scenario = root / "scenarios" / f"{name}.yaml"
            hardware = root / "hardware" / f"{wall}.yaml"
            status = run(scenario, hardware, out / f"{name}-seed{seed}", build_info, seed)
            # The command line maps a scenario that ran and failed to 1 and one
            # that could not be run to 2.
            verdict = {0: "passed", 1: "failed"}.get(status, "error")
            results.append({"scenario": name, "seed": seed, "status": verdict})
    return results


def markdown(results: list[dict]) -> str:
    names = list(dict.fromkeys(r["scenario"] for r in results))
    lines = ["| Scenario | Runs | Passed | Failed | Errors |", "| --- | --- | --- | --- | --- |"]
    for name in names:
        rows = [r for r in results if r["scenario"] == name]
        count = {s: sum(r["status"] == s for r in rows) for s in ("passed", "failed", "error")}
        lines.append(
            f"| {name} | {len(rows)} | {count['passed']} | {count['failed']} | {count['error']} |"
        )
    bad = [r for r in results if r["status"] != "passed"]
    if bad:
        lines += ["", "Runs to repeat (inside the development container):", ""]
        for r in bad:
            wall = dict(SOAK)[r["scenario"]]
            lines.append(
                f"- `{r['scenario']}` seed {r['seed']} ({r['status']}): "
                f"`sfemu run scenarios/{r['scenario']}.yaml --hardware hardware/{wall}.yaml "
                f"--mode native --seed {r['seed']} --out runs/repeat "
                "--build-info build/identity.json`"
            )
    return "\n".join(lines) + "\n"


def exit_status(results: list[dict]) -> int:
    if any(r["status"] == "error" for r in results):
        return 2
    return 1 if any(r["status"] == "failed" for r in results) else 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--build-info", type=Path, required=True)
    parser.add_argument("--out", type=Path, default=REPO_ROOT / "build" / "soak-runs")
    parser.add_argument("--seeds", type=int, required=True, help="how many seeds per scenario")
    parser.add_argument("--first-seed", type=int, required=True)
    parser.add_argument("--scenario", nargs="+", metavar="NAME", help="soak only these scenarios")
    args = parser.parse_args(argv)
    if args.seeds < 1 or not 0 <= args.first_seed <= 0xFFFFFFFF - args.seeds:
        print("soak: need --seeds >= 1 and a 32-bit seed range", file=sys.stderr)
        return 2
    known = {name for name, _ in SOAK}
    if args.scenario and not set(args.scenario) <= known:
        print(f"soak: unknown scenario; choose from {sorted(known)}", file=sys.stderr)
        return 2
    results = soak(
        seeds=range(args.first_seed, args.first_seed + args.seeds),
        out=args.out,
        build_info=args.build_info,
        only=args.scenario,
    )
    sys.stdout.write(markdown(results))
    return exit_status(results)


if __name__ == "__main__":
    sys.exit(main())
