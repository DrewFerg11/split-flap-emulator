"""Native module processes under QEMU: enumerate, home and flap with three modules.

The launcher runs the real controller image and answers its RS-485 bus with
one ``sfemu-module`` process per module of a hardware description, lockstepped
to QEMU's virtual clock (qemu/README.md, "Native modules"). The console is the
controller's serial console, so the scenario is what a person would type.

Runs only when the QEMU pieces (see ``qemu_console``) and the module program
exist, so an ordinary ``pytest`` stays fast:

  SFEMU_MODULE  the sfemu-module executable (shims/module), built against a
                firmware tree that has the module hardware seam

CI builds the module from the pin in firmware.json. For a local run, CMake
uses the same pin by default or accepts a firmware tree with the seam via
``-DSFEMU_MODULE_FIRMWARE_DIR=...`` (shims/README.md).

The wall time of the scenario is printed (run with ``-s`` to see it) and kept
as a test property.
"""

from __future__ import annotations

import os
import re
import signal
import subprocess
import time
from pathlib import Path

import pytest

from qemu_console import Console, missing_pieces, start_launcher

pytestmark = pytest.mark.skipif(
    bool(missing_pieces("SFEMU_MODULE")),
    reason="native module test needs " + ", ".join(missing_pieces("SFEMU_MODULE")),
)

HARDWARE = Path(__file__).resolve().parent.parent / "qemu" / "tests" / "hardware-3.json"
UIDS = ("0102030405060708090a0b0c", "1112131415161718191a1b1c", "2122232425262728292a2b2c")
BOOT_TIMEOUT_S = 120
STEP_TIMEOUT_S = 180
# The controller prints a module's 96-bit UID as three little-endian words.
BANNER = "Split-flap controller (modules over RS-485)"


def printed_uid(hex_uid: str) -> str:
    raw = bytes.fromhex(hex_uid)
    words = [int.from_bytes(raw[i : i + 4], "little") for i in (0, 4, 8)]
    return "-".join(f"{word:08x}" for word in words)


def past_hall_edge(lines: list[str], address: int) -> int:
    """Counts a homing stopped past the hall edge, from the ``homed`` line."""
    for line in lines:
        match = re.match(rf"\[{address}\] homed: stopped ([+-]\d+) counts past the hall edge", line)
        if match:
            return int(match.group(1))
    raise AssertionError(f"no homed line for module {address}: {lines}")


def shown_flap(lines: list[str], address: int, flap: int) -> float:
    """The flap the module reports showing, from its ``at flap`` line."""
    for line in lines:
        match = re.match(rf"\[{address}\] at flap {flap}: showing ([\d.]+),", line)
        if match:
            return float(match.group(1))
    raise AssertionError(f"no 'at flap {flap}' line for module {address}: {lines}")


def module_processes() -> list[int]:
    """Process ids running the module program, by their command line."""
    program = os.environ["SFEMU_MODULE"]
    found = []
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        try:
            with open(f"/proc/{entry}/cmdline", "rb") as handle:
                argv0 = handle.read().split(b"\0")[0].decode(errors="replace")
        except OSError:
            continue
        if argv0 == program:
            found.append(int(entry))
    return found


def process_state(pid: int) -> str:
    try:
        with open(f"/proc/{pid}/stat") as handle:
            return handle.read().rsplit(")", 1)[1].split()[0]
    except OSError:
        return ""


@pytest.fixture
def native_console(tmp_path):
    """Start the launcher with the three-module hardware; returns (console, process)."""
    processes: list[subprocess.Popen] = []

    def start(*extra: str) -> tuple[Console, subprocess.Popen]:
        args = [
            "--native-modules",
            str(HARDWARE),
            "--module-bin",
            os.environ["SFEMU_MODULE"],
            *extra,
        ]
        console = start_launcher(tmp_path, processes, args)
        return console, processes[-1]

    yield start
    for process in processes:
        process.kill()
        process.wait()


def command(console: Console, text: str, expect: str, timeout: float = STEP_TIMEOUT_S) -> list[str]:
    """Send one console line and return the output up to the line with ``expect``."""
    first = len(console.transcript)
    console.send(text + "\n")
    console.wait_for(expect, timeout)
    return console.transcript[first:]


def test_enumerate_home_and_flap_with_three_native_modules(native_console, record_property):
    started = time.monotonic()
    console, _ = native_console()
    marks: dict[str, float] = {}

    console.wait_for(BANNER, BOOT_TIMEOUT_S)
    # The controller places the modules once by itself while it starts up.
    console.wait_for("selected module", STEP_TIMEOUT_S)
    marks["boot"] = time.monotonic() - started

    # enum: three modules, placed in chain order (the order of the hardware file).
    step = time.monotonic()
    lines = command(console, "enum", "3 modules placed")
    marks["enum"] = time.monotonic() - step
    placed = [line for line in lines if "position" in line]
    assert len(placed) == 3, lines
    for index, hex_uid in enumerate(UIDS):
        assert f"[{index + 1}] position {index} in its row" in placed[index], placed
        assert printed_uid(hex_uid) in placed[index], placed

    # home: every module finds its hall edge with the firmware's default duties
    # (slow 20 %, home 25 %): nothing is set first, as on a freshly built module.
    for address in (1, 2, 3):
        step = time.monotonic()
        lines = command(console, f"{address} home", f"[{address}] homed")
        marks[f"home {address}"] = time.monotonic() - step
        assert not any(f"[{address}] stopped" in line for line in lines), lines
        record_property(f"home_{address}_past_edge_counts", past_hall_edge(lines, address))

    # f <n>: every module turns its drum to the flap asked for and reports the move done.
    # Where the drum stops is recorded, not asserted: it stops well past the target
    # (qemu/README.md, "Finding: a flap move completes, but where the drum stops is
    # not accurate").
    for address, flap in ((1, 5), (2, 7), (3, 12)):
        step = time.monotonic()
        lines = command(console, f"{address} f {flap}", f"[{address}] at flap {flap}:")
        marks[f"flap {address}"] = time.monotonic() - step
        assert not any(f"[{address}] stopped" in line for line in lines), lines
        record_property(f"flap_{address}_showing", shown_flap(lines, address, flap))

    total = time.monotonic() - started
    report = ", ".join(f"{name} {seconds:.1f}s" for name, seconds in marks.items())
    print(f"\nnative scenario wall time: {total:.1f}s total ({report})")
    record_property("wall_seconds_total", round(total, 2))
    for name, seconds in marks.items():
        record_property(f"wall_seconds_{name.replace(' ', '_')}", round(seconds, 2))


def test_the_default_duties_start_the_drum_in_the_model(native_console):
    """The firmware's bench defaults (slow 20 %, home 25 %) break the drum away.

    The physical model (docs/module-model.md) sets break-away friction so that
    the slow duty, where every move and every homing starts, turns the drum
    from rest, as the bench modules do. With nothing set on the module, `home`
    ends homed rather than with a stall. When the model's friction or the
    firmware's defaults change, this test says so.
    """
    console, _ = native_console()
    console.wait_for(BANNER, BOOT_TIMEOUT_S)
    console.wait_for("selected module", STEP_TIMEOUT_S)
    lines = command(console, "1 home", "[1] homed", STEP_TIMEOUT_S)
    assert not any("STALL" in line for line in lines), lines
    assert any(line.startswith("[1] homed: stopped ") for line in lines), lines


def test_module_processes_are_reaped_when_the_launcher_exits(native_console):
    console, process = native_console()
    console.wait_for(BANNER, BOOT_TIMEOUT_S)
    console.wait_for("selected module", STEP_TIMEOUT_S)

    modules = module_processes()
    assert len(modules) == 3, modules
    assert all(process_state(pid) not in ("Z", "X") for pid in modules)

    # QEMU's own signal handling ends the run; the launcher then shuts the
    # modules down and reaps them before it exits.
    process.send_signal(signal.SIGTERM)
    process.wait(timeout=30)
    assert module_processes() == []


def test_module_processes_end_with_a_killed_launcher(native_console):
    console, process = native_console()
    console.wait_for(BANNER, BOOT_TIMEOUT_S)
    console.wait_for("selected module", STEP_TIMEOUT_S)
    assert len(module_processes()) == 3

    # No chance to clean up: the modules see their socket close and leave.
    process.kill()
    process.wait()
    deadline = time.monotonic() + 10
    while module_processes() and time.monotonic() < deadline:
        time.sleep(0.1)
    assert module_processes() == []
