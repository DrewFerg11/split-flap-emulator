import json
from contextlib import contextmanager
from types import SimpleNamespace

import pytest

from split_flap_emulator import cli, runs
from split_flap_emulator.qemu_console import Observation


@pytest.fixture
def inputs(tmp_path):
    case = tmp_path / "example.yaml"
    case.write_text("schema: 1\nname: Example\nsteps:\n- wait_for: done\n", encoding="utf-8")
    hardware = tmp_path / "wall.json"
    hardware.write_text('{"schema": 1, "modules": [{}]}', encoding="utf-8")
    identity = tmp_path / "identity.json"
    provenance = {
        "schema": 1,
        "emulator": {"name": "split_flap_emulator", "version": "0.1"},
        "firmware": {
            "source": "cache",
            "repository": "example",
            "ref": "main",
            "commit": "a" * 40,
            "dirty": False,
        },
        "build": {"defines": {}, "compiler": "test compiler"},
        "digests": {"core": "b" * 64, "shims": "c" * 64},
    }
    identity.write_text(json.dumps(provenance), encoding="utf-8")
    output = tmp_path / "output"
    args = [
        "run",
        str(case),
        "--hardware",
        str(hardware),
        "--build-info",
        str(identity),
        "--out",
        str(output),
        "--seed",
        "123",
        "--speed",
        "realtime",
    ]
    return case, output, provenance, args


@pytest.mark.parametrize("line, exit_code, result", [("done", 0, "passed"), ("wrong", 1, "failed")])
def test_run_writes_artifacts(monkeypatch, inputs, line, exit_code, result):
    _, output, provenance, args = inputs
    console = SimpleNamespace(output=[line, "unread console line"])
    lines = iter([line])
    transport = SimpleNamespace(
        console=console,
        receive=lambda timeout: next(lines, None),
        observe=lambda timeout, module: Observation(500, 100, 52, 1_125_000, 1),
    )

    @contextmanager
    def launch(hardware, flash, seed, *, realtime):
        assert hardware.name == "wall.json"
        assert flash.parent.exists() and not flash.exists()
        assert seed == 123 and realtime
        yield transport

    monkeypatch.setattr(runs, "launch_scenario", launch)
    assert cli.main(args) == exit_code
    assert json.loads((output / "build-info.json").read_text()) == provenance
    report = json.loads((output / "report.json").read_text())
    assert (report["schema"], report["scenario"], report["status"]) == (1, "Example", result)
    assert (report["seed"], report["speed"], report["mode"]) == (123, "realtime", "qemu")
    timeline = json.loads((output / "timeline.json").read_text())
    [step] = timeline["events"]
    assert timeline["schema"] == 1 and step["status"] == result
    assert step["step"] == 1 and step["ended_s"] >= step["started_s"]
    state = json.loads((output / "state.json").read_text())
    assert state["schema"] == 1
    if exit_code == 0:
        assert state["modules"][0]["position_flaps"] == 1.125
    else:
        assert state["modules"] == [] and "did not see" in report["error"]
    assert "unread console line" in (output / "console.log").read_text()
    assert f"**{result}**" in (output / "report.md").read_text()
    assert step["detail"] == "done"
    assert step["console"] == [line]
    if exit_code == 0:
        assert step["drums"] == [{"module": 1, "flaps": 52, "position_flaps": 1.125}]
    else:
        assert "drums" not in step
    assert report["scenario"] in (output / "replay.html").read_text()


def test_observer_skips_failed_steps_and_reports_sampling_errors():
    calls = []

    class Transport:
        def observe(self, timeout, module):
            calls.append((timeout, module))
            return Observation(500, 100, 52, 1_125_000, 1)

    observe = runs._observer(Transport(), 2, 30.0, None)
    failed = {"status": "failed", "console": ["lines"]}
    observe(failed)
    assert calls == [] and "drums" not in failed

    passed = {"status": "passed"}
    observe(passed)
    assert calls == [(5.0, 1), (5.0, 2)]
    assert [drum["module"] for drum in passed["drums"]] == [1, 2]

    class Broken:
        def observe(self, timeout, module):
            raise OSError("socket closed")

    broken = {"status": "passed", "console": ["earlier"]}
    runs._observer(Broken(), 2, 30.0, None)(broken)
    assert "drums" not in broken
    assert broken["console"][0] == "earlier"
    assert broken["console"][-1] == "[sfemu] drum sampling failed: socket closed"


def test_run_serves_the_panel_and_closes_it(monkeypatch, inputs):
    _, output, _, args = inputs
    calls = []

    class FakePanel:
        def __init__(self, scenario, port):
            calls.append(("open", scenario, port))
            self.url = "http://127.0.0.1:1/"

        def start(self):
            calls.append(("start",))

        def wait_for_client(self, timeout):
            calls.append(("wait",))
            return True

        def publish(self, event):
            calls.append(("publish", event["step"], event["status"]))

        def finish(self, report, state):
            calls.append(("finish", report["status"]))

        def close(self):
            calls.append(("close",))

    lines = iter(["done"])
    transport = SimpleNamespace(
        console=SimpleNamespace(output=[]),
        receive=lambda timeout: next(lines, None),
        observe=lambda timeout, module: Observation(500, 100, 52, 0, 1),
    )

    @contextmanager
    def launch(hardware, flash, seed, *, realtime):
        yield transport

    monkeypatch.setattr(runs, "launch_scenario", launch)
    monkeypatch.setattr(cli, "Panel", FakePanel)
    assert cli.main([*args, "--panel", "8123"]) == 0
    assert calls == [
        ("open", "Example", 8123),
        ("start",),
        ("wait",),
        ("publish", 1, "passed"),
        ("finish", "passed"),
        ("close",),
    ]
    assert (output / "replay.html").is_file()


def test_run_rejects_a_bad_panel_port(inputs, capsys):
    _, output, _, args = inputs
    assert cli.main([*args, "--panel", "70000"]) == 2
    assert "--panel must be a port" in capsys.readouterr().err
    assert not output.exists()


def test_validate_and_list(inputs, capsys):
    case, *_ = inputs
    assert cli.main(["validate", str(case)]) == 0
    assert capsys.readouterr().out == "Example\n"
    assert cli.main(["list", str(case.parent)]) == 0
    assert capsys.readouterr().out == f"{case}\tExample\n"
    case.write_text("steps: [invalid]", encoding="utf-8")
    assert cli.main(["validate", str(case)]) == 2
    assert "missing" in capsys.readouterr().err


def test_native_mode_reports_unavailable(inputs, capsys, monkeypatch):
    monkeypatch.delenv("SFEMU_NATIVE_WALL", raising=False)
    _, output, _, args = inputs
    assert cli.main([*args, "--mode", "native"]) == 2
    assert "native controller execution is unavailable" in capsys.readouterr().err
    assert not output.exists()


def test_existing_output_is_preserved(inputs, capsys):
    _, output, _, args = inputs
    output.mkdir()
    marker = output / "report.json"
    marker.write_text("previous run", encoding="utf-8")
    assert cli.main(args) == 2
    assert "exists" in capsys.readouterr().err.lower()
    assert marker.read_text() == "previous run"
