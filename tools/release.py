#!/usr/bin/env python3
"""Helpers for the release workflows: check a tag, check the firmware pin, write notes.

  release.py tag TAG [--github-output]
      Check that TAG is a release tag (``vX.Y.Z`` or ``vX.Y.Z-rc.N``) whose commit
      is on ``main``, and print what the workflows need: version, whether it is a
      pre-release, and the commit.
  release.py pin
      Check that firmware.json is pinned to the released controller that
      qemu/controller-release.json names, by tag and by commit.
  release.py approvers --owner OWNER --file APPROVALS.json [--environment release]
      Check the run's approval history (the API's list of approvals): at least one
      approval of the environment, and every one by OWNER. The environment's
      required reviewers already decide who may approve; this fails the gate if
      that setting ever lets anyone else through.
  release.py summary --evidence DIR --tag TAG --sha SHA
      Write DIR/summary.md and DIR/summary.json from the gate's step results
      (DIR/steps.tsv).
  release.py notes --version V --tag TAG --sha SHA --image REF --digest D --gate-run URL --out FILE
      Write the text of the GitHub release.

A version with major number 0, or with ``-rc.N``, is a pre-release.

Exit codes: 0 on success, 2 when a check fails or an argument is unusable.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from fetch_controller_release import ReleaseError, load_manifest  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parents[1]
TAG = re.compile(r"v(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)(?:-rc\.([1-9]\d*))?")


def parse_tag(tag: str) -> dict:
    """The version, pre-release flag and kind of a release tag."""
    match = TAG.fullmatch(tag)
    if match is None:
        raise ReleaseError(
            f"{tag!r} is not a release tag: expected vMAJOR.MINOR.PATCH or vMAJOR.MINOR.PATCH-rc.N"
        )
    major, _, _, candidate = match.groups()
    return {
        "tag": tag,
        "version": tag[1:],
        "prerelease": candidate is not None or int(major) == 0,
        "candidate": candidate is not None,
    }


def git(*args: str, cwd: Path) -> str:
    result = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True)
    if result.returncode != 0:
        raise ReleaseError(f"git {' '.join(args)} failed: {result.stderr.strip()}")
    return result.stdout.strip()


def check_tag(tag: str, *, repo: Path, main_ref: str = "origin/main") -> dict:
    """Validate ``tag`` and that its commit is reachable from ``main_ref``."""
    info = parse_tag(tag)
    sha = git("rev-parse", "--verify", f"refs/tags/{tag}^{{commit}}", cwd=repo)
    ancestor = subprocess.run(
        ["git", "merge-base", "--is-ancestor", sha, main_ref], cwd=repo, capture_output=True
    )
    if ancestor.returncode != 0:
        raise ReleaseError(f"the commit {sha} of {tag} is not on {main_ref}; release from main")
    return {**info, "sha": sha}


def check_pin(manifest_path: Path, pin_path: Path) -> dict:
    """firmware.json must pin the released controller the manifest names."""
    manifest = load_manifest(manifest_path)
    try:
        pin = json.loads(pin_path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise ReleaseError(f"{pin_path}: cannot read the firmware pin: {error}") from error
    if pin.get("ref") != manifest["tag"]:
        raise ReleaseError(
            f"{pin_path.name} pins ref {pin.get('ref')!r}, not the released controller "
            f"{manifest['tag']!r}; a release must pin released firmware"
        )
    if pin.get("commit") != manifest["commit"]:
        raise ReleaseError(
            f"{pin_path.name} pins {pin.get('commit')} "
            f"but {manifest['tag']} is {manifest['commit']}"
        )
    return {"firmware_tag": manifest["tag"], "firmware_commit": manifest["commit"]}


def check_approvers(approvals: object, *, owner: str, environment: str = "release") -> list[str]:
    """The logins that approved ``environment``, if they are all ``owner``."""
    if not isinstance(approvals, list):
        raise ReleaseError("the approval history is not a list")
    approvers = []
    for approval in approvals:
        names = [env.get("name") for env in approval.get("environments", [])]
        if environment not in names:
            continue
        login = (approval.get("user") or {}).get("login", "")
        if approval.get("state") != "approved":
            raise ReleaseError(
                f"{login or 'someone'} did not approve {environment}: {approval.get('state')}"
            )
        if login.lower() != owner.lower():
            raise ReleaseError(f"{environment} was approved by {login}, not by {owner}")
        approvers.append(login)
    if not approvers:
        raise ReleaseError(f"no approval of {environment} in the run's history")
    return approvers


def read_steps(evidence: Path) -> list[dict]:
    steps = []
    for line in (evidence / "steps.tsv").read_text(encoding="utf-8").splitlines():
        name, status, seconds = line.split("\t")
        steps.append({"name": name, "status": status, "seconds": int(seconds)})
    if not steps:
        raise ReleaseError(f"{evidence / 'steps.tsv'} has no steps")
    return steps


def write_summary(evidence: Path, tag: str, sha: str) -> dict:
    steps = read_steps(evidence)
    passed = all(step["status"] == "passed" for step in steps)
    data = {"tag": tag, "sha": sha, "passed": passed, "steps": steps}
    (evidence / "summary.json").write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    lines = [
        f"# Release gate for {tag}",
        "",
        f"Commit `{sha}`. Result: **{'passed' if passed else 'FAILED'}**.",
        "",
        "| Step | Result | Seconds |",
        "| --- | --- | --- |",
        *(f"| {s['name']} | {s['status']} | {s['seconds']} |" for s in steps),
        "",
    ]
    (evidence / "summary.md").write_text("\n".join(lines), encoding="utf-8")
    return data


def release_notes(
    manifest: dict, *, version: str, tag: str, sha: str, image: str, digest: str, gate_run: str
) -> str:
    assets = "\n".join(
        f"| {role} | `{asset['name']}` | `{asset['sha256']}` |"
        for role, asset in manifest["assets"].items()
    )
    return f"""## Split-Flap Emulator {version}

Commit `{sha}` (tag `{tag}`).

**Container image:** `{image}` (`{digest}`)

### What was checked before this was published

The [release gate]({gate_run}) passed, after approval, on this exact commit. It checked:

- the firmware pin is the released controller `{manifest["tag"]}` (commit `{manifest["commit"]}`);
- the released controller image matches the checksums below and boots in QEMU;
- every native scenario passes and matches its reviewed baseline, on the pinned firmware;
- the Python test suite passes.

The gate's evidence is attached as `gate-evidence.zip`.

### Pinned controller firmware ({manifest["chip"]}, {manifest["tag"]})

| Part | File | SHA-256 |
| --- | --- | --- |
{assets}

QEMU scenarios do not run on an ESP32-S3 controller yet: the S3 machine has no bus attachment,
so the tests that drive the controller's console are skipped and the scenarios are checked natively.
"""


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)
    tag = commands.add_parser("tag")
    tag.add_argument("tag")
    tag.add_argument("--github-output", action="store_true")
    tag.add_argument("--repo", type=Path, default=REPO_ROOT)
    tag.add_argument("--main-ref", default="origin/main")
    pin = commands.add_parser("pin")
    pin.add_argument(
        "--manifest", type=Path, default=REPO_ROOT / "qemu" / "controller-release.json"
    )
    pin.add_argument("--pin", type=Path, default=REPO_ROOT / "firmware.json")
    approvers = commands.add_parser("approvers")
    approvers.add_argument("--owner", required=True)
    approvers.add_argument("--file", type=Path, required=True)
    approvers.add_argument("--environment", default="release")
    summary = commands.add_parser("summary")
    summary.add_argument("--evidence", type=Path, required=True)
    summary.add_argument("--tag", required=True)
    summary.add_argument("--sha", required=True)
    notes = commands.add_parser("notes")
    for name in ("version", "tag", "sha", "image", "digest", "gate-run"):
        notes.add_argument(f"--{name}", required=True)
    notes.add_argument(
        "--manifest", type=Path, default=REPO_ROOT / "qemu" / "controller-release.json"
    )
    notes.add_argument("--out", type=Path, required=True)
    args = parser.parse_args(argv)
    try:
        if args.command == "tag":
            info = check_tag(args.tag, repo=args.repo, main_ref=args.main_ref)
            print(json.dumps(info))
            if args.github_output:
                with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as output:
                    for key in ("version", "prerelease", "sha"):
                        value = str(info[key]).lower() if key == "prerelease" else info[key]
                        output.write(f"{key}={value}\n")
        elif args.command == "pin":
            print(json.dumps(check_pin(args.manifest, args.pin)))
        elif args.command == "approvers":
            approvals = json.loads(args.file.read_text(encoding="utf-8"))
            found = check_approvers(approvals, owner=args.owner, environment=args.environment)
            print(json.dumps({"approved_by": found}))
        elif args.command == "summary":
            data = write_summary(args.evidence, args.tag, args.sha)
            print(json.dumps({"passed": data["passed"]}))
        else:
            manifest = load_manifest(args.manifest)
            args.out.write_text(
                release_notes(
                    manifest,
                    version=args.version,
                    tag=args.tag,
                    sha=args.sha,
                    image=args.image,
                    digest=args.digest,
                    gate_run=args.gate_run,
                ),
                encoding="utf-8",
            )
    except (ReleaseError, OSError, KeyError, ValueError) as error:
        print(f"release: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
