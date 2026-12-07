"""Boot the released controller image under QEMU and check its console.

Runs only when the QEMU pieces exist, so an ordinary ``pytest`` stays fast. The
environment names them:

  SFEMU_QEMU_LAUNCHER  the launcher executable (qemu/launcher.c)
  SFEMU_QEMU_LIB       libqemu-xtensa.so
  SFEMU_QEMU_SRC       the pinned QEMU source tree (its pc-bios holds the ROMs)
  SFEMU_FLASH_IMAGE    the 4 MiB flash image (tools/make_flash_image.py)

The console is UART0, the serial port of the ``esp32-picsimlab`` machine, wired
to the process's stdio, exactly as a person at the controller's serial monitor
would see it.
"""

from __future__ import annotations

import os
import queue
import shutil
import subprocess
import threading
import time
from pathlib import Path

import pytest

NAMES = ("SFEMU_QEMU_LAUNCHER", "SFEMU_QEMU_LIB", "SFEMU_QEMU_SRC", "SFEMU_FLASH_IMAGE")

pytestmark = pytest.mark.skipif(
    any(not os.environ.get(name) for name in NAMES),
    reason="QEMU boot test needs " + ", ".join(NAMES),
)

BOOT_TIMEOUT_S = 90
HELP_TIMEOUT_S = 30
BUS_TIMEOUT_S = 120
BANNER = "Split-flap controller (modules over RS-485)"


class Console:
    """The guest's serial console: timestamped lines out, text in."""

    def __init__(self, process: subprocess.Popen):
        self.process = process
        self.lines: queue.Queue[str] = queue.Queue()
        self.transcript: list[str] = []
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self) -> None:
        assert self.process.stdout is not None
        for raw in self.process.stdout:
            self.lines.put(raw.decode("utf-8", errors="replace").rstrip("\r\n"))
        self.lines.put("")  # sentinel: stream closed

    def wait_for(self, text: str, timeout: float) -> str:
        """Return the first line containing ``text``, or fail with the transcript."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                line = self.lines.get(timeout=0.5)
            except queue.Empty:
                continue
            self.transcript.append(line)
            if text in line:
                return line
            if self.process.poll() is not None and self.lines.empty():
                break
        tail = "\n".join(self.transcript[-30:])
        raise AssertionError(f"did not see {text!r} within {timeout}s; console tail:\n{tail}")

    def send(self, text: str) -> None:
        assert self.process.stdin is not None
        self.process.stdin.write(text.encode())
        self.process.stdin.flush()


@pytest.fixture
def start_console(tmp_path):
    """Start the launcher on the controller image; returns a console factory.

    ``modules`` attaches that many stand-in modules to the bus (the launcher's
    --modules option); zero leaves the bus unattached.
    """
    processes: list[subprocess.Popen] = []
    pc_bios = Path(os.environ["SFEMU_QEMU_SRC"]) / "pc-bios"

    def start(modules: int = 0) -> Console:
        # QEMU writes to the flash image (non-volatile storage), so each run
        # boots its own copy.
        flash = tmp_path / f"flash-{len(processes)}.bin"
        shutil.copyfile(os.environ["SFEMU_FLASH_IMAGE"], flash)
        command = [os.environ["SFEMU_QEMU_LAUNCHER"], "--lib", os.environ["SFEMU_QEMU_LIB"]]
        if modules:
            command += ["--modules", str(modules)]
        command += [
            "--",
            "-M",
            "esp32-picsimlab",
            "-L",
            str(pc_bios),
            "-drive",
            f"file={flash},if=mtd,format=raw",
            "-nographic",
            "-nic",
            "user,model=esp32_wifi,net=192.168.4.0/24",
            "-global",
            "driver=timer.esp32.timg,property=wdt_disable,value=true",
            "-global",
            "driver=esp32.gpio,property=strap_mode,value=0x12",
        ]
        process = subprocess.Popen(
            command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT
        )
        processes.append(process)
        return Console(process)

    yield start
    for process in processes:
        process.kill()
        process.wait()


def test_controller_boots_and_answers_help(start_console):
    console = start_console()
    banner = console.wait_for(BANNER, BOOT_TIMEOUT_S)
    assert "? for commands" in banner
    console.send("?\n")
    console.wait_for("Split-flap controller - modules over RS-485", HELP_TIMEOUT_S)
    console.wait_for("STOP ALL", HELP_TIMEOUT_S)


def test_console_commands_reach_the_modules_and_replies_return(start_console):
    """enum places the stand-in modules over the ENUM chain and scan finds them."""
    modules = 3
    console = start_console(modules)
    console.wait_for(BANNER, BOOT_TIMEOUT_S)
    console.send("enum\n")
    console.wait_for(f"{modules} modules placed", BUS_TIMEOUT_S)
    console.send("scan 5\n")
    console.wait_for(f"{modules} modules found", BUS_TIMEOUT_S)
