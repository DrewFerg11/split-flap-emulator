"""Tests for the flash-image assembler against synthetic partition tables."""

from __future__ import annotations

import json
import struct
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
SCRIPT = REPO_ROOT / "tools" / "make_flash_image.py"

MIB = 1 << 20


def entry(name: str, kind: int, subtype: int, offset: int, size: int) -> bytes:
    raw = b"\xaa\x50" + struct.pack("<BBII", kind, subtype, offset, size)
    return raw + name.encode().ljust(16, b"\0") + b"\0\0\0\0"


def table(*entries: bytes) -> bytes:
    return b"".join(entries) + b"\xff" * 32


# The layout the controller's min_spiffs.csv produces on a 4 MiB part.
MIN_SPIFFS = table(
    entry("nvs", 1, 2, 0x9000, 0x5000),
    entry("otadata", 1, 0, 0xE000, 0x2000),
    entry("app0", 0, 0x10, 0x10000, 0x1E0000),
    entry("app1", 0, 0x11, 0x1F0000, 0x1E0000),
    entry("spiffs", 1, 0x82, 0x3D0000, 0x20000),
    entry("coredump", 1, 3, 0x3F0000, 0x10000),
)


def write_inputs(tmp_path: Path, *, partitions: bytes = MIN_SPIFFS, app: bytes | None = None):
    paths = {
        "bootloader": tmp_path / "bootloader.bin",
        "partitions": tmp_path / "partitions.bin",
        "boot_app0": tmp_path / "boot_app0.bin",
        "app": tmp_path / "firmware.bin",
    }
    paths["bootloader"].write_bytes(b"\xe9" + b"B" * 0x3FFF)
    paths["partitions"].write_bytes(partitions)
    paths["boot_app0"].write_bytes(b"\xff" * 0x1000)
    paths["app"].write_bytes(app if app is not None else b"\xe9" + b"A" * 0x1FFF)
    return paths


def run(paths: dict, out: Path, *extra: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        [
            sys.executable,
            str(SCRIPT),
            "--bootloader",
            str(paths["bootloader"]),
            "--partitions",
            str(paths["partitions"]),
            "--boot-app0",
            str(paths["boot_app0"]),
            "--app",
            str(paths["app"]),
            "--out",
            str(out),
            *extra,
        ],
        capture_output=True,
        text=True,
    )


def test_image_has_each_part_at_its_offset(tmp_path):
    paths = write_inputs(tmp_path)
    out = tmp_path / "flash.bin"
    result = run(paths, out)
    assert result.returncode == 0, result.stderr
    image = out.read_bytes()
    assert len(image) == 4 * MIB
    assert image[0x1000] == 0xE9
    assert image[0x8000:0x8002] == b"\xaa\x50"
    assert image[0x10000] == 0xE9
    assert image[0x10001] == ord("A")
    # Unwritten flash stays erased, including the file-system partition.
    assert set(image[0x3D0000:0x3F0000]) == {0xFF}
    summary = json.loads(result.stdout)
    assert {p["name"] for p in summary["parts"]} == {
        "bootloader",
        "partition-table",
        "app",
        "otadata",
    }


def test_app_goes_where_the_table_says(tmp_path):
    moved = table(
        entry("otadata", 1, 0, 0xD000, 0x2000),
        entry("factory", 0, 0, 0x20000, 0x100000),
    )
    paths = write_inputs(tmp_path, partitions=moved)
    out = tmp_path / "flash.bin"
    assert run(paths, out).returncode == 0
    image = out.read_bytes()
    assert image[0x20000] == 0xE9
    assert image[0x10000] == 0xFF


def test_app_that_does_not_fit_its_partition_is_refused(tmp_path):
    paths = write_inputs(tmp_path, app=b"\xe9" + b"A" * 0x1E0000)
    result = run(paths, tmp_path / "flash.bin")
    assert result.returncode == 2
    assert "does not fit" in result.stderr


def test_partition_beyond_flash_is_refused(tmp_path):
    paths = write_inputs(tmp_path)
    result = run(paths, tmp_path / "flash.bin", "--size-mib", "2")
    assert result.returncode == 2
    assert "beyond" in result.stderr


def test_non_image_app_is_refused(tmp_path):
    paths = write_inputs(tmp_path, app=b"not an image")
    result = run(paths, tmp_path / "flash.bin")
    assert result.returncode == 2
    assert "not an ESP image" in result.stderr


def test_missing_input_is_an_error(tmp_path):
    paths = write_inputs(tmp_path)
    paths["app"].unlink()
    result = run(paths, tmp_path / "flash.bin")
    assert result.returncode == 2
    assert "cannot read application" in result.stderr


def test_table_without_application_is_refused(tmp_path):
    paths = write_inputs(tmp_path, partitions=table(entry("nvs", 1, 2, 0x9000, 0x5000)))
    result = run(paths, tmp_path / "flash.bin")
    assert result.returncode == 2
    assert "no factory or ota_0" in result.stderr


def test_esp32s3_bootloader_is_at_the_start_of_flash(tmp_path):
    paths = write_inputs(tmp_path)
    out = tmp_path / "flash.bin"
    result = run(paths, out, "--chip", "esp32s3")
    assert result.returncode == 0, result.stderr
    image = out.read_bytes()
    # The S3 boots its bootloader from offset 0; the table and app stay put.
    assert image[0x0] == 0xE9 and image[0x1] == ord("B")
    assert image[0x8000:0x8002] == b"\xaa\x50"
    assert image[0x10000] == 0xE9
    parts = {p["name"]: p["offset"] for p in json.loads(result.stdout)["parts"]}
    assert parts["bootloader"] == 0 and parts["partition-table"] == 0x8000


def test_the_chip_defaults_to_the_esp32_and_unknown_chips_are_refused(tmp_path):
    paths = write_inputs(tmp_path)
    default, explicit = tmp_path / "default.bin", tmp_path / "esp32.bin"
    assert run(paths, default).returncode == 0
    assert run(paths, explicit, "--chip", "esp32").returncode == 0
    assert default.read_bytes() == explicit.read_bytes()
    assert run(paths, tmp_path / "other.bin", "--chip", "esp8266").returncode == 2


def test_nvs_settings_go_into_the_nvs_partition(tmp_path):
    paths = write_inputs(tmp_path)
    out = tmp_path / "flash.bin"
    result = run(paths, out, "--nvs-u8", "sfnet", "radio_off", "1")
    assert result.returncode == 0, result.stderr
    image = out.read_bytes()
    sys.path.insert(0, str(REPO_ROOT / "tools"))
    import make_nvs

    assert image[0x9000:0xE000] == make_nvs.nvs_u8_partition({"sfnet": {"radio_off": 1}}, 0x5000)
    assert "nvs" in {part["name"] for part in json.loads(result.stdout)["parts"]}


def test_without_nvs_settings_the_nvs_partition_stays_erased(tmp_path):
    paths = write_inputs(tmp_path)
    out = tmp_path / "flash.bin"
    assert run(paths, out).returncode == 0
    assert out.read_bytes()[0x9000:0xE000] == b"\xff" * 0x5000


def test_nvs_settings_need_an_nvs_partition(tmp_path):
    no_nvs = table(
        entry("otadata", 1, 0, 0xE000, 0x2000),
        entry("app0", 0, 0x10, 0x10000, 0x1E0000),
    )
    paths = write_inputs(tmp_path, partitions=no_nvs)
    result = run(paths, tmp_path / "flash.bin", "--nvs-u8", "sfnet", "radio_off", "1")
    assert result.returncode == 2
    assert "no NVS partition" in result.stderr
