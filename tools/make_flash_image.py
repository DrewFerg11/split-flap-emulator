#!/usr/bin/env python3
"""Assemble a raw ESP32 or ESP32-S3 flash image from the files a PlatformIO build produces.

QEMU boots an ESP32 from a flash image the size of the real chip's flash. This
script lays the second-stage bootloader, the partition table, the OTA-data
initialiser and the application into an erased (0xFF) image of the chosen size.
Where the application and the OTA-data initialiser go is read from the
partition table itself, so the image follows whatever layout the build used;
only the bootloader and the table sit at the chip's fixed offsets: the table
at 0x8000 on every chip, the bootloader at 0x1000 on the ESP32 and at 0x0 on
the ESP32-S3 (``--chip``).

Nothing is padded into the data partitions: an unwritten file-system partition
reads as erased flash, exactly like a freshly flashed board. A file-system image
given with ``--filesystem`` goes into the SPIFFS/LittleFS partition, as the
web flasher writes it.

Output: the image at ``--out``, and a JSON summary on stdout naming each placed
part with its offset and size, plus the flash size.

Exit codes: 0 on success, 2 when an input is missing or does not fit.
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
from pathlib import Path

import make_nvs

# Where the second-stage bootloader is flashed, by chip.
BOOTLOADER_OFFSETS = {"esp32": 0x1000, "esp32s3": 0x0}
BOOTLOADER_OFFSET = BOOTLOADER_OFFSETS["esp32"]
PARTITION_TABLE_OFFSET = 0x8000
PARTITION_TABLE_SIZE = 0x1000
ENTRY_SIZE = 32
ENTRY_MAGIC = b"\xaa\x50"
IMAGE_MAGIC = 0xE9

TYPE_APP = 0x00
TYPE_DATA = 0x01
SUBTYPE_APP_FACTORY = 0x00
SUBTYPE_APP_OTA_0 = 0x10
SUBTYPE_DATA_OTA = 0x00
SUBTYPE_DATA_NVS = 0x02
SUBTYPE_DATA_SPIFFS = 0x82  # also the type of a LittleFS partition


class ImageError(Exception):
    """An input is missing, malformed or does not fit the flash layout."""


def parse_partition_table(data: bytes) -> list[dict]:
    """Return the entries of a binary partition table."""
    entries = []
    for start in range(0, len(data) - ENTRY_SIZE + 1, ENTRY_SIZE):
        raw = data[start : start + ENTRY_SIZE]
        if raw[:2] != ENTRY_MAGIC:
            # 0xEBEB is the MD5 checksum entry; anything else ends the table.
            if raw[:2] == b"\xeb\xeb":
                continue
            break
        kind, subtype, offset, size = struct.unpack_from("<BBII", raw, 2)
        name = raw[12:28].split(b"\0", 1)[0].decode("ascii", errors="replace")
        entries.append(
            {"name": name, "type": kind, "subtype": subtype, "offset": offset, "size": size}
        )
    if not entries:
        raise ImageError("partition table holds no entries")
    return entries


def find_entry(entries: list[dict], kind: int, subtypes: tuple[int, ...]) -> dict | None:
    for subtype in subtypes:
        for entry in entries:
            if entry["type"] == kind and entry["subtype"] == subtype:
                return entry
    return None


def read_file(path: Path, what: str) -> bytes:
    try:
        return path.read_bytes()
    except OSError as error:
        raise ImageError(f"cannot read {what} {path}: {error}") from error


def assemble(
    bootloader: Path,
    partitions: Path,
    boot_app0: Path,
    app: Path,
    size: int,
    bootloader_offset: int = BOOTLOADER_OFFSET,
    filesystem: Path | None = None,
    nvs_settings: dict[str, dict[str, int]] | None = None,
):
    """Return ``(image, parts)`` for the given inputs and flash size in bytes.

    ``nvs_settings`` (``{namespace: {key: u8}}``) is written into the table's NVS
    partition; without it that partition is left erased, as on a new board."""
    table = read_file(partitions, "partition table")
    entries = parse_partition_table(table)
    for entry in entries:
        if entry["offset"] + entry["size"] > size:
            raise ImageError(
                f"partition '{entry['name']}' ends at {entry['offset'] + entry['size']:#x}, "
                f"beyond the {size:#x}-byte flash"
            )

    app_entry = find_entry(entries, TYPE_APP, (SUBTYPE_APP_FACTORY, SUBTYPE_APP_OTA_0))
    if app_entry is None:
        raise ImageError("partition table has no factory or ota_0 application partition")
    otadata = find_entry(entries, TYPE_DATA, (SUBTYPE_DATA_OTA,))
    filesystem_entry = find_entry(entries, TYPE_DATA, (SUBTYPE_DATA_SPIFFS,))
    nvs_entry = find_entry(entries, TYPE_DATA, (SUBTYPE_DATA_NVS,))

    placements = [
        ("bootloader", bootloader_offset, read_file(bootloader, "bootloader"), None),
        ("partition-table", PARTITION_TABLE_OFFSET, table, PARTITION_TABLE_SIZE),
        ("app", app_entry["offset"], read_file(app, "application"), app_entry["size"]),
    ]
    if otadata is not None:
        placements.append(
            ("otadata", otadata["offset"], read_file(boot_app0, "OTA-data image"), otadata["size"])
        )

    if filesystem is not None:
        if filesystem_entry is None:
            raise ImageError("a file-system image was given but the partition table has none")
        placements.append(
            (
                "filesystem",
                filesystem_entry["offset"],
                read_file(filesystem, "file-system image"),
                filesystem_entry["size"],
            )
        )

    if nvs_settings:
        if nvs_entry is None:
            raise ImageError("NVS settings were given but the partition table has no NVS partition")
        try:
            nvs = make_nvs.nvs_u8_partition(nvs_settings, nvs_entry["size"])
        except make_nvs.NvsError as error:
            raise ImageError(f"cannot write the NVS settings: {error}") from error
        placements.append(("nvs", nvs_entry["offset"], nvs, nvs_entry["size"]))

    for name in ("bootloader", "app"):
        data = next(p[2] for p in placements if p[0] == name)
        if not data or data[0] != IMAGE_MAGIC:
            raise ImageError(f"{name} is not an ESP image (first byte is not {IMAGE_MAGIC:#x})")

    image = bytearray(b"\xff" * size)
    parts = []
    for name, offset, data, limit in placements:
        end = offset + len(data)
        if end > size or (limit is not None and len(data) > limit):
            raise ImageError(f"{name} ({len(data):#x} bytes at {offset:#x}) does not fit")
        image[offset:end] = data
        parts.append({"name": name, "offset": offset, "size": len(data)})

    ordered = sorted(parts, key=lambda p: p["offset"])
    for before, after in zip(ordered, ordered[1:], strict=False):
        if before["offset"] + before["size"] > after["offset"]:
            raise ImageError(f"{before['name']} overlaps {after['name']}")
    return bytes(image), parts


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--bootloader", type=Path, required=True)
    parser.add_argument("--partitions", type=Path, required=True)
    parser.add_argument("--boot-app0", type=Path, required=True, help="OTA-data initial image")
    parser.add_argument("--app", type=Path, required=True)
    parser.add_argument(
        "--filesystem",
        type=Path,
        help="file-system image for the SPIFFS/LittleFS data partition (default: left erased)",
    )
    parser.add_argument(
        "--nvs-u8",
        nargs=3,
        action="append",
        metavar=("NAMESPACE", "KEY", "VALUE"),
        help="write a one-byte setting into the NVS partition (repeatable)",
    )
    parser.add_argument(
        "--chip",
        choices=sorted(BOOTLOADER_OFFSETS),
        default="esp32",
        help="chip the image is for; sets the bootloader offset (default esp32)",
    )
    parser.add_argument("--size-mib", type=int, default=4, help="flash size (default 4)")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args(argv)
    nvs_settings: dict[str, dict[str, int]] = {}
    try:
        for namespace, key, value in args.nvs_u8 or []:
            nvs_settings.setdefault(namespace, {})[key] = int(value, 0)
    except ValueError as error:
        print(f"make_flash_image: --nvs-u8 value: {error}", file=sys.stderr)
        return 2
    try:
        image, parts = assemble(
            args.bootloader,
            args.partitions,
            args.boot_app0,
            args.app,
            args.size_mib << 20,
            BOOTLOADER_OFFSETS[args.chip],
            args.filesystem,
            nvs_settings or None,
        )
    except ImageError as error:
        print(f"make_flash_image: {error}", file=sys.stderr)
        return 2
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(image)
    print(json.dumps({"flash_size": len(image), "parts": parts}, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
