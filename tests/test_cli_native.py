"""Verify the cooperative controller can run a YAML wall and produce artifacts."""

import json
import os
import re
from pathlib import Path

import pytest

from split_flap_emulator import cli
from split_flap_emulator.qemu_console import launch_native
from split_flap_emulator.scenario import Executor, Scenario, Step

ROOT = Path(__file__).resolve().parents[1]


pytestmark = pytest.mark.skipif(
    not all(
        os.environ.get(key)
        for key in (
            "SFEMU_NATIVE_WALL",
            "SFEMU_MODULE",
            "SFEMU_NATIVE_BUILD_INFO",
        )
    ),
    reason="needs a cooperative controller build, module executable and build identity",
)


@pytest.mark.parametrize(
    ("scenario", "hardware", "expected"),
    [
        ("three-modules", "three-modules", "[3] at flap 12:"),
        ("mixed-wall-enumeration", "mixed-sizes", "3 modules placed"),
        ("stall-and-recover", "three-modules", "[1] stopped: STALL"),
        ("calibrate-module", "three-modules", "so this is now flap 0 (saved)"),
        ("bus-timeouts-and-recovery", "three-modules", "[1] no reply"),
        ("self-test", "self-test", "[3] test FAIL: no encoder counts"),
    ],
)
def test_native_yaml_wall(tmp_path, scenario, hardware, expected):
    output = tmp_path / "run"
    assert (
        cli.main(
            [
                "run",
                str(ROOT / "scenarios" / f"{scenario}.yaml"),
                "--hardware",
                str(ROOT / "hardware" / f"{hardware}.yaml"),
                "--mode",
                "native",
                "--out",
                str(output),
                "--build-info",
                os.environ["SFEMU_NATIVE_BUILD_INFO"],
            ]
        )
        == 0
    )
    report = json.loads((output / "report.json").read_text())
    assert report["mode"] == "native" and report["status"] == "passed"
    state = json.loads((output / "state.json").read_text())
    assert [m["module"] for m in state["modules"]] == [1, 2, 3]
    assert expected in (output / "console.log").read_text()


def test_ping_retries_after_a_dropped_request_byte(tmp_path):
    hardware = ROOT / "qemu" / "tests" / "hardware-3.json"
    with launch_native(hardware, tmp_path / "settings", 1) as transport:
        executor = Executor(transport)
        executor.run(Scenario("Wait for startup", (Step("wait_for", "selected module"),)))

        ping = Scenario("Ping module 1", (Step("send", "1 ping"), Step("wait_for", "[1] fw")))
        before = transport.observe_bus(10).delivered
        executor.run(ping)
        clean_bytes = transport.observe_bus(10).delivered - before

        # The seeded drop stream removes one byte from module 1's first
        # request and keeps every byte of the retry and reply.
        transport.set_bus_noise(35, 10_000, 0, 0, 10)
        before = transport.observe_bus(10).delivered
        executor.run(ping)
        assert transport.observe_bus(10).delivered - before == clean_bytes + 6


def test_discovery_retries_after_bus_clashes(tmp_path):
    hardware = tmp_path / "hardware.json"
    # With 21 eligible rows and eight slots, the discover round begins with
    # more contenders than can reply without collisions.
    modules = [
        {
            "row": row,
            "counts_per_revolution": 10856,
            "hall_offset_degrees": -2,
            "backlash_degrees": 0.5,
        }
        for row in range(21)
    ]
    hardware.write_text(json.dumps({"schema": 1, "rows": len(modules), "modules": modules}))
    with launch_native(hardware, tmp_path / "settings", 1) as transport:
        executor = Executor(transport)
        executor.run(Scenario("Wait for startup", (Step("wait_for", "selected module"),)))
        before = transport.observe_bus(10).collisions
        executor.run(
            Scenario(
                "Place all rows", (Step("send", "enum"), Step("wait_for", "21 modules placed"))
            )
        )
        assert transport.observe_bus(10).collisions - before > 1


def test_reset_restores_saved_setting(tmp_path):
    hardware = ROOT / "qemu" / "tests" / "hardware-3.json"
    with launch_native(hardware, tmp_path / "settings", 1) as transport:
        executor = Executor(transport)
        executor.run(
            Scenario(
                "Save a non-default duty",
                (
                    Step("wait_for", "selected module"),
                    Step("send", "1 set slow 24"),
                    Step("wait_for", "[1] saved"),
                ),
            )
        )
        before = transport.observe(10, module=1)
        reset_at = before.time_ns // 1_000_000 + 2_000
        executor.run(
            Scenario(
                "Reset and confirm the saved duty",
                (
                    Step("inject_fault", {"module": 1, "kind": "reset", "at_ms": reset_at}),
                    Step("advance", 2_050),
                    Step("send", "enum"),
                    Step("wait_for", "3 modules placed"),
                    Step("send", "1 s"),
                    Step("wait_for", "[1] idle"),
                    Step("send", "1 cfg"),
                    Step("wait_for", "slow"),
                ),
            )
        )
        assert transport.observe(10, module=1).generation == before.generation + 1
        assert re.search(r"^\s+slow\s+24\s", "\n".join(executor.transcript), re.MULTILINE)


@pytest.mark.parametrize(
    ("kind", "restore", "verdict"),
    [
        ("hall_stuck_high", "hall_restore", "NO HALL EDGE"),
        ("hall_stuck_low", "hall_restore", "NO HALL EDGE"),
        ("hall_noisy", "hall_restore", "HALL NOISY"),
        ("motor_jam", "motor_restore", "OVERCURRENT"),
        ("motor_dead", "motor_restore", "STALL"),
    ],
)
def test_scheduled_sensor_or_motor_fault(tmp_path, kind, restore, verdict):
    hardware = ROOT / "qemu" / "tests" / "hardware-3.json"
    with launch_native(hardware, tmp_path / "settings", 1) as transport:
        executor = Executor(transport)
        executor.run(
            Scenario(
                "Prepare the module",
                (
                    Step("wait_for", "selected module"),
                    Step("send", "1 set ilim 600"),
                    Step("wait_for", "[1] saved"),
                ),
            )
        )

        def inject(name):
            at_ms = transport.observe(10).time_ns // 1_000_000 + 1_000
            return Step("inject_fault", {"module": 1, "kind": name, "at_ms": at_ms})

        executor.run(
            Scenario(
                "Apply the fault and read the verdict",
                (
                    inject(kind),
                    # The fault is due a second from now. The firmware's noise
                    # guard counts hall edges over whole seconds, so a chattering
                    # sensor is only known to be noisy after a full second of it,
                    # up to two seconds after it starts: home after that.
                    Step("advance", 3_100),
                    Step("send", "1 home"),
                    Step("wait_for", f"[1] stopped: {verdict}"),
                ),
                timeout_s=10,
            )
        )
        executor.run(
            Scenario(
                "Clear the fault and home again",
                (
                    inject(restore),
                    Step("advance", 1_100),
                    Step("send", "1 home"),
                    Step("wait_for", "[1] at flap 0:"),
                ),
                timeout_s=10,
            )
        )


def test_a_fault_timed_after_a_move_strikes_the_next_one(tmp_path):
    """A fault timed from a point in the scenario, not from boot: the motor dies
    200 ms after the module's second move, so the third move stalls."""
    hardware = ROOT / "qemu" / "tests" / "hardware-3.json"
    with launch_native(hardware, tmp_path / "settings", 1) as transport:
        Executor(transport).run(
            Scenario(
                "A dead motor after two moves",
                (
                    Step("wait_for", "selected module"),
                    Step("send", "1 home"),
                    Step("wait_for", "[1] at flap 0:"),
                    Step("send", "1 f 5"),
                    Step("wait_for", "[1] at flap 5:"),
                    # The drum is at rest before the motor dies, so the next move
                    # cannot finish on the momentum of this one.
                    Step("wait_settled", None),
                    Step("inject_fault", {"module": 1, "kind": "motor_dead", "in_ms": 200}),
                    Step("advance", 400),
                    Step("send", "1 f 20"),
                    Step("wait_for", "[1] stopped: STALL"),
                ),
                timeout_s=20,
            )
        )
