"""Tests for pinning the firmware's unpinned PlatformIO platform line."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[1]
SCRIPT = REPO_ROOT / "tools" / "pin_platform.py"
sys.path.insert(0, str(REPO_ROOT / "tools"))

from pin_platform import pin_platform  # noqa: E402

INI = """[esp32]
platform        = espressif32
framework       = arduino
"""


def test_the_single_line_is_pinned_and_nothing_else_changes():
    result = pin_platform(INI, "espressif32@8.0.0")
    assert result == INI.replace("= espressif32", "= espressif32@8.0.0")


def test_a_line_the_firmware_pinned_to_the_same_version_is_kept_as_it_is():
    pinned = INI.replace("= espressif32", "= espressif32 @ 8.0.0")
    assert pin_platform(pinned, "espressif32@8.0.0") == pinned


def test_a_line_the_firmware_pinned_to_another_version_is_an_error():
    with pytest.raises(ValueError, match=r"firmware pins espressif32@6\.9\.0"):
        pin_platform(INI.replace("espressif32", "espressif32@6.9.0"), "espressif32@8.0.0")


def test_a_trailing_comment_survives_pinning():
    text = "[esp32]\nplatform = espressif32   ; keep the core\n"
    assert pin_platform(text, "espressif32@8.0.0") == (
        "[esp32]\nplatform = espressif32@8.0.0   ; keep the core\n"
    )
    commented = "[esp32]\nplatform = espressif32 @ 8.0.0   ; 9.x drops a header\n"
    assert pin_platform(commented, "espressif32@8.0.0") == commented


def test_two_unpinned_lines_are_an_error():
    with pytest.raises(ValueError, match="found 2"):
        pin_platform(INI + "[other]\nplatform = espressif32\n", "espressif32@8.0.0")


def test_a_malformed_platform_is_refused():
    with pytest.raises(ValueError, match="must look like"):
        pin_platform(INI, "espressif32")


def test_command_line_writes_the_target(tmp_path):
    source, target = tmp_path / "in.ini", tmp_path / "out.ini"
    source.write_text(INI, encoding="utf-8")
    run = subprocess.run(
        [sys.executable, str(SCRIPT), str(source), str(target), "espressif32@8.0.0"],
        capture_output=True,
        text=True,
    )
    assert run.returncode == 0, run.stderr
    assert "espressif32@8.0.0" in target.read_text(encoding="utf-8")
    assert source.read_text(encoding="utf-8") == INI


def test_command_line_reports_a_missing_line(tmp_path):
    source = tmp_path / "in.ini"
    source.write_text("[env]\n", encoding="utf-8")
    run = subprocess.run(
        [sys.executable, str(SCRIPT), str(source), str(tmp_path / "o.ini"), "espressif32@8.0.0"],
        capture_output=True,
        text=True,
    )
    assert run.returncode == 2
    assert "found 0" in run.stderr
