#!/usr/bin/env python3
"""Write an ESP-IDF NVS partition holding one-byte settings (plan step P11.1).

The controller firmware reads ``radio_off`` (a ``u8``) from the namespace
``sfnet`` before it starts its network task; 1 keeps the radio off, which the
emulated chip needs (docs/spikes/s3-qemu-observation.md). The flash image
builder puts the result in the partition table's ``nvs`` partition.

This writes only what that needs: ``u8`` values in any number of namespaces,
all in the first page. The layout is NVS format version 2:

* a page is 4096 bytes: a 32-byte header, a 32-byte entry-state bitmap (two
  bits per entry; ``11`` empty, ``10`` written) and 126 entries of 32 bytes;
* the header holds the page state, its sequence number, the format version and a
  CRC-32 of those fields;
* an entry holds the namespace index, a type, its span in entries, a chunk
  index, a CRC-32 over the entry, a 16-byte key and 8 bytes of data; a namespace
  is itself an entry (index 0) whose data is the index it assigns;
* the CRC-32s start from 0xFFFFFFFF, which is what ``zlib.crc32`` does when it is
  given that as its starting value.

The remaining pages are left erased. tests/test_make_nvs.py reads the result back
independently and, when Espressif's generator is installed, checks the bytes
against it.

Usage: make_nvs.py OUT.bin --u8 NAMESPACE KEY VALUE [--u8 ...] [--size 0x5000]
"""

from __future__ import annotations

import argparse
import struct
import sys
import zlib
from pathlib import Path

PAGE_SIZE = 4096
HEADER_SIZE = 32
ENTRY_SIZE = 32
ENTRIES_PER_PAGE = 126
PAGE_ACTIVE = 0xFFFFFFFE
VERSION_2 = 0xFE
TYPE_U8 = 0x01
NAMESPACE_INDEX = 0x00
MAX_NAME = 15  # the key field is 16 bytes including the terminator


class NvsError(Exception):
    pass


def _crc(data: bytes) -> int:
    return zlib.crc32(data, 0xFFFFFFFF)


def _name(name: str, what: str) -> bytes:
    raw = name.encode("ascii", errors="strict") if name.isascii() else b""
    if not raw or len(raw) > MAX_NAME:
        raise NvsError(f"{what} '{name}' must be 1 to {MAX_NAME} ASCII characters")
    return raw.ljust(16, b"\x00")


def _entry(namespace_index: int, entry_type: int, key: bytes, value: int) -> bytes:
    head = struct.pack("<BBBB", namespace_index, entry_type, 1, 0xFF)
    data = bytes([value]) + b"\xff" * 7
    return head + struct.pack("<I", _crc(head + key + data)) + key + data


def nvs_u8_partition(settings: dict[str, dict[str, int]], size: int = 0x5000) -> bytes:
    """An NVS partition of ``size`` bytes holding ``{namespace: {key: u8}}``."""
    if size < 2 * PAGE_SIZE or size % PAGE_SIZE:
        raise NvsError("an NVS partition is a whole number of pages, and at least two")
    entries: list[bytes] = []
    for index, (namespace, keys) in enumerate(settings.items(), start=1):
        if index > 0xFE:
            raise NvsError("too many namespaces")
        entries.append(_entry(NAMESPACE_INDEX, TYPE_U8, _name(namespace, "namespace"), index))
        for key, value in keys.items():
            if not 0 <= value <= 0xFF:
                raise NvsError(f"'{key}' is {value}; a u8 is 0 to 255")
            entries.append(_entry(index, TYPE_U8, _name(key, "key"), value))
    if not entries:
        raise NvsError("nothing to write")
    if len(entries) > ENTRIES_PER_PAGE:
        raise NvsError(f"{len(entries)} entries do not fit in one page ({ENTRIES_PER_PAGE})")

    sequence_and_version = struct.pack("<IB", 0, VERSION_2) + b"\xff" * 19
    header = struct.pack("<I", PAGE_ACTIVE) + sequence_and_version
    header += struct.pack("<I", _crc(sequence_and_version))
    # Two bits per entry, 11 empty and 10 written, packed from the low bits up.
    bitmap = bytearray(b"\xff" * 32)
    for i in range(len(entries)):
        bitmap[i // 4] &= ~(1 << (2 * (i % 4) + 0)) & 0xFF
    body = b"".join(entries).ljust(ENTRIES_PER_PAGE * ENTRY_SIZE, b"\xff")
    page = header + bytes(bitmap) + body
    assert len(page) == PAGE_SIZE
    return page + b"\xff" * (size - PAGE_SIZE)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("out", type=Path)
    parser.add_argument(
        "--u8",
        nargs=3,
        action="append",
        metavar=("NAMESPACE", "KEY", "VALUE"),
        required=True,
    )
    parser.add_argument("--size", type=lambda text: int(text, 0), default=0x5000)
    args = parser.parse_args(argv)
    settings: dict[str, dict[str, int]] = {}
    try:
        for namespace, key, value in args.u8:
            settings.setdefault(namespace, {})[key] = int(value, 0)
        args.out.write_bytes(nvs_u8_partition(settings, args.size))
    except (NvsError, ValueError) as error:
        print(f"make_nvs: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
