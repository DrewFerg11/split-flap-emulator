"""Launch a QEMU controller and communicate through its serial console.

The environment names the pieces (``missing_pieces`` lists what is absent, so a
test can skip with a reason):

  SFEMU_QEMU_LAUNCHER  the launcher executable (qemu/launcher.c)
  SFEMU_QEMU_LIB       libqemu-xtensa.so
  SFEMU_QEMU_SRC       the pinned QEMU source tree (its pc-bios holds the ROMs)
  SFEMU_FLASH_IMAGE    the flash image (tools/make_flash_image.py)
  SFEMU_QEMU_CHIP      the controller's chip: ``esp32`` (the default) or ``esp32s3``

The console is UART0, the serial port of the ``esp32-picsimlab`` machine, wired
to the process's stdio, exactly as a person at the controller's serial monitor
would see it. The ESP32-S3's stock machine has no pin or UART callbacks for
the launcher to attach to, and an S3 controller's own console is USB-CDC, which
QEMU does not model; an S3 boot shows its ROM and start-up output on UART0.
"""

from __future__ import annotations

import os
import queue
import shutil
import socket
import subprocess
import threading
import time
from contextlib import contextmanager
from pathlib import Path
from typing import NamedTuple

from split_flap_emulator.scenario import BackendError, Drum, ScenarioFailure

QEMU_PIECES = ("SFEMU_QEMU_LAUNCHER", "SFEMU_QEMU_LIB", "SFEMU_QEMU_SRC", "SFEMU_FLASH_IMAGE")


CHIPS = ("esp32", "esp32s3")


def qemu_chip() -> str:
    """The chip of the controller image, from ``SFEMU_QEMU_CHIP`` (default ``esp32``)."""
    chip = os.environ.get("SFEMU_QEMU_CHIP") or "esp32"
    if chip not in CHIPS:
        raise BackendError(f"SFEMU_QEMU_CHIP is {chip!r}; expected one of {', '.join(CHIPS)}")
    return chip


def machine_arguments(chip: str, flash: Path, pc_bios: Path) -> list[str]:
    """The QEMU arguments that select the machine for ``chip`` and attach its flash."""
    common = ["-L", str(pc_bios), "-drive", f"file={flash},if=mtd,format=raw", "-nographic"]
    if chip == "esp32":
        return [
            "-M",
            "esp32-picsimlab",
            *common,
            "-nic",
            "user,model=esp32_wifi,net=192.168.4.0/24",
            "-global",
            "driver=timer.esp32.timg,property=wdt_disable,value=true",
            "-global",
            "driver=esp32.gpio,property=strap_mode,value=0x12",
        ]
    if chip == "esp32s3":
        return [
            "-M",
            "esp32s3",
            *common,
            "-global",
            "driver=timer.esp32s3.timg,property=wdt_disable,value=true",
        ]
    raise BackendError(f"no QEMU machine for chip {chip!r}")


CONSOLE_UNAVAILABLE = "an ESP32 controller (an S3 image has no console on UART0 yet)"


def missing_pieces(*extra: str, console: bool = True) -> list[str]:
    """What a QEMU test lacks: the unset environment variables (of the QEMU pieces
    plus ``extra``), and, when the test drives the controller's console
    (``console``), a chip that has one on UART0. A test that only watches the boot
    passes ``console=False``.
    """
    missing = [name for name in (*QEMU_PIECES, *extra) if not os.environ.get(name)]
    if console and qemu_chip() != "esp32":
        missing.append(CONSOLE_UNAVAILABLE)
    return missing


class Console:
    """The guest's serial console: lines out, text in."""

    def __init__(self, process: subprocess.Popen):
        self.process = process
        self.lines: queue.Queue[str | None] = queue.Queue()
        self.closed = False
        self.transcript: list[str] = []
        self.output: list[str] = []
        self.reader = threading.Thread(target=self._pump, daemon=True)
        self.reader.start()

    def _pump(self) -> None:
        assert self.process.stdout is not None
        for raw in self.process.stdout:
            line = raw.decode("utf-8", errors="replace").rstrip("\r\n")
            self.output.append(line)
            self.lines.put(line)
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


def start_launcher(
    flash: Path, launcher_args: list[str], *, pass_fds: tuple[int, ...] = (), realtime: bool = False
) -> Console:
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
    command += ["--", *machine_arguments(qemu_chip(), flash, pc_bios)]
    if realtime:
        command += ["-icount", "shift=3,align=on,sleep=on"]
    process = subprocess.Popen(
        command,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        pass_fds=pass_fds,
    )
    return Console(process)


class Observation(NamedTuple):
    time_ns: int
    quiet_ns: int
    flaps: int
    microflaps: int
    generation: int


class BusObservation(NamedTuple):
    delivered: int
    collisions: int


class ModelTransport:
    """Serial commands and model observations travel on separate channels."""

    def __init__(self, console: Console, control: socket.socket):
        self.console = console
        self.control = control

    def _request(self, command: str, deadline: float) -> list[str]:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise ScenarioFailure(f"timed out waiting for the model ({command})")
        self.control.settimeout(remaining)
        self.control.send(command.encode("ascii"))
        while (remaining := deadline - time.monotonic()) > 0:
            self.control.settimeout(min(remaining, 0.25))
            try:
                fields = self.control.recv(128).decode("ascii").split()
            except TimeoutError:
                if self.console.process.poll() is not None:
                    raise BackendError("controller exited while waiting for model state") from None
                continue
            if not fields or fields[0] != "ok":
                raise BackendError(f"model rejected {command!r}: {' '.join(fields[1:])}")
            return fields[1:]
        raise ScenarioFailure(f"timed out waiting for the model ({command})")

    def _state(self, deadline: float, module: int = 0) -> Observation:
        if not 0 <= module <= 1024:
            raise BackendError(f"module {module} is outside the supported hardware range")
        fields = self._request(f"state {module}", deadline)
        try:
            return Observation(*map(int, fields))
        except (TypeError, ValueError) as exc:
            raise BackendError("controller returned malformed model state") from exc

    def observe(self, timeout_s: float, module: int = 0) -> Observation:
        """Read the current clock and idle duration, with an optional module snapshot."""
        return self._state(time.monotonic() + timeout_s, module)

    def now_ms(self, timeout_s: float) -> int:
        """The simulated clock, in whole milliseconds."""
        return self.observe(timeout_s).time_ns // 1_000_000

    def observe_bus(self, timeout_s: float) -> BusObservation:
        """Read the cumulative on-wire byte and collision group counts."""
        fields = self._request("bus", time.monotonic() + timeout_s)
        try:
            return BusObservation(*map(int, fields))
        except (TypeError, ValueError) as exc:
            raise BackendError("controller returned malformed bus counters") from exc

    def send(self, command: str) -> None:
        self.console.send(command + "\n")

    def receive(self, timeout_s: float) -> str | None:
        return self.console.receive(timeout_s)

    def advance(self, duration_ms: int, timeout_s: float) -> None:
        deadline = time.monotonic() + timeout_s
        target = self._state(deadline).time_ns + duration_ms * 1_000_000
        while self._state(deadline).time_ns < target:
            time.sleep(0.001)

    def wait_settled(self, quiet_ms: int, timeout_s: float) -> None:
        deadline = time.monotonic() + timeout_s
        while self._state(deadline).quiet_ns < quiet_ms * 1_000_000:
            time.sleep(0.001)

    def drum(self, module: int, timeout_s: float) -> Drum:
        deadline = time.monotonic() + timeout_s
        while True:
            state = self._state(deadline, module)
            if state.flaps:
                return Drum(state.microflaps / 1_000_000, state.flaps)
            time.sleep(0.001)

    def schedule_fault(
        self, module: int, kind: str, at_ms: int, timeout_s: float, duration_ms: int | None = None
    ) -> None:
        if kind not in {
            "reset",
            "power_loss",
            "brownout",
            "hall_stuck_high",
            "hall_stuck_low",
            "hall_restore",
            "motor_jam",
            "motor_restore",
            "motor_dead",
        }:
            raise BackendError(f"scenario fault {kind!r} is unavailable")
        if not 1 <= module <= 1024:
            raise BackendError(f"module {module} is outside the supported hardware range")
        if kind in {"power_loss", "brownout"}:
            if duration_ms is None:
                raise BackendError(f"scenario fault {kind!r} needs a duration")
            command = f"power {module} {at_ms * 1_000_000} {duration_ms * 1_000_000}"
        elif kind == "reset":
            command = f"reset {module} {at_ms * 1_000_000}"
        else:
            command = f"fault {module} {at_ms * 1_000_000} {kind}"
        self._request(command, time.monotonic() + timeout_s)

    def set_bus_noise(
        self, seed: int, drop_ppm: int, duplicate_ppm: int, bit_flip_ppm: int, timeout_s: float
    ) -> None:
        self._request(
            f"noise {seed} {drop_ppm} {duplicate_ppm} {bit_flip_ppm}", time.monotonic() + timeout_s
        )


@contextmanager
def _controlled(start):
    """Give the child a private model socket and reap it on exit."""
    host, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
    with host, child:
        console = start(child.fileno())
        child.close()
        try:
            yield ModelTransport(console, host)
        finally:
            process = console.process
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
            console.reader.join(timeout=2)
            for pipe in (process.stdin, process.stdout):
                if pipe is not None:
                    pipe.close()


def launch_scenario(hardware: Path, flash: Path, seed: int = 1, *, realtime: bool = False):
    """Boot the QEMU controller with native modules."""
    if missing := missing_pieces():
        raise BackendError(f"QEMU requires {', '.join(missing)}")
    return _controlled(
        lambda fd: start_launcher(
            flash,
            [
                "--native-modules",
                str(hardware),
                "--module-seed",
                str(seed),
                "--scenario-fd",
                str(fd),
            ],
            pass_fds=(fd,),
            realtime=realtime,
        )
    )


def native_programs() -> tuple[str, str]:
    """Read executable paths for the cooperative wall."""
    wall = os.environ.get("SFEMU_NATIVE_WALL")
    module = os.environ.get("SFEMU_MODULE")
    if not wall or not module:
        raise BackendError(
            "native controller execution is unavailable; set SFEMU_NATIVE_WALL and SFEMU_MODULE"
        )
    return wall, module


def launch_native(hardware: Path, settings: Path, seed: int, *, realtime: bool = False):
    """Start the cooperative controller and its module children."""
    wall, module = native_programs()

    def start(fd: int) -> Console:
        command = [
            wall,
            str(hardware),
            module,
            str(seed),
            str(settings),
            str(fd),
            "realtime" if realtime else "max",
        ]
        return Console(
            subprocess.Popen(
                command,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                pass_fds=(fd,),
            )
        )

    return _controlled(start)
