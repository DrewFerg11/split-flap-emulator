import json
import re
import shutil
import subprocess

import pytest

from split_flap_emulator import cli, viewer


def write_run(path, *, events=None, status="passed", error=None):
    path.mkdir()
    events = (
        events
        if events is not None
        else [
            {
                "step": 1,
                "action": "send",
                "detail": "1 home",
                "started_s": 0.0,
                "ended_s": 0.1,
                "status": "passed",
                "console": ["[1] homed"],
                "drums": [{"module": 1, "flaps": 52, "position_flaps": 3.5}],
            }
        ]
    )
    report = {"schema": 1, "scenario": "Home", "mode": "native", "speed": "max", "seed": 7}
    report |= {"status": status, "error": error}
    state = {
        "schema": 1,
        "time_ns": 5,
        "modules": [
            {"module": 1, "time_ns": 5, "flaps": 52, "position_flaps": 3.5, "generation": 1}
        ],
    }
    for name, value in (
        ("timeline.json", {"schema": 1, "events": events}),
        ("report.json", report),
        ("state.json", state),
    ):
        (path / name).write_text(json.dumps(value), encoding="utf-8")
    return path


def embedded(html):
    match = re.search(r'<script id="data" type="application/json">(.*?)</script>', html, re.S)
    return json.loads(match.group(1))


def test_replay_embeds_the_run_and_nothing_external(tmp_path):
    run = write_run(tmp_path / "run")
    html = viewer.write_replay(run).read_text(encoding="utf-8")
    data = embedded(html)
    assert data["live"] is False
    assert data["report"]["scenario"] == "Home"
    assert data["events"][0]["console"] == ["[1] homed"]
    assert data["state"]["modules"][0]["flaps"] == 52
    # Self-contained: no script, style or image is fetched from anywhere.
    assert not re.search(r'(src|href)\s*=\s*["\']?(https?:)?//', html)
    assert "@import" not in html and "url(http" not in html


def test_replay_neutralizes_markup_in_console_text(tmp_path):
    hostile = '</script><img src=x onerror=alert(1)> & "quotes"'
    event = {
        "step": 1,
        "action": "wait_for",
        "detail": hostile,
        "started_s": 0,
        "ended_s": 0,
        "status": "passed",
        "console": [hostile],
    }
    html = viewer.page(viewer.load_run(write_run(tmp_path / "run", events=[event])))
    assert html.count("</script>") == 2  # the data block and the page script only
    assert "<img" not in html
    assert embedded(html)["events"][0]["console"] == [hostile]


def test_replay_of_a_failed_run_carries_its_error(tmp_path):
    run = write_run(tmp_path / "run", status="failed", error="did not see 'x'")
    data = embedded(viewer.write_replay(run, tmp_path / "out.html").read_text(encoding="utf-8"))
    assert data["report"]["status"] == "failed" and data["report"]["error"] == "did not see 'x'"


@pytest.mark.parametrize("missing", ["timeline.json", "report.json", "state.json"])
def test_replay_names_the_missing_artifact(tmp_path, missing):
    run = write_run(tmp_path / "run")
    (run / missing).unlink()
    with pytest.raises(ValueError, match=missing):
        viewer.load_run(run)


def test_replay_rejects_an_unknown_schema(tmp_path):
    run = write_run(tmp_path / "run")
    (run / "report.json").write_text('{"schema": 2}', encoding="utf-8")
    with pytest.raises(ValueError, match="schema 1"):
        viewer.load_run(run)


def test_replay_command(tmp_path, capsys):
    run = write_run(tmp_path / "run")
    assert cli.main(["replay", str(run)]) == 0
    assert capsys.readouterr().out.strip() == str(run / "replay.html")
    assert (run / "replay.html").is_file()
    assert cli.main(["replay", str(tmp_path / "nowhere")]) == 2
    assert "timeline.json" in capsys.readouterr().err


@pytest.mark.skipif(shutil.which("node") is None, reason="node is not installed")
def test_page_script_is_valid_javascript(tmp_path):
    html = viewer.page({"live": True, "events": []})
    script = re.findall(r"<script>(.*?)</script>", html, re.S)[-1]
    source = tmp_path / "page.js"
    source.write_text(script, encoding="utf-8")
    result = subprocess.run(["node", "--check", str(source)], capture_output=True, text=True)
    assert result.returncode == 0, result.stderr
