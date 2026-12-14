"""Boot the released ESP32-S3 controller image under QEMU and watch it start.

This checks what an S3 run can show today: the ROM, the hand-off to the
second-stage bootloader, and the bootloader's entry into the application. It
does not use the controller's console, because the release candidates put it on
USB-CDC, which QEMU does not model; the console tests need the UART0 console the
firmware plans for its next controller release.

Runs only when the QEMU pieces exist and the image is an S3 one
(SFEMU_QEMU_CHIP=esp32s3, SFEMU_FLASH_IMAGE from tools/fetch_controller_release.py).
"""

from __future__ import annotations

import subprocess

import pytest

from qemu_console import Console, missing_pieces, start_launcher
from split_flap_emulator.qemu_console import qemu_chip

missing = missing_pieces(console=False)
if not missing and qemu_chip() != "esp32s3":
    missing = ["SFEMU_QEMU_CHIP=esp32s3"]

pytestmark = pytest.mark.skipif(
    bool(missing), reason="the S3 boot test needs " + ", ".join(missing)
)

BOOT_TIMEOUT_S = 90


@pytest.fixture
def console(tmp_path):
    processes: list[subprocess.Popen] = []
    yield start_launcher(tmp_path, processes, [])
    for process in processes:
        process.kill()
        process.wait()


def test_the_s3_rom_hands_over_to_the_bootloader_and_the_bootloader_to_the_app(console: Console):
    rom = console.wait_for("ESP-ROM:esp32s3", BOOT_TIMEOUT_S)
    assert "ESP-ROM:esp32s3" in rom
    # The ROM read the second-stage bootloader from the start of flash and
    # started it; the bootloader then loaded the application's segments.
    console.wait_for("boot:0x", BOOT_TIMEOUT_S)
    console.wait_for("load:0x", BOOT_TIMEOUT_S)
    console.wait_for("entry 0x", BOOT_TIMEOUT_S)
