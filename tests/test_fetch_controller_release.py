"""Tests for fetching and assembling the released controller image."""

from __future__ import annotations

import hashlib
import json
import struct
import subprocess
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[1]
SCRIPT = REPO_ROOT / "tools" / "fetch_controller_release.py"
sys.path.insert(0, str(REPO_ROOT / "tools"))

import fetch_controller_release as release  # noqa: E402

MIB = 1 << 20
COMMIT = "a" * 40


def entry(name: str, kind: int, subtype: int, offset: int, size: int) -> bytes:
    raw = b"\xaa\x50" + struct.pack("<BBII", kind, subtype, offset, size)
    return raw + name.encode().ljust(16, b"\0") + b"\0\0\0\0"


# The shape of the controller's partition table: two OTA slots and a
# SPIFFS/LittleFS partition, in a 16 MiB flash.
PARTITIONS = (
    entry("nvs", 1, 2, 0x9000, 0x5000)
    + entry("otadata", 1, 0, 0xE000, 0x2000)
    + entry("app0", 0, 0x10, 0x10000, 0x400000)
    + entry("app1", 0, 0x11, 0x410000, 0x400000)
    + entry("spiffs", 1, 0x82, 0x810000, 0x7F0000)
    + b"\xff" * 32
)

CONTENT = {
    "bootloader": b"\xe9" + b"B" * 0x4FFF,
    "partitions": PARTITIONS,
    "app": b"\xe9" + b"A" * 0x1FFF,
    "filesystem": b"FS" * 0x1000,
}


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


@pytest.fixture
def staged(tmp_path):
    """A manifest, a pin and a directory holding matching assets."""
    assets_dir = tmp_path / "assets"
    assets_dir.mkdir()
    manifest = {
        "repository": "owner/firmware",
        "tag": "fw/controller/v9.9.9",
        "commit": COMMIT,
        "chip": "esp32s3",
        "flash_mib": 16,
        "assets": {},
    }
    for role, data in CONTENT.items():
        name = f"controller-{role}.bin"
        (assets_dir / name).write_bytes(data)
        manifest["assets"][role] = {"name": name, "sha256": digest(data)}
    manifest_path = tmp_path / "manifest.json"
    manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
    pin_path = tmp_path / "firmware.json"
    pin_path.write_text(json.dumps({"commit": COMMIT}), encoding="utf-8")
    return manifest, manifest_path, pin_path, assets_dir


def run(manifest_path, pin_path, out, *extra):
    return subprocess.run(
        [
            sys.executable,
            str(SCRIPT),
            "--manifest",
            str(manifest_path),
            "--pin",
            str(pin_path),
            "--out",
            str(out),
            *extra,
        ],
        capture_output=True,
        text=True,
    )


def test_the_image_has_each_part_where_the_chip_and_table_put_it(staged, tmp_path):
    _, manifest_path, pin_path, assets_dir = staged
    out = tmp_path / "out"
    result = run(manifest_path, pin_path, out, "--from-dir", str(assets_dir))
    assert result.returncode == 0, result.stderr
    image = (out / "flash.bin").read_bytes()
    assert len(image) == 16 * MIB
    # The S3's bootloader is at 0, the table at 0x8000, the first OTA slot holds
    # the application, and the file system is where its partition says.
    assert image[0:5] == CONTENT["bootloader"][:5]
    assert image[0x8000:0x8002] == b"\xaa\x50"
    assert image[0x10000 : 0x10000 + 4] == CONTENT["app"][:4]
    assert image[0x810000 : 0x810000 + 4] == b"FSFS"
    # Erased OTA data starts the first OTA slot.
    assert set(image[0xE000:0x10000]) == {0xFF}
    summary = json.loads(result.stdout)
    assert summary["tag"] == "fw/controller/v9.9.9" and summary["commit"] == COMMIT
    assert {part["name"] for part in summary["parts"]} >= {"bootloader", "app", "filesystem"}


def test_it_records_where_the_binary_came_from(staged, tmp_path):
    _, manifest_path, pin_path, assets_dir = staged
    out = tmp_path / "out"
    assert run(manifest_path, pin_path, out, "--from-dir", str(assets_dir)).returncode == 0
    assert json.loads((out / "firmware-source.json").read_text(encoding="utf-8")) == {
        "source": "fresh",
        "repository": "https://github.com/owner/firmware.git",
        "ref": "fw/controller/v9.9.9",
        "commit": COMMIT,
        "dirty": False,
    }


def test_an_asset_that_does_not_match_its_checksum_is_refused(staged, tmp_path):
    _, manifest_path, pin_path, assets_dir = staged
    (assets_dir / "controller-app.bin").write_bytes(b"\xe9" + b"tampered")
    out = tmp_path / "out"
    result = run(manifest_path, pin_path, out, "--from-dir", str(assets_dir))
    assert result.returncode == 2
    assert "controller-app.bin does not match the pinned checksum" in result.stderr
    assert not (out / "flash.bin").exists()


def test_a_missing_asset_is_refused(staged, tmp_path):
    _, manifest_path, pin_path, assets_dir = staged
    (assets_dir / "controller-bootloader.bin").unlink()
    result = run(manifest_path, pin_path, tmp_path / "out", "--from-dir", str(assets_dir))
    assert result.returncode == 2 and "controller-bootloader.bin" in result.stderr


def test_a_release_built_from_another_commit_than_the_pin_is_refused(staged, tmp_path):
    _, manifest_path, pin_path, assets_dir = staged
    pin_path.write_text(json.dumps({"commit": "b" * 40}), encoding="utf-8")
    result = run(manifest_path, pin_path, tmp_path / "out", "--from-dir", str(assets_dir))
    assert result.returncode == 2 and "would differ" in result.stderr


@pytest.mark.parametrize(
    "change",
    [
        lambda m: m["assets"]["app"].update(sha256="xyz"),
        lambda m: m["assets"]["app"].update(name="../escape.bin"),
        lambda m: m["assets"].pop("filesystem"),
        lambda m: m.update(chip="esp8266"),
        lambda m: m.update(commit="abc123"),
        lambda m: m.update(flash_mib=0),
        lambda m: m.update(tag="--upload-pack=x"),
    ],
)
def test_a_malformed_manifest_is_refused(staged, tmp_path, change):
    manifest, manifest_path, pin_path, assets_dir = staged
    change(manifest)
    manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
    result = run(manifest_path, pin_path, tmp_path / "out", "--from-dir", str(assets_dir))
    assert result.returncode == 2 and "fetch_controller_release:" in result.stderr


def test_downloads_use_the_release_url_and_are_cached_after_verification(staged, tmp_path):
    manifest, _, _, assets_dir = staged
    urls: list[str] = []

    def fetch(url: str) -> bytes:
        urls.append(url)
        return (assets_dir / url.rsplit("/", 1)[1]).read_bytes()

    cache = tmp_path / "cache"
    data = release.obtain(manifest, "app", from_dir=None, cache_dir=cache, fetch=fetch)
    assert data == CONTENT["app"]
    assert urls == [
        "https://github.com/owner/firmware/releases/download/fw%2Fcontroller%2Fv9.9.9/"
        "controller-app.bin"
    ]
    # A second call is served from the cache without touching the network.
    release.obtain(manifest, "app", from_dir=None, cache_dir=cache, fetch=fetch)
    assert len(urls) == 1


def test_a_corrupt_cache_entry_is_replaced_by_a_fresh_verified_download(staged, tmp_path):
    manifest, _, _, assets_dir = staged
    cache = tmp_path / "cache"
    cache.mkdir()
    (cache / "controller-app.bin").write_bytes(b"corrupt")
    fetched = []

    def fetch(url: str) -> bytes:
        fetched.append(url)
        return (assets_dir / url.rsplit("/", 1)[1]).read_bytes()

    data = release.obtain(manifest, "app", from_dir=None, cache_dir=cache, fetch=fetch)
    assert data == CONTENT["app"] and len(fetched) == 1
    assert (cache / "controller-app.bin").read_bytes() == CONTENT["app"]


def test_a_download_that_does_not_match_is_refused_and_not_cached(staged, tmp_path):
    manifest, _, _, _ = staged
    cache = tmp_path / "cache"
    with pytest.raises(release.ReleaseError, match="does not match the pinned checksum"):
        release.obtain(
            manifest, "app", from_dir=None, cache_dir=cache, fetch=lambda url: b"\xe9wrong"
        )
    assert not cache.exists() or not list(cache.iterdir())


def test_the_committed_manifest_is_valid_and_agrees_with_the_firmware_pin():
    manifest = release.load_manifest(REPO_ROOT / "qemu" / "controller-release.json")
    release.check_pin(manifest, REPO_ROOT / "firmware.json")
    assert manifest["chip"] == "esp32s3"
