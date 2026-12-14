"""Tests for the NVS partition writer."""

from __future__ import annotations

import hashlib
import struct
import sys
import zlib
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO_ROOT / "tools"))

import make_nvs  # noqa: E402

# Espressif's generator (esp-idf-nvs-partition-gen) writes these exact bytes for
# the namespace sfnet with radio_off = 1 in a 0x5000-byte partition.
RADIO_OFF_SHA256 = "0c54f4c26b7ef51b585f9a2f41119ad3c20f7b3de0a513edfa09b7021120953b"


def crc(data: bytes) -> int:
    return zlib.crc32(data, 0xFFFFFFFF)


def read_back(partition: bytes) -> dict[str, dict[str, int]]:
    """Read the first page the way NVS does: check every CRC and state bit."""
    page = partition[: make_nvs.PAGE_SIZE]
    state, sequence, version = struct.unpack_from("<IIB", page)
    assert state == make_nvs.PAGE_ACTIVE and version == make_nvs.VERSION_2
    assert struct.unpack_from("<I", page, 28)[0] == crc(page[4:28])
    bitmap = page[32:64]
    names: dict[int, str] = {}
    found: dict[str, dict[str, int]] = {}
    for i in range(make_nvs.ENTRIES_PER_PAGE):
        written = (bitmap[i // 4] >> (2 * (i % 4))) & 3
        item = page[64 + 32 * i : 96 + 32 * i]
        if written == 3:
            assert item == b"\xff" * 32, "an entry marked empty holds data"
            continue
        assert written == 2
        index, kind, span, chunk = item[:4]
        assert (kind, span, chunk) == (make_nvs.TYPE_U8, 1, 0xFF)
        assert struct.unpack_from("<I", item, 4)[0] == crc(item[:4] + item[8:])
        key = item[8:24].split(b"\0")[0].decode()
        assert item[24 + 1 : 32] == b"\xff" * 7
        if index == make_nvs.NAMESPACE_INDEX:
            names[item[24]] = key
            found[key] = {}
        else:
            found[names[index]][key] = item[24]
    return found


def test_the_radio_off_setting_is_byte_identical_to_espressifs_generator():
    partition = make_nvs.nvs_u8_partition({"sfnet": {"radio_off": 1}}, 0x5000)
    assert len(partition) == 0x5000
    assert hashlib.sha256(partition).hexdigest() == RADIO_OFF_SHA256


def test_what_is_written_reads_back_and_the_rest_is_erased():
    settings = {"sfnet": {"radio_off": 1, "other": 255}, "second": {"x": 0}}
    partition = make_nvs.nvs_u8_partition(settings, 0x5000)
    assert read_back(partition) == settings
    assert partition[make_nvs.PAGE_SIZE :] == b"\xff" * (0x5000 - make_nvs.PAGE_SIZE)


@pytest.mark.parametrize(
    ("settings", "size"),
    [
        ({}, 0x5000),
        ({"sfnet": {"radio_off": 256}}, 0x5000),
        ({"sfnet": {"radio_off": -1}}, 0x5000),
        ({"": {"radio_off": 1}}, 0x5000),
        ({"sfnet": {"a" * 16: 1}}, 0x5000),
        ({"sfnet": {"clé": 1}}, 0x5000),
        ({"sfnet": {"radio_off": 1}}, 0x1000),
        ({"sfnet": {"radio_off": 1}}, 0x2800),
        ({"sfnet": {f"k{i}": 1 for i in range(126)}}, 0x5000),
    ],
)
def test_input_that_cannot_be_written_is_refused(settings, size):
    with pytest.raises(make_nvs.NvsError):
        make_nvs.nvs_u8_partition(settings, size)


def test_the_command_line_writes_the_file_and_refuses_a_bad_value(tmp_path, capsys):
    out = tmp_path / "nvs.bin"
    assert make_nvs.main([str(out), "--u8", "sfnet", "radio_off", "1"]) == 0
    assert hashlib.sha256(out.read_bytes()).hexdigest() == RADIO_OFF_SHA256
    assert make_nvs.main([str(out), "--u8", "sfnet", "radio_off", "300"]) == 2
    assert make_nvs.main([str(out), "--u8", "sfnet", "radio_off", "on"]) == 2
    assert "make_nvs:" in capsys.readouterr().err
