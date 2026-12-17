"""The QEMU machine arguments for each supported controller chip."""

from pathlib import Path

import pytest

from split_flap_emulator.qemu_console import machine_arguments, qemu_chip
from split_flap_emulator.scenario import BackendError

FLASH = Path("/run/flash.bin")
PC_BIOS = Path("/src/pc-bios")


def test_the_esp32_arguments_are_the_ones_used_before_chips_existed():
    assert machine_arguments("esp32", FLASH, PC_BIOS) == [
        "-M",
        "esp32-picsimlab",
        "-L",
        str(PC_BIOS),
        "-drive",
        f"file={FLASH},if=mtd,format=raw",
        "-nographic",
        "-nic",
        "user,model=esp32_wifi,net=192.168.4.0/24",
        "-global",
        "driver=timer.esp32.timg,property=wdt_disable,value=true",
        "-global",
        "driver=esp32.gpio,property=strap_mode,value=0x12",
    ]


def test_the_esp32s3_uses_the_stock_machine_with_its_own_timer_group():
    arguments = machine_arguments("esp32s3", FLASH, PC_BIOS)
    assert arguments[:2] == ["-M", "esp32s3"]
    assert f"file={FLASH},if=mtd,format=raw" in arguments
    assert "driver=timer.esp32s3.timg,property=wdt_disable,value=true" in arguments
    # The S3 machine has neither the Wi-Fi model nor the ESP32 strap option.
    assert "-nic" not in arguments
    assert not any("esp32.gpio" in argument for argument in arguments)


def test_the_chip_comes_from_the_environment_and_defaults_to_the_esp32(monkeypatch):
    monkeypatch.delenv("SFEMU_QEMU_CHIP", raising=False)
    assert qemu_chip() == "esp32"
    monkeypatch.setenv("SFEMU_QEMU_CHIP", "esp32s3")
    assert qemu_chip() == "esp32s3"
    monkeypatch.setenv("SFEMU_QEMU_CHIP", "")
    assert qemu_chip() == "esp32"


def test_an_unknown_chip_is_an_error_naming_the_choices(monkeypatch):
    monkeypatch.setenv("SFEMU_QEMU_CHIP", "esp8266")
    with pytest.raises(BackendError, match="esp32s3"):
        qemu_chip()
    with pytest.raises(BackendError, match="no QEMU machine"):
        machine_arguments("esp8266", FLASH, PC_BIOS)


def test_the_esp32s3_console_is_the_only_serial_port_given():
    """The launcher binds the bus as the S3's second serial port and refuses a
    command line that does not give it exactly one, the console, first."""
    arguments = machine_arguments("esp32s3", FLASH, PC_BIOS)
    assert arguments.count("-serial") == 1
    assert arguments[arguments.index("-serial") + 1] == "mon:stdio"
    # The ESP32 machine's bus does not use a serial port, so it gives none.
    assert "-serial" not in machine_arguments("esp32", FLASH, PC_BIOS)


def test_missing_pieces_names_the_unset_variables_on_either_chip(monkeypatch):
    from split_flap_emulator.qemu_console import missing_pieces

    for name in ("SFEMU_QEMU_LAUNCHER", "SFEMU_QEMU_LIB", "SFEMU_QEMU_SRC", "SFEMU_FLASH_IMAGE"):
        monkeypatch.setenv(name, "set")
    for chip in ("esp32", "esp32s3"):
        monkeypatch.setenv("SFEMU_QEMU_CHIP", chip)
        assert missing_pieces() == []
    monkeypatch.delenv("SFEMU_QEMU_LIB")
    monkeypatch.delenv("SFEMU_MODULE", raising=False)
    assert missing_pieces("SFEMU_MODULE") == ["SFEMU_QEMU_LIB", "SFEMU_MODULE"]
