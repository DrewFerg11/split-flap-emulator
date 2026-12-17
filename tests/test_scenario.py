from collections import deque
from textwrap import dedent

import pytest

from split_flap_emulator.qemu_console import ModelTransport
from split_flap_emulator.scenario import (
    BackendError,
    Drum,
    Executor,
    ScenarioError,
    ScenarioFailure,
    load,
)


def write_scenario(tmp_path, steps, **defaults):
    path = tmp_path / "scenario.yaml"
    fields = "".join(f"{key}: {value}\n" for key, value in defaults.items())
    path.write_text(f"schema: 1\nname: example\n{fields}steps:\n{dedent(steps)}", encoding="utf-8")
    return path


class Wall:
    def __init__(self, position=51.9):
        self.lines = deque(["banner", "3 modules placed"])
        self.position = position
        self.calls = []

    def send(self, command):
        self.calls.append(("send", command))

    def receive(self, timeout_s):
        return self.lines.popleft() if self.lines else None

    def advance(self, duration_ms, timeout_s):
        self.calls.append(("advance", duration_ms))

    def wait_settled(self, quiet_ms, timeout_s):
        self.calls.append(("settled", quiet_ms))

    def drum(self, module, timeout_s):
        self.calls.append(("drum", module))
        return Drum(self.position, 52)

    def now_ms(self, timeout_s):
        self.calls.append(("now",))
        return 2_000

    def schedule_fault(self, module, kind, at_ms, timeout_s, duration_ms=None):
        self.calls.append(
            ("fault", module, kind, at_ms) + (() if duration_ms is None else (duration_ms,))
        )

    def set_bus_noise(self, seed, drop_ppm, duplicate_ppm, bit_flip_ppm, timeout_s):
        self.calls.append(("noise", seed, drop_ppm, duplicate_ppm, bit_flip_ppm))


def test_executes_actions_in_order(tmp_path):
    path = write_scenario(
        tmp_path,
        """
        - send: enum
        - wait_for: 3 modules placed
        - assert_console: 3 modules placed
        - inject_fault: {module: 1, kind: jam, at_ms: 300}
        - set_bus_noise: {seed: 7, drop_ppm: 200000}
        - advance: 400
        - wait_settled:
        - assert_flap: {module: 1, flap: 0, tolerance_flaps: 0.2}
        """,
        quiet_ms=45,
    )
    wall = Wall()
    executor = Executor(wall)
    executor.run(load(path))
    assert executor.transcript == ["banner", "3 modules placed"]
    assert wall.calls == [
        ("send", "enum"),
        ("fault", 1, "jam", 300),
        ("noise", 7, 200000, 0, 0),
        ("advance", 400),
        ("settled", 45),
        ("drum", 1),
    ]


def test_power_faults_carry_a_duration(tmp_path):
    path = write_scenario(
        tmp_path,
        """
        - inject_fault: {module: 2, kind: power_loss, at_ms: 100, duration_ms: 250}
        - inject_fault: {module: 3, kind: brownout, at_ms: 400}
        - inject_fault: {module: 1, kind: brownout, at_ms: 500, duration_ms: 4}
        """,
    )
    wall = Wall()
    Executor(wall).run(load(path))
    assert wall.calls == [
        ("fault", 2, "power_loss", 100, 250),
        ("fault", 3, "brownout", 400, 10),
        ("fault", 1, "brownout", 500, 4),
    ]


def test_a_fault_timed_from_its_step_lands_that_far_after_the_clock(tmp_path):
    path = write_scenario(
        tmp_path,
        """
        - inject_fault: {module: 1, kind: motor_dead, in_ms: 300}
        - inject_fault: {module: 2, kind: brownout, in_ms: 100, duration_ms: 5}
        """,
    )
    wall = Wall()
    Executor(wall).run(load(path))
    # The clock reads 2000 ms each time; each fault lands in_ms after it.
    assert wall.calls == [
        ("now",),
        ("fault", 1, "motor_dead", 2_300),
        ("now",),
        ("fault", 2, "brownout", 2_100, 5),
    ]


def test_reports_physical_error_with_step_context(tmp_path):
    scenario = load(write_scenario(tmp_path, "- assert_flap: {module: 1, flap: 0}"))
    with pytest.raises(ScenarioFailure, match=r"example, step 1 .*expected flap 0.*51.500"):
        Executor(Wall(51.5)).run(scenario)


def test_console_timeout_includes_transcript(tmp_path):
    scenario = load(write_scenario(tmp_path, "- wait_for: selected module"))
    with pytest.raises(ScenarioFailure, match="step 1 .*selected module") as err:
        Executor(Wall()).run(scenario)
    assert "3 modules placed" in str(err.value)


def test_wait_for_all_accepts_out_of_order_lines(tmp_path):
    scenario = load(write_scenario(tmp_path, "- wait_for_all: [placed, banner]"))
    executor = Executor(Wall())
    executor.run(scenario)
    assert executor.transcript == ["banner", "3 modules placed"]


def test_wait_for_all_reports_only_missing_lines(tmp_path):
    scenario = load(write_scenario(tmp_path, "- wait_for_all: [placed, missing]"))
    with pytest.raises(ScenarioFailure, match=r"did not see 'missing' within"):
        Executor(Wall()).run(scenario)


@pytest.mark.parametrize(
    ("steps", "message"),
    [
        ("- send: [enum]", "steps[1].send"),
        ("- advance: true", "steps[1].advance"),
        ("- wait_settled: 0", "steps[1].wait_settled"),
        ("- assert_flap: {module: 1, flap: 0, tolerance_flaps: .nan}", "tolerance_flaps"),
        ("- inject_fault: {module: 0, kind: jam, at_ms: 0}", "steps[1].inject_fault.module"),
        (
            "- inject_fault: {module: 1, kind: power_loss, at_ms: 5}",
            "power_loss needs duration_ms",
        ),
        (
            "- inject_fault: {module: 1, kind: brownout, at_ms: 5, duration_ms: 0}",
            "steps[1].inject_fault.duration_ms",
        ),
        (
            "- inject_fault: {module: 1, kind: power_loss, at_ms: 5, duration_ms: 600001}",
            "duration_ms: expected an integer <= 600000",
        ),
        (
            "- inject_fault: {module: 1, kind: reset, at_ms: 5, duration_ms: 20}",
            "only power_loss and brownout take one",
        ),
        ("- inject_fault: {module: 1, kind: reset}", "exactly one of at_ms and in_ms"),
        (
            "- inject_fault: {module: 1, kind: reset, at_ms: 5, in_ms: 200}",
            "exactly one of at_ms and in_ms",
        ),
        ("- inject_fault: {module: 1, kind: reset, in_ms: 99}", "steps[1].inject_fault.in_ms"),
        ("- set_bus_noise: {drop_ppm: 10}", "missing seed"),
        ("- set_bus_noise: {seed: 4294967296}", "steps[1].set_bus_noise.seed"),
        (
            "- set_bus_noise: {seed: 1, duplicate_ppm: 1000001}",
            "steps[1].set_bus_noise.duplicate_ppm",
        ),
        ("- send: enum\n  send: home", "duplicate key 'send'"),
        ("- send: !!python/object:os.system {}", "could not determine a constructor"),
    ],
)
def test_invalid_steps_name_the_field(tmp_path, steps, message):
    with pytest.raises(ScenarioError) as err:
        load(write_scenario(tmp_path, steps))
    assert message in str(err.value)


class ControlSocket:
    def __init__(self):
        self.sent = []

    def settimeout(self, _):
        pass

    def send(self, data):
        self.sent.append(data.decode("ascii"))

    def recv(self, _):
        return b"ok"


@pytest.mark.parametrize(
    ("kind", "duration_ms", "command"),
    [
        ("reset", None, "reset 2 5000000000"),
        ("power_loss", 250, "power 2 5000000000 250000000"),
        ("brownout", 10, "power 2 5000000000 10000000"),
        ("motor_jam", None, "fault 2 5000000000 motor_jam"),
    ],
)
def test_transport_sends_faults_on_the_control_channel(kind, duration_ms, command):
    control = ControlSocket()
    transport = ModelTransport(None, control)
    transport.schedule_fault(2, kind, 5000, 1.0, duration_ms=duration_ms)
    assert control.sent == [command]


def test_transport_refuses_a_power_fault_without_a_duration():
    with pytest.raises(BackendError, match="needs a duration"):
        ModelTransport(None, ControlSocket()).schedule_fault(1, "power_loss", 5, 1.0)
