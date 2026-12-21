#!/usr/bin/env python3
"""Move the firmware pin to the newest controller release, if there is a newer one.

The emulator pins one firmware commit twice: ``firmware.json`` (the source
native mode builds, controller and modules alike) and
``qemu/controller-release.json`` (the released controller image QEMU mode
boots, with the SHA-256 of each asset). Both name the same commit; see
``tools/fetch_controller_release.py``.

This tool lists the firmware repository's releases, takes the newest
``fw/controller/vX.Y.Z[-rc.N]`` that publishes the QEMU build of the
controller (``*-controller-qemu*.bin``) and a ``SHA256SUMS`` file, and, when it
is newer than the current pin, downloads those four assets, checks each against
``SHA256SUMS``, resolves the tag's commit and rewrites both pin files. Nothing
else changes; the pull request the workflow opens runs every check against the
new pin.

Usage: repin_firmware.py [--tag TAG] [--manifest FILE] [--pin FILE]
           [--github-output FILE]

``--tag`` repins to that release instead of the newest one (older or newer).
``--github-output`` appends ``changed``, ``tag``, ``commit``, ``previous_tag``
and ``previous_commit`` for a workflow step.

Exit codes: 0 when the pin was moved or is already current, 2 when a release
cannot be used (no such tag, missing assets, a checksum mismatch, a network
error).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import sys
import urllib.error
import urllib.parse
import urllib.request
from collections.abc import Callable
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
API = "https://api.github.com"
TAG = re.compile(r"^fw/controller/v(\d+)\.(\d+)\.(\d+)(?:-rc\.(\d+))?$")
# The release asset for each role of the QEMU flash image, by name ending.
ROLES = {
    "bootloader": "-controller-qemu-bootloader.bin",
    "partitions": "-controller-qemu-partitions.bin",
    "app": "-controller-qemu.bin",
    "filesystem": "-controller-qemu-littlefs.bin",
}
SUMS = "SHA256SUMS"


class RepinError(Exception):
    """A release cannot be used for the pin."""


def version_key(tag: str) -> tuple[int, int, int, int, int] | None:
    """Ordering key for a controller tag; a final release sorts after its candidates."""
    match = TAG.match(tag)
    if match is None:
        return None
    major, minor, patch, candidate = match.groups()
    final = candidate is None
    return (int(major), int(minor), int(patch), int(final), 0 if final else int(candidate))


def qemu_assets(release: dict) -> dict[str, str] | None:
    """The asset name for each role, or None when the release lacks the QEMU build."""
    names = [asset["name"] for asset in release.get("assets", [])]
    found = {}
    for role, ending in ROLES.items():
        matches = [name for name in names if name.endswith(ending)]
        if len(matches) != 1:
            return None
        found[role] = matches[0]
    return found if SUMS in names else None


def choose(releases: list[dict], tag: str | None = None) -> dict:
    """The release to pin: ``tag`` when given, else the newest usable controller release."""
    usable = [
        release
        for release in releases
        if not release.get("draft")
        and version_key(release.get("tag_name", "")) is not None
        and qemu_assets(release) is not None
    ]
    if tag is not None:
        for release in usable:
            if release["tag_name"] == tag:
                return release
        raise RepinError(f"{tag} is not a published controller release with the QEMU build")
    if not usable:
        raise RepinError("no published controller release has the QEMU build")
    return max(usable, key=lambda release: version_key(release["tag_name"]))


def parse_sums(text: str) -> dict[str, str]:
    """``SHA256SUMS`` lines (``<hex>  <name>``, a ``*`` marking binary mode) by name."""
    sums = {}
    for line in text.splitlines():
        parts = line.split()
        if len(parts) == 2 and re.fullmatch(r"[0-9a-f]{64}", parts[0]):
            sums[parts[1].lstrip("*")] = parts[0]
    return sums


def repinned(manifest: dict, pin: dict, tag: str, commit: str, assets: dict) -> tuple[dict, dict]:
    """New manifest and pin contents; every field other than the pin's is kept."""
    new_manifest = {**manifest, "tag": tag, "commit": commit, "assets": assets}
    new_pin = {**pin, "ref": tag, "commit": commit}
    return new_manifest, new_pin


def _request(url: str, token: str | None, accept: str = "application/vnd.github+json") -> bytes:
    headers = {"Accept": accept, "User-Agent": "split-flap-emulator-repin"}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    try:
        with urllib.request.urlopen(urllib.request.Request(url, headers=headers), timeout=120) as r:
            return r.read()
    except (urllib.error.URLError, TimeoutError) as error:
        raise RepinError(f"cannot fetch {url}: {error}") from error


def github(token: str | None) -> tuple[Callable[[str], object], Callable[[str], bytes]]:
    """A JSON getter for the REST API and a downloader for release assets."""

    def api(path: str) -> object:
        return json.loads(_request(f"{API}{path}", token))

    def fetch(url: str) -> bytes:
        return _request(url, token, accept="application/octet-stream")

    return api, fetch


def repin(
    manifest_path: Path,
    pin_path: Path,
    api: Callable[[str], object],
    fetch: Callable[[str], bytes],
    tag: str | None = None,
) -> dict:
    """Move the pin when a newer (or the requested) release exists; return what happened."""
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    pin = json.loads(pin_path.read_text(encoding="utf-8"))
    repository = manifest["repository"]
    previous = {"previous_tag": manifest["tag"], "previous_commit": manifest["commit"]}

    releases = api(f"/repos/{repository}/releases?per_page=100")
    release = choose(releases, tag)
    chosen = release["tag_name"]
    current = version_key(manifest["tag"])
    if chosen == manifest["tag"] or (tag is None and current and version_key(chosen) <= current):
        return {"changed": False, "tag": manifest["tag"], "commit": manifest["commit"], **previous}

    urls = {asset["name"]: asset["browser_download_url"] for asset in release["assets"]}
    sums = parse_sums(fetch(urls[SUMS]).decode("utf-8", errors="replace"))
    assets = {}
    for role, name in qemu_assets(release).items():
        if name not in sums:
            raise RepinError(f"{chosen}: {name} is not in {SUMS}")
        digest = hashlib.sha256(fetch(urls[name])).hexdigest()
        if digest != sums[name]:
            raise RepinError(f"{chosen}: {name} has SHA-256 {digest}, {SUMS} says {sums[name]}")
        assets[role] = {"name": name, "sha256": digest}

    quoted = urllib.parse.quote(chosen, safe="")
    commit = api(f"/repos/{repository}/commits/{quoted}")["sha"]
    new_manifest, new_pin = repinned(manifest, pin, chosen, commit, assets)
    manifest_path.write_text(json.dumps(new_manifest, indent=2) + "\n", encoding="utf-8")
    pin_path.write_text(json.dumps(new_pin, indent=2) + "\n", encoding="utf-8")
    return {"changed": True, "tag": chosen, "commit": commit, **previous}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--tag", help="repin to this controller release instead of the newest")
    parser.add_argument(
        "--manifest", type=Path, default=REPO_ROOT / "qemu" / "controller-release.json"
    )
    parser.add_argument("--pin", type=Path, default=REPO_ROOT / "firmware.json")
    parser.add_argument("--github-output", type=Path, help="append step outputs to this file")
    args = parser.parse_args(argv)
    token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN")
    try:
        result = repin(args.manifest, args.pin, *github(token), tag=args.tag)
    except (RepinError, KeyError, ValueError) as error:
        print(f"repin_firmware: {error}", file=sys.stderr)
        return 2
    if args.github_output:
        with args.github_output.open("a", encoding="utf-8") as output:
            for key, value in result.items():
                output.write(f"{key}={str(value).lower() if key == 'changed' else value}\n")
    print(json.dumps(result, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
