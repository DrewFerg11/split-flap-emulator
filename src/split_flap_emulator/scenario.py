"""Load and execute versioned scenario files through a controller transport."""

from __future__ import annotations

from collections.abc import Callable
from dataclasses import dataclass
from math import isfinite
from pathlib import Path
from time import monotonic
from typing import Protocol

import yaml

from split_flap_emulator.yamlio import UniqueKeyLoader

# Faults that cut a module's supply for a while and then restore it. A brownout
# is the short kind: the supply sags below the reset threshold and recovers.
POWER_FAULT_KINDS = {"power_loss", "brownout"}
# A fault timed relative to its step must still be in the future when the
# request reaches a model that keeps running meanwhile.
MIN_RELATIVE_FAULT_MS = 100
BROWNOUT_DEFAULT_MS = 10
MAX_POWER_LOSS_MS = 600_000


class ScenarioError(ValueError):
    """A scenario document failed validation."""


class ScenarioFailure(RuntimeError):
    """A scenario condition failed during execution."""


class BackendError(RuntimeError):
    """A transport could not perform an operation."""


@dataclass(frozen=True)
class Drum:
    """A measured position in flaps, with the number of flaps per revolution."""

    position: float
    flaps: int


class Transport(Protocol):
    def send(self, command: str) -> None: ...

    def receive(self, timeout_s: float) -> str | None:
        """Return the next console line, or None when the wall-clock timeout expires."""

    def advance(self, duration_ms: int, timeout_s: float) -> None:
        """Advance by the requested amount of virtual time."""

    def wait_settled(self, quiet_ms: int, timeout_s: float) -> None:
        """Wait until all modules are idle and the bus has stayed quiet for quiet_ms."""

    def drum(self, module: int, timeout_s: float) -> Drum: ...

    def now_ms(self, timeout_s: float) -> int:
        """The simulated clock, in whole milliseconds."""

    def schedule_fault(
        self, module: int, kind: str, at_ms: int, timeout_s: float, duration_ms: int | None = None
    ) -> None:
        """Schedule a fault at an absolute time on the simulated clock.

        duration_ms is how long the supply stays down for the power faults.
        """

    def set_bus_noise(
        self, seed: int, drop_ppm: int, duplicate_ppm: int, bit_flip_ppm: int, timeout_s: float
    ) -> None:
        """Replace the bus noise rates and restart the seeded noise streams."""


@dataclass(frozen=True)
class Step:
    action: str
    value: str | int | dict | tuple[str, ...]


@dataclass(frozen=True)
class Scenario:
    name: str
    steps: tuple[Step, ...]
    timeout_s: float = 30
    quiet_ms: int = 20
    tolerance_flaps: float = 0.25


def _mapping(value, path: str, required: set[str], optional: set[str] = frozenset()) -> dict:
    if not isinstance(value, dict):
        raise ScenarioError(f"{path}: expected a mapping")
    missing = required - value.keys()
    extra = value.keys() - required - optional
    if missing:
        raise ScenarioError(f"{path}: missing {', '.join(sorted(missing))}")
    if extra:
        raise ScenarioError(f"{path}: unknown field {', '.join(sorted(extra))}")
    return value


def _text(value, path: str) -> str:
    if not isinstance(value, str) or not value.strip() or any(c in value for c in "\r\n\0"):
        raise ScenarioError(f"{path}: expected non-empty text on a single line")
    return value


def _integer(value, path: str, minimum: int) -> int:
    if type(value) is not int or not minimum <= value <= (2**63 - 1) // 1_000_000:
        raise ScenarioError(f"{path}: expected an integer >= {minimum} in the supported range")
    return value


def _number(value, path: str, minimum: float, maximum: float) -> float:
    if type(value) not in (int, float) or not minimum <= value <= maximum:
        raise ScenarioError(f"{path}: expected a number between {minimum:g} and {maximum:g}")
    return float(value)


def _step(raw, path: str) -> Step:
    if not isinstance(raw, dict) or len(raw) != 1:
        raise ScenarioError(f"{path}: expected exactly one action")
    action, value = next(iter(raw.items()))
    path = f"{path}.{action}"
    match action:
        case "send" | "wait_for" | "assert_console":
            return Step(action, _text(value, path))
        case "wait_for_all":
            if not isinstance(value, list) or not value:
                raise ScenarioError(f"{path}: expected a non-empty list of substrings")
            matches = tuple(_text(item, f"{path}[{i}]") for i, item in enumerate(value, 1))
            if len(set(matches)) != len(matches):
                raise ScenarioError(f"{path}: substrings must be unique")
            return Step(action, matches)
        case "advance":
            return Step(action, _integer(value, path, 1))
        case "wait_settled":
            if value is not None:
                raise ScenarioError(f"{path}: leave the value empty to use quiet_ms")
            return Step(action, 0)
        case "assert_flap":
            data = _mapping(value, path, {"module", "flap"}, {"tolerance_flaps"})
            args = {
                "module": _integer(data["module"], f"{path}.module", 1),
                "flap": _integer(data["flap"], f"{path}.flap", 0),
            }
            if "tolerance_flaps" in data:
                args["tolerance_flaps"] = _number(
                    data["tolerance_flaps"], f"{path}.tolerance_flaps", 0, 0.5
                )
            return Step(action, args)
        case "inject_fault":
            data = _mapping(value, path, {"module", "kind"}, {"at_ms", "in_ms", "duration_ms"})
            args = {
                "module": _integer(data["module"], f"{path}.module", 1),
                "kind": _text(data["kind"], f"{path}.kind"),
            }
            # Exactly one of an absolute time and a time from this step, so a
            # fault can follow a point in the scenario (after the Nth move).
            if ("at_ms" in data) == ("in_ms" in data):
                raise ScenarioError(f"{path}: expected exactly one of at_ms and in_ms")
            if "at_ms" in data:
                args["at_ms"] = _integer(data["at_ms"], f"{path}.at_ms", 0)
            else:
                args["in_ms"] = _integer(data["in_ms"], f"{path}.in_ms", MIN_RELATIVE_FAULT_MS)
            if args["kind"] in POWER_FAULT_KINDS:
                if "duration_ms" not in data and args["kind"] == "power_loss":
                    raise ScenarioError(f"{path}: power_loss needs duration_ms")
                duration = _integer(
                    data.get("duration_ms", BROWNOUT_DEFAULT_MS), f"{path}.duration_ms", 1
                )
                if duration > MAX_POWER_LOSS_MS:
                    raise ScenarioError(
                        f"{path}.duration_ms: expected an integer <= {MAX_POWER_LOSS_MS}"
                    )
                args["duration_ms"] = duration
            elif "duration_ms" in data:
                raise ScenarioError(f"{path}.duration_ms: only power_loss and brownout take one")
            return Step(action, args)
        case "set_bus_noise":
            rates = {"drop_ppm", "duplicate_ppm", "bit_flip_ppm"}
            data = _mapping(value, path, {"seed"}, rates)
            args = {}
            for field, maximum in (
                ("seed", 2**32 - 1),
                ("drop_ppm", 1_000_000),
                ("duplicate_ppm", 1_000_000),
                ("bit_flip_ppm", 1_000_000),
            ):
                number = _integer(data.get(field, 0), f"{path}.{field}", 0)
                if number > maximum:
                    raise ScenarioError(f"{path}.{field}: expected an integer <= {maximum}")
                args[field] = number
            return Step(action, args)
        case _:
            raise ScenarioError(f"{path}: unknown action")


def load(path: Path) -> Scenario:
    """Load one file and report file and field names for invalid data."""
    try:
        root = _mapping(
            yaml.load(path.read_text(encoding="utf-8"), Loader=UniqueKeyLoader),
            "scenario",
            {"schema", "name", "steps"},
            {"timeout_s", "quiet_ms", "tolerance_flaps"},
        )
        if type(root["schema"]) is not int or root["schema"] != 1:
            raise ScenarioError("schema: expected version 1")
        if not isinstance(root["steps"], list) or not root["steps"]:
            raise ScenarioError("steps: expected a non-empty list")
        return Scenario(
            name=_text(root["name"], "name"),
            steps=tuple(_step(step, f"steps[{i}]") for i, step in enumerate(root["steps"], 1)),
            timeout_s=_number(root.get("timeout_s", 30), "timeout_s", 0.001, 3600),
            quiet_ms=_integer(root.get("quiet_ms", 20), "quiet_ms", 1),
            tolerance_flaps=_number(root.get("tolerance_flaps", 0.25), "tolerance_flaps", 0, 0.5),
        )
    except (OSError, UnicodeError, yaml.YAMLError, ScenarioError) as exc:
        raise ScenarioError(f"{path}: {exc}") from exc


def _detail(step: Step) -> str:
    """The step's argument as short text, for timelines and the panel."""
    value = step.value
    if value is None or (step.action == "wait_settled" and value == 0):
        return ""
    if isinstance(value, str):
        return value
    if isinstance(value, dict):
        return ", ".join(f"{key}: {item}" for key, item in value.items())
    if isinstance(value, list | tuple):
        return ", ".join(map(str, value))
    return str(value)


class Executor:
    """Execute a scenario, retaining ordered console lines for diagnostics and reports."""

    def __init__(self, transport: Transport, observer: Callable[[dict], None] | None = None):
        """Call observer with each step's event once the step has ended.

        The event then carries the console lines the step consumed, and the
        observer may add to it (the runner adds drum samples).
        """
        self.transport = transport
        self.transcript: list[str] = []
        self.events: list[dict] = []
        self.observer = observer
        self._command_start = 0

    def _wait_for(self, matches: tuple[str, ...], timeout: float) -> None:
        pending = set(matches)
        deadline = monotonic() + timeout
        while (remaining := deadline - monotonic()) > 0:
            line = self.transport.receive(remaining)
            if line is None:
                break
            self.transcript.append(line)
            pending.difference_update(text for text in matches if text in line)
            if not pending:
                return
        raise ScenarioFailure(
            f"did not see {', '.join(repr(text) for text in matches if text in pending)} "
            f"within {timeout:g}s"
        )

    def _assert_flap(self, args: dict, scenario: Scenario) -> None:
        module = args["module"]
        expected = args["flap"]
        drum = self.transport.drum(module, scenario.timeout_s)
        if drum.flaps <= 0 or not isfinite(drum.position):
            raise BackendError(f"module {module}: invalid drum state")
        if expected >= drum.flaps:
            raise ScenarioFailure(
                f"module {module}: flap {expected} is outside 0..{drum.flaps - 1}"
            )
        distance = abs((drum.position - expected + drum.flaps / 2) % drum.flaps - drum.flaps / 2)
        tolerance = args.get("tolerance_flaps", scenario.tolerance_flaps)
        if distance > tolerance:
            raise ScenarioFailure(
                f"module {module}: expected flap {expected} ± {tolerance:g}, "
                f"observed {drum.position:.3f} (error {distance:.3f} flaps)"
            )

    def run(self, scenario: Scenario) -> None:
        started = monotonic()
        for index, step in enumerate(scenario.steps, 1):
            event = {
                "step": index,
                "action": step.action,
                "detail": _detail(step),
                "started_s": monotonic() - started,
            }
            self.events.append(event)
            consumed = len(self.transcript)
            try:
                value = step.value
                match step.action:
                    case "send":
                        self._command_start = len(self.transcript)
                        self.transport.send(value)
                    case "wait_for":
                        self._wait_for((value,), scenario.timeout_s)
                    case "wait_for_all":
                        self._wait_for(value, scenario.timeout_s)
                    case "assert_console":
                        if not any(
                            value in line for line in self.transcript[self._command_start :]
                        ):
                            raise ScenarioFailure(f"console did not contain {value!r}")
                    case "advance":
                        self.transport.advance(value, scenario.timeout_s)
                    case "wait_settled":
                        self.transport.wait_settled(scenario.quiet_ms, scenario.timeout_s)
                    case "assert_flap":
                        self._assert_flap(value, scenario)
                    case "inject_fault":
                        fault = dict(value)
                        if "in_ms" in fault:
                            now = self.transport.now_ms(scenario.timeout_s)
                            fault["at_ms"] = now + fault.pop("in_ms")
                        self.transport.schedule_fault(**fault, timeout_s=scenario.timeout_s)
                    case "set_bus_noise":
                        self.transport.set_bus_noise(**value, timeout_s=scenario.timeout_s)
            except (ScenarioFailure, BackendError, OSError) as exc:
                event["status"] = "failed" if isinstance(exc, ScenarioFailure) else "error"
                tail = "\n".join(self.transcript[-12:]) or "(empty)"
                error = ScenarioFailure if isinstance(exc, ScenarioFailure) else BackendError
                raise error(
                    f"{scenario.name}, step {index} ({step.action}): {exc}\nConsole tail:\n{tail}"
                ) from exc
            else:
                event["status"] = "passed"
            finally:
                event["ended_s"] = monotonic() - started
                event["console"] = self.transcript[consumed:]
                if self.observer is not None:
                    self.observer(event)
