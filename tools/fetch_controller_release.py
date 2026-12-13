#!/usr/bin/env python3
"""Fetch the released controller firmware and assemble the flash image QEMU boots.

QEMU mode boots the controller binary the firmware repository released, not a
build made here. ``qemu/controller-release.json`` names the release tag, the
commit it was built from, the chip and flash size, and the SHA-256 of each
asset. The checksums in that file, which is reviewed with the pin bump, are the
only thing trusted: an asset is used only if its digest matches, whatever the
release page or a checksum file next to it says.

The commit must be the commit ``firmware.json`` pins, so the controller binary
and the firmware source the native modules are built from stay in step.

Assets come from the release page over HTTPS, or from a directory that already
holds them (``--from-dir``, for tests and offline use). ``--cache-dir`` keeps
verified downloads between runs.

Output in ``--out``: ``flash.bin`` (the image, laid out by make_flash_image) and
``firmware-source.json`` (a record of where the binary came from, in the shape
the build identity reads).

Usage: fetch_controller_release.py --out DIR [--manifest FILE] [--pin FILE]
           [--from-dir DIR] [--cache-dir DIR]

Exit codes: 0 on success, 2 when an input is unusable, an asset is missing or
does not match its checksum, or the manifest and the pin disagree.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from collections.abc import Callable
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from make_flash_image import BOOTLOADER_OFFSETS, ImageError, assemble  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parents[1]
ASSETS = ("bootloader", "partitions", "app", "filesystem")
OTADATA_SIZE = 0x2000
ATTEMPTS = 3


class ReleaseError(Exception):
    """An input is unusable or an asset cannot be trusted."""


def load_manifest(path: Path) -> dict:
    try:
        manifest = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise ReleaseError(f"{path}: cannot read the manifest: {error}") from error

    def need(condition: bool, what: str) -> None:
        if not condition:
            raise ReleaseError(f"{path}: {what}")

    need(isinstance(manifest, dict), "expected a JSON object")
    need(
        isinstance(manifest.get("repository"), str)
        and re.fullmatch(r"[\w.-]+/[\w.-]+", manifest["repository"]) is not None,
        "'repository' must look like owner/name",
    )
    need(
        isinstance(manifest.get("tag"), str)
        and re.fullmatch(r"[\w.-]+(/[\w.-]+)*", manifest["tag"]) is not None,
        "'tag' is not a plain tag name",
    )
    need(
        isinstance(manifest.get("commit"), str)
        and re.fullmatch(r"[0-9a-f]{40}", manifest["commit"]) is not None,
        "'commit' must be a full 40-hex git commit",
    )
    need(
        manifest.get("chip") in BOOTLOADER_OFFSETS,
        f"'chip' must be one of {sorted(BOOTLOADER_OFFSETS)}",
    )
    need(
        type(manifest.get("flash_mib")) is int and manifest["flash_mib"] > 0,
        "'flash_mib' must be a positive integer",
    )
    assets = manifest.get("assets")
    need(isinstance(assets, dict) and set(assets) == set(ASSETS), f"'assets' must name {ASSETS}")
    for role, asset in assets.items():
        need(isinstance(asset, dict), f"asset {role!r} must be an object")
        name, digest = asset.get("name"), asset.get("sha256")
        need(
            isinstance(name, str) and re.fullmatch(r"[\w.+-]+", name) is not None,
            f"asset {role!r} needs a plain file name",
        )
        need(
            isinstance(digest, str) and re.fullmatch(r"[0-9a-f]{64}", digest) is not None,
            f"asset {role!r} needs a lowercase hex 'sha256'",
        )
    return manifest


def asset_url(manifest: dict, name: str) -> str:
    tag = urllib.parse.quote(manifest["tag"], safe="")
    return f"https://github.com/{manifest['repository']}/releases/download/{tag}/{urllib.parse.quote(name)}"


def download(url: str) -> bytes:
    """Fetch a URL, retrying a few times on a network error."""
    request = urllib.request.Request(url, headers={"User-Agent": "split-flap-emulator"})
    last: Exception | None = None
    for attempt in range(ATTEMPTS):
        try:
            with urllib.request.urlopen(request, timeout=120) as response:
                return response.read()
        except (urllib.error.URLError, TimeoutError) as error:
            last = error
            if isinstance(error, urllib.error.HTTPError) and error.code == 404:
                break
            time.sleep(2 * (attempt + 1))
    raise ReleaseError(f"cannot download {url}: {last}")


def obtain(
    manifest: dict,
    role: str,
    *,
    from_dir: Path | None,
    cache_dir: Path | None,
    fetch: Callable[[str], bytes] = download,
) -> bytes:
    """The bytes of one asset, taken only if they match the manifest's checksum."""
    asset = manifest["assets"][role]
    name, wanted = asset["name"], asset["sha256"]
    sources: list[Callable[[], bytes]] = []
    if from_dir is not None:
        sources.append(lambda: (from_dir / name).read_bytes())
    else:
        if cache_dir is not None and (cache_dir / name).is_file():
            sources.append(lambda: (cache_dir / name).read_bytes())
        sources.append(lambda: fetch(asset_url(manifest, name)))
    for index, source in enumerate(sources):
        try:
            data = source()
        except OSError as error:
            raise ReleaseError(f"cannot read {name}: {error}") from error
        found = hashlib.sha256(data).hexdigest()
        if found == wanted:
            if cache_dir is not None and from_dir is None:
                cache_dir.mkdir(parents=True, exist_ok=True)
                (cache_dir / name).write_bytes(data)
            return data
        if index == len(sources) - 1:
            raise ReleaseError(
                f"{name} does not match the pinned checksum: expected {wanted}, got {found}"
            )
        # A stale cache entry: fall through to the next source.
    raise ReleaseError(f"no source for {name}")


def assemble_image(manifest: dict, files: dict[str, bytes], out: Path) -> dict:
    """Write ``flash.bin`` into ``out`` and return the assembly summary."""
    with tempfile.TemporaryDirectory() as scratch:
        paths = {}
        for role, data in files.items():
            paths[role] = Path(scratch) / f"{role}.bin"
            paths[role].write_bytes(data)
        # The release has no OTA-data image: erased OTA data makes the bootloader
        # start the first OTA slot, as it does on a freshly flashed board.
        paths["otadata"] = Path(scratch) / "otadata.bin"
        paths["otadata"].write_bytes(b"\xff" * OTADATA_SIZE)
        try:
            image, parts = assemble(
                paths["bootloader"],
                paths["partitions"],
                paths["otadata"],
                paths["app"],
                manifest["flash_mib"] << 20,
                BOOTLOADER_OFFSETS[manifest["chip"]],
                paths["filesystem"],
            )
        except ImageError as error:
            raise ReleaseError(f"cannot assemble the flash image: {error}") from error
    out.mkdir(parents=True, exist_ok=True)
    (out / "flash.bin").write_bytes(image)
    return {"flash_size": len(image), "parts": parts}


def source_record(manifest: dict) -> dict:
    """Where the binary came from, in the shape the build identity reads."""
    return {
        "source": "fresh",
        "repository": f"https://github.com/{manifest['repository']}.git",
        "ref": manifest["tag"],
        "commit": manifest["commit"],
        "dirty": False,
    }


def check_pin(manifest: dict, pin: Path) -> None:
    try:
        pinned = json.loads(pin.read_text(encoding="utf-8"))["commit"]
    except (OSError, ValueError, KeyError) as error:
        raise ReleaseError(f"{pin}: cannot read the firmware pin: {error}") from error
    if pinned != manifest["commit"]:
        raise ReleaseError(
            f"the released controller is built from {manifest['commit']} but {pin.name} "
            f"pins {pinned}; the binary and the firmware source would differ"
        )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument(
        "--manifest", type=Path, default=REPO_ROOT / "qemu" / "controller-release.json"
    )
    parser.add_argument("--pin", type=Path, default=REPO_ROOT / "firmware.json")
    parser.add_argument("--from-dir", type=Path, help="use assets already in this directory")
    parser.add_argument("--cache-dir", type=Path, help="keep verified downloads here")
    args = parser.parse_args(argv)
    try:
        manifest = load_manifest(args.manifest)
        check_pin(manifest, args.pin)
        files = {
            role: obtain(manifest, role, from_dir=args.from_dir, cache_dir=args.cache_dir)
            for role in ASSETS
        }
        summary = assemble_image(manifest, files, args.out)
    except ReleaseError as error:
        print(f"fetch_controller_release: {error}", file=sys.stderr)
        return 2
    (args.out / "firmware-source.json").write_text(
        json.dumps(source_record(manifest), indent=2) + "\n", encoding="utf-8"
    )
    print(json.dumps({"tag": manifest["tag"], "commit": manifest["commit"], **summary}, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
