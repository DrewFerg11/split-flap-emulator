"""Launch a QEMU controller and communicate through its serial console.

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
from contextlib import contextmanager
from pathlib import Path

from split_flap_emulator.scenario import BackendError, Drum

QEMU_PIECES = ("SFEMU_QEMU_LAUNCHER", "SFEMU_QEMU_LIB", "SFEMU_QEMU_SRC", "SFEMU_FLASH_IMAGE")


def missing_pieces(*extra: str) -> list[str]:
    """The environment variables (of the QEMU pieces plus ``extra``) that are unset."""
    return [name for name in (*QEMU_PIECES, *extra) if not os.environ.get(name)]


class Console:
    """The guest's serial console: lines out, text in."""

    def __init__(self, process: subprocess.Popen):
        self.process = process
        self.lines: queue.Queue[str | None] = queue.Queue()
        self.closed = False
        self.transcript: list[str] = []
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self) -> None:
        assert self.process.stdout is not None
        for raw in self.process.stdout:
            self.lines.put(raw.decode("utf-8", errors="replace").rstrip("\r\n"))
        self.lines.put(None)

    def receive(self, timeout_s: float) -> str | None:
        if self.closed:
            raise BackendError("QEMU console closed")
        try:
            line = self.lines.get(timeout=timeout_s)
        except queue.Empty:
            return None
        if line is None:
            self.closed = True
            raise BackendError("QEMU console closed")
        return line

    def wait_for(self, text: str, timeout: float) -> str:
        """Return the first line containing ``text``, or fail with the transcript."""
        deadline = time.monotonic() + timeout
        while (remaining := deadline - time.monotonic()) > 0:
            line = self.receive(remaining)
            if line is None:
                break
            self.transcript.append(line)
            if text in line:
                return line
        tail = "\n".join(self.transcript[-30:])
        raise AssertionError(f"did not see {text!r} within {timeout}s; console tail:\n{tail}")

    def send(self, text: str) -> None:
        assert self.process.stdin is not None
        self.process.stdin.write(text.encode())
        self.process.stdin.flush()


def start_launcher(flash: Path, launcher_args: list[str]) -> Console:
    """Start the launcher on a private copy of the controller image.

    ``launcher_args`` go before the ``--`` (``--modules N``, ``--native-modules
    FILE`` and so on). The caller owns the process and the writable flash copy.
    """
    pc_bios = Path(os.environ["SFEMU_QEMU_SRC"]) / "pc-bios"
    # QEMU writes to the flash image (non-volatile storage), so each run boots
    # its own copy.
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
    return Console(process)


class QemuTransport:
    """Scenario operations currently available through the QEMU serial console."""

    def __init__(self, console: Console):
        self.console = console

    def send(self, command: str) -> None:
        self.console.send(command + "\n")

    def receive(self, timeout_s: float) -> str | None:
        return self.console.receive(timeout_s)

    def advance(self, duration_ms: int, timeout_s: float) -> None:
        raise BackendError("virtual-clock control is unavailable through the QEMU console")

    def wait_settled(self, quiet_ms: int, timeout_s: float) -> None:
        raise BackendError("bus and module idle state are unavailable through the QEMU console")

    def drum(self, module: int, timeout_s: float) -> Drum:
        raise BackendError("physical drum state is unavailable through the QEMU console")

    def schedule_fault(self, module: int, kind: str, at_ms: int, timeout_s: float) -> None:
        raise BackendError("fault scheduling is unavailable through the QEMU console")


@contextmanager
def launch_scenario(hardware: Path, flash: Path, seed: int = 1):
    """Run QEMU with native modules and clean up the launcher on every exit path."""
    missing = missing_pieces()
    if missing:
        raise BackendError(f"QEMU requires {', '.join(missing)}")
    console = start_launcher(flash, ["--native-modules", str(hardware), "--module-seed", str(seed)])
    try:
        yield QemuTransport(console)
    finally:
        process = console.process
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        for pipe in (process.stdin, process.stdout):
            if pipe is not None:
                pipe.close()
