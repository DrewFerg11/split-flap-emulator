"""Split-flap emulator command-line interface."""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path

from split_flap_emulator import buildinfo, runs, scenario, viewer
from split_flap_emulator.panel import Panel

PACKAGE = "split_flap_emulator"
FALLBACK_VERSION = buildinfo.FALLBACK_VERSION


def version() -> str:
    """Return the installed package version derived from git tags."""
    return buildinfo.version()


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="sfemu",
        description="Run the split-flap emulator.",
    )
    parser.add_argument(
        "--version",
        action="version",
        version=f"sfemu {version()}",
        help="show the version and exit",
    )
    subcommands = parser.add_subparsers(dest="command", metavar="COMMAND")

    build_info = subcommands.add_parser(
        "build-info",
        help="print or validate a build identity file",
    )
    build_info_sub = build_info.add_subparsers(dest="build_info_command", required=True)

    show = build_info_sub.add_parser("show", help="print the identity JSON")
    show.add_argument(
        "path",
        nargs="?",
        type=Path,
        default=buildinfo.DEFAULT_BUILD_INFO_PATH,
        metavar="PATH",
        help=f"identity file (default: {buildinfo.DEFAULT_BUILD_INFO_PATH})",
    )

    validate = build_info_sub.add_parser(
        "validate",
        help="compare an identity file with a freshly derived one",
    )
    validate.add_argument(
        "path",
        nargs="?",
        type=Path,
        default=buildinfo.DEFAULT_BUILD_INFO_PATH,
        metavar="PATH",
        help=f"identity file (default: {buildinfo.DEFAULT_BUILD_INFO_PATH})",
    )
    validate.add_argument(
        "--repo-root",
        type=Path,
        default=None,
        metavar="PATH",
        help="repository root holding tools/ and the digest source trees",
    )
    validate.add_argument(
        "--pin",
        type=Path,
        default=None,
        metavar="PATH",
        help="pin file for the derivation (default: <repo-root>/firmware.json)",
    )
    source = validate.add_mutually_exclusive_group()
    source.add_argument(
        "--cache-dir",
        type=Path,
        default=None,
        metavar="PATH",
        help="derive identity from this fetch cache (offline when warm)",
    )
    source.add_argument(
        "--local",
        type=Path,
        metavar="PATH",
        help="derive identity from this local firmware checkout",
    )
    validate.add_argument(
        "--define",
        action="append",
        default=[],
        metavar="NAME=VALUE",
        help="also check the recorded build defines equal these (repeatable); "
        "defines are not checked unless given, as the environment cannot re-derive them",
    )
    validate.add_argument(
        "--compiler",
        default=None,
        metavar="STRING",
        help="also check the recorded compiler string equals this; not checked unless given",
    )

    check = subcommands.add_parser("validate", help="validate a scenario YAML file")
    check.add_argument("scenario", type=Path)
    listing = subcommands.add_parser("list", help="list scenarios in a directory")
    listing.add_argument("directory", type=Path, nargs="?", default=Path("scenarios"))

    run = subcommands.add_parser("run", help="run a scenario and save its artifacts")
    run.add_argument("scenario", type=Path)
    run.add_argument("--hardware", type=Path, required=True, help="hardware YAML or core JSON")
    run.add_argument("--mode", choices=("native", "qemu"), default="qemu")
    run.add_argument("--speed", choices=("max", "realtime"), default="max")
    run.add_argument("--seed", type=int, help="override the hardware seed (default 1)")
    run.add_argument("--out", type=Path, required=True, help="new output directory")
    run.add_argument(
        "--panel",
        nargs="?",
        const=0,
        type=int,
        metavar="PORT",
        help="serve the live panel on 127.0.0.1 (a free port unless one is given) and wait "
        "for a browser to connect before the scenario starts",
    )
    run.add_argument(
        "--build-info",
        type=Path,
        default=buildinfo.DEFAULT_BUILD_INFO_PATH,
        help="identity file for the emulator and firmware build",
    )
    replay = subcommands.add_parser("replay", help="write the replay page for a finished run")
    replay.add_argument("run", type=Path, help="a run directory")
    replay.add_argument("--out", type=Path, help="page to write (default: RUN/replay.html)")
    return parser


def _derive_identity(args: argparse.Namespace) -> dict:
    """Derive an identity from the repository trees and a fresh fetch result."""
    repo_root = (args.repo_root or Path.cwd()).resolve()
    fetch_script = repo_root / "tools" / "fetch_firmware.py"
    if not fetch_script.exists():
        raise buildinfo.DerivationError(
            f"no fetch script under {repo_root / 'tools'}; pass --repo-root at "
            "the repository root so the identity can be re-derived"
        )

    pin = args.pin or repo_root / "firmware.json"
    if args.local is not None:
        fetch_args = ["--local", str(args.local), "--pin", str(pin)]
    else:
        cache_dir = args.cache_dir or repo_root / "cache" / "firmware"
        fetch_args = ["--pin", str(pin), "--cache-dir", str(cache_dir)]

    proc = subprocess.run(
        [sys.executable, str(fetch_script), *fetch_args],
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        raise buildinfo.DerivationError(f"deriving identity failed:\n{proc.stderr.strip()}")

    try:
        firmware = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        raise buildinfo.DerivationError(f"fetch script output is not valid JSON: {exc}") from exc
    if not isinstance(firmware, dict):
        raise buildinfo.DerivationError("fetch script output is not a JSON object")
    try:
        buildinfo.validate_firmware(firmware)
    except buildinfo.BuildInfoError as exc:
        raise buildinfo.DerivationError(f"fetch script reported an invalid record: {exc}") from exc

    # Defines and compiler come from the build invocation, so they are part of
    # the derived identity only when the caller supplies them.
    build: dict = {}
    if args.define:
        build["defines"] = buildinfo.canonical_defines(args.define)
    if args.compiler is not None:
        build["compiler"] = args.compiler.strip()

    return {
        "schema": buildinfo.SCHEMA_VERSION,
        "emulator": {"name": PACKAGE, "version": version()},
        "firmware": firmware,
        "build": build,
        "digests": {
            "shims": buildinfo.digest_tree(repo_root / "shims"),
            "core": buildinfo.digest_tree(repo_root / "core"),
        },
    }


def _build_info_show(path: Path) -> int:
    """Print the identity file, after a structural check."""
    info = buildinfo.load(path)
    print(json.dumps(info, indent=2))
    return 0


def _build_info_validate(args: argparse.Namespace) -> int:
    """Validate structure, then compare against a freshly derived identity.

    Derivation failures propagate as ``DerivationError`` for the caller to
    report with its own exit status.
    """
    recorded = buildinfo.load(args.path)
    actual = _derive_identity(args)

    # Say so for every build input that was not compared, so silence never
    # reads as a pass.
    for key, flag in (("defines", "--define"), ("compiler", "--compiler")):
        if key not in actual["build"]:
            print(f"sfemu build-info: note: build.{key} not checked (pass {flag})", file=sys.stderr)

    differences = buildinfo.diff(actual, recorded)
    if differences:
        print("sfemu build-info: identity mismatch:", file=sys.stderr)
        for difference in differences:
            print(f"  {difference}", file=sys.stderr)
        return 1

    print("sfemu build-info: identity matches the derived build")
    return 0


PANEL_WAIT_S = 120.0


def _open_panel(args: argparse.Namespace) -> Panel | None:
    """Start the live panel for a run, if asked, and give a browser time to join."""
    if args.panel is None:
        return None
    if not 0 <= args.panel <= 65535:
        raise ValueError("--panel must be a port from 0 to 65535")
    panel = Panel(scenario.load(args.scenario).name, args.panel)
    panel.start()
    print(
        f"sfemu run: live panel at {panel.url} (waiting up to {PANEL_WAIT_S:g}s)", file=sys.stderr
    )
    if not panel.wait_for_client(PANEL_WAIT_S):
        print("sfemu run: no browser connected; running without one", file=sys.stderr)
    return panel


def main(argv: list[str] | None = None) -> int:
    """Entry point for the ``sfemu`` console script.

    ``--version`` exits through ``argparse`` with status 0 after printing the
    version; the ``build-info`` subcommands return their own statuses (0 on
    success, 2 on an unusable identity file, 1 on a mismatch, 3 when the
    identity cannot be re-derived, 64 on a command-line usage error so a bad
    invocation is distinguishable from a bad identity file).
    """
    parser = build_parser()
    try:
        args = parser.parse_args(argv)
    except SystemExit as exc:
        # argparse reports usage errors with status 2, which this tool uses
        # for an unusable identity file; remap it (EX_USAGE) and let --help
        # and --version pass through with their own 0.
        if exc.code == 2:
            return 64
        raise

    if args.command == "build-info":
        try:
            if args.build_info_command == "show":
                return _build_info_show(args.path)
            return _build_info_validate(args)
        except buildinfo.DerivationError as exc:
            print(f"sfemu build-info: cannot derive identity: {exc}", file=sys.stderr)
            return 3
        except buildinfo.BuildInfoError as exc:
            print(f"sfemu build-info: {exc}", file=sys.stderr)
            return 2
        except OSError as exc:
            print(f"sfemu build-info: {exc}", file=sys.stderr)
            return 2

    try:
        if args.command == "validate":
            print(scenario.load(args.scenario).name)
        elif args.command == "list":
            for path in sorted(args.directory.iterdir()):
                if path.is_file() and path.suffix in (".yaml", ".yml"):
                    print(f"{path}\t{scenario.load(path).name}")
        elif args.command == "replay":
            print(viewer.write_replay(args.run, args.out))
        elif args.command == "run":
            if args.seed is not None and not 0 <= args.seed <= 0xFFFFFFFF:
                raise ValueError("--seed must be an unsigned 32-bit integer")
            panel = _open_panel(args)
            try:
                status, error = runs.run_case(
                    args.scenario,
                    args.hardware,
                    args.out,
                    args.build_info,
                    mode=args.mode,
                    speed=args.speed,
                    seed=args.seed,
                    panel=panel,
                )
            finally:
                if panel is not None:
                    panel.close()
            if error:
                print(f"sfemu run: {error}", file=sys.stderr)
            return status
    except (ValueError, OSError, buildinfo.BuildInfoError, scenario.BackendError) as exc:
        print(f"sfemu {args.command}: {exc}", file=sys.stderr)
        return 2

    return 0


if __name__ == "__main__":  # pragma: no cover - direct execution
    sys.exit(main())
