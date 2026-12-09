"""Shared helpers for the tests that run the controller image under QEMU.

The environment names the pieces (``missing_pieces`` lists what is absent, so a
test can skip with a reason):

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

QEMU_PIECES = ("SFEMU_QEMU_LAUNCHER", "SFEMU_QEMU_LIB", "SFEMU_QEMU_SRC", "SFEMU_FLASH_IMAGE")


def missing_pieces(*extra: str) -> list[str]:
    """The environment variables (of the QEMU pieces plus ``extra``) that are unset."""
    return [name for name in (*QEMU_PIECES, *extra) if not os.environ.get(name)]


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


def start_launcher(
    tmp_path: Path, processes: list[subprocess.Popen], launcher_args: list[str]
) -> Console:
    """Start the launcher on a private copy of the controller image.

    ``launcher_args`` go before the ``--`` (``--modules N``, ``--native-modules
    FILE`` and so on). The process is appended to ``processes`` so the caller can
    kill it at teardown.
    """
    pc_bios = Path(os.environ["SFEMU_QEMU_SRC"]) / "pc-bios"
    # QEMU writes to the flash image (non-volatile storage), so each run boots
    # its own copy.
    flash = tmp_path / f"flash-{len(processes)}.bin"
    shutil.copyfile(os.environ["SFEMU_FLASH_IMAGE"], flash)
    command = [os.environ["SFEMU_QEMU_LAUNCHER"], "--lib", os.environ["SFEMU_QEMU_LIB"]]
    command += launcher_args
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
