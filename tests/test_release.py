"""Tests for the release helper: tag rules, the firmware pin check, summary and notes."""

from __future__ import annotations

import json
import os
import subprocess
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[1]
SCRIPT = REPO_ROOT / "tools" / "release.py"
sys.path.insert(0, str(REPO_ROOT / "tools"))

import release  # noqa: E402
from fetch_controller_release import ReleaseError  # noqa: E402


@pytest.mark.parametrize(
    ("tag", "version", "prerelease", "candidate"),
    [
        ("v1.0.0", "1.0.0", False, False),
        ("v2.13.7", "2.13.7", False, False),
        ("v0.1.0", "0.1.0", True, False),  # a 0.x release is a pre-release
        ("v1.2.0-rc.1", "1.2.0-rc.1", True, True),
        ("v0.1.0-rc.12", "0.1.0-rc.12", True, True),
    ],
)
def test_release_tags_are_parsed(tag, version, prerelease, candidate):
    info = release.parse_tag(tag)
    assert (info["version"], info["prerelease"], info["candidate"]) == (
        version,
        prerelease,
        candidate,
    )


@pytest.mark.parametrize(
    "tag",
    [
        "1.0.0",
        "v1.0",
        "v1.0.0.0",
        "v01.0.0",
        "v1.0.0-rc.0",
        "v1.0.0-rc.01",
        "v1.0.0-rc",
        "v1.0.0-beta.1",
        "v1.0.0+build",
        "vx.y.z",
        "fw/controller/v0.1.0",
        "v1.0.0 ",
        "",
    ],
)
def test_other_tags_are_refused(tag):
    with pytest.raises(ReleaseError, match="not a release tag"):
        release.parse_tag(tag)


def git(repo: Path, *args: str) -> str:
    env = {
        **os.environ,
        "GIT_AUTHOR_NAME": "t",
        "GIT_AUTHOR_EMAIL": "t@example.invalid",
        "GIT_COMMITTER_NAME": "t",
        "GIT_COMMITTER_EMAIL": "t@example.invalid",
    }
    return subprocess.run(
        ["git", *args], cwd=repo, capture_output=True, text=True, check=True, env=env
    ).stdout.strip()


@pytest.fixture
def repo(tmp_path):
    git(tmp_path, "init", "-q", "-b", "main")
    (tmp_path / "a.txt").write_text("a", encoding="utf-8")
    git(tmp_path, "add", "a.txt")
    git(tmp_path, "commit", "-q", "-m", "first")
    return tmp_path


def test_a_tag_on_main_is_accepted_and_annotated_tags_are_peeled(repo):
    sha = git(repo, "rev-parse", "HEAD")
    git(repo, "tag", "-a", "v1.2.3", "-m", "release")
    info = release.check_tag("v1.2.3", repo=repo, main_ref="main")
    assert info["sha"] == sha and info["version"] == "1.2.3" and not info["prerelease"]


def test_a_tag_off_main_is_refused(repo):
    git(repo, "switch", "-q", "-c", "side")
    (repo / "b.txt").write_text("b", encoding="utf-8")
    git(repo, "add", "b.txt")
    git(repo, "commit", "-q", "-m", "side only")
    git(repo, "tag", "v1.0.0")
    git(repo, "switch", "-q", "main")
    with pytest.raises(ReleaseError, match="not on main"):
        release.check_tag("v1.0.0", repo=repo, main_ref="main")


def test_a_missing_tag_and_a_bad_format_are_refused(repo):
    with pytest.raises(ReleaseError, match="git rev-parse"):
        release.check_tag("v9.9.9", repo=repo, main_ref="main")
    with pytest.raises(ReleaseError, match="not a release tag"):
        release.check_tag("latest", repo=repo, main_ref="main")


def test_the_command_line_writes_the_workflow_outputs(repo, tmp_path):
    git(repo, "tag", "v0.4.0-rc.2")
    output = tmp_path / "output.txt"
    result = subprocess.run(
        [sys.executable, str(SCRIPT), "tag", "v0.4.0-rc.2", "--repo", str(repo)]
        + ["--main-ref", "main", "--github-output"],
        capture_output=True,
        text=True,
        env={**os.environ, "GITHUB_OUTPUT": str(output)},
    )
    assert result.returncode == 0, result.stderr
    lines = dict(line.split("=", 1) for line in output.read_text(encoding="utf-8").splitlines())
    assert lines == {
        "version": "0.4.0-rc.2",
        "prerelease": "true",
        "sha": git(repo, "rev-parse", "HEAD"),
    }


def test_the_committed_firmware_pin_is_the_released_controller():
    info = release.check_pin(
        REPO_ROOT / "qemu" / "controller-release.json", REPO_ROOT / "firmware.json"
    )
    assert info["firmware_tag"].startswith("fw/controller/v")


def test_a_pin_that_is_not_the_release_is_refused(tmp_path):
    manifest = json.loads(
        (REPO_ROOT / "qemu" / "controller-release.json").read_text(encoding="utf-8")
    )
    manifest_path = tmp_path / "controller-release.json"
    manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
    pin = tmp_path / "firmware.json"
    pin.write_text(json.dumps({"ref": "main", "commit": manifest["commit"]}), encoding="utf-8")
    with pytest.raises(ReleaseError, match="must pin released firmware"):
        release.check_pin(manifest_path, pin)
    pin.write_text(json.dumps({"ref": manifest["tag"], "commit": "c" * 40}), encoding="utf-8")
    with pytest.raises(ReleaseError, match="pins c{40}"):
        release.check_pin(manifest_path, pin)


def test_the_summary_says_passed_only_when_every_step_did(tmp_path):
    (tmp_path / "steps.tsv").write_text("one\tpassed\t3\ntwo\tpassed\t4\n", encoding="utf-8")
    data = release.write_summary(tmp_path, "v1.0.0", "a" * 40)
    assert data["passed"] is True
    text = (tmp_path / "summary.md").read_text(encoding="utf-8")
    assert "**passed**" in text and "| two | passed | 4 |" in text
    (tmp_path / "steps.tsv").write_text("one\tpassed\t3\ntwo\tfailed\t4\n", encoding="utf-8")
    assert release.write_summary(tmp_path, "v1.0.0", "a" * 40)["passed"] is False
    assert "**FAILED**" in (tmp_path / "summary.md").read_text(encoding="utf-8")
    (tmp_path / "steps.tsv").write_text("", encoding="utf-8")
    with pytest.raises(ReleaseError, match="no steps"):
        release.write_summary(tmp_path, "v1.0.0", "a" * 40)


def test_the_release_notes_name_the_image_the_gate_and_every_checksum(tmp_path):
    out = tmp_path / "notes.md"
    result = subprocess.run(
        [
            sys.executable,
            str(SCRIPT),
            "notes",
            "--version",
            "0.2.0-rc.1",
            "--tag",
            "v0.2.0-rc.1",
            "--sha",
            "a" * 40,
            "--image",
            "ghcr.io/owner/split-flap-emulator:0.2.0-rc.1",
            "--digest",
            "sha256:" + "d" * 64,
            "--gate-run",
            "https://example.invalid/run/1",
            "--out",
            str(out),
        ],
        capture_output=True,
        text=True,
    )
    assert result.returncode == 0, result.stderr
    text = out.read_text(encoding="utf-8")
    manifest = json.loads(
        (REPO_ROOT / "qemu" / "controller-release.json").read_text(encoding="utf-8")
    )
    assert "ghcr.io/owner/split-flap-emulator:0.2.0-rc.1" in text and "sha256:" + "d" * 64 in text
    assert "https://example.invalid/run/1" in text and manifest["commit"] in text
    for asset in manifest["assets"].values():
        assert asset["sha256"] in text and asset["name"] in text


def test_a_failing_command_exits_two_with_a_message(tmp_path):
    result = subprocess.run(
        [sys.executable, str(SCRIPT), "tag", "not-a-tag", "--repo", str(tmp_path)],
        capture_output=True,
        text=True,
    )
    assert result.returncode == 2 and result.stderr.startswith("release: ")


def approval(login: str, state: str = "approved", environment: str = "release") -> dict:
    """One entry of the API's approval history, in the shape GitHub returns it."""
    return {
        "state": state,
        "comment": "",
        "user": {"login": login, "id": 1},
        "environments": [{"id": 1, "name": environment, "can_admins_bypass": True}],
    }


def test_only_the_owner_may_have_approved_the_gate():
    assert release.check_approvers([approval("DrewFerg11")], owner="DrewFerg11") == ["DrewFerg11"]
    # GitHub logins are case-insensitive.
    assert release.check_approvers([approval("drewferg11")], owner="DrewFerg11") == ["drewferg11"]
    with pytest.raises(ReleaseError, match="approved by someone-else, not by DrewFerg11"):
        release.check_approvers([approval("someone-else")], owner="DrewFerg11")
    # One wrong approver is enough, even next to the owner's own approval.
    with pytest.raises(ReleaseError, match="not by DrewFerg11"):
        release.check_approvers(
            [approval("DrewFerg11"), approval("someone-else")], owner="DrewFerg11"
        )


def test_a_gate_with_no_approval_or_a_rejection_is_refused():
    with pytest.raises(ReleaseError, match="no approval of release"):
        release.check_approvers([], owner="DrewFerg11")
    with pytest.raises(ReleaseError, match="did not approve release: rejected"):
        release.check_approvers([approval("DrewFerg11", state="rejected")], owner="DrewFerg11")
    with pytest.raises(ReleaseError, match="not a list"):
        release.check_approvers({"message": "Not Found"}, owner="DrewFerg11")


def test_approvals_of_other_environments_are_not_counted():
    other = approval("someone-else", environment="staging")
    assert release.check_approvers([other, approval("DrewFerg11")], owner="DrewFerg11") == [
        "DrewFerg11"
    ]
    with pytest.raises(ReleaseError, match="no approval of release"):
        release.check_approvers([other], owner="DrewFerg11")


def test_the_command_line_checks_a_saved_approval_history(tmp_path):
    history = tmp_path / "approvals.json"
    history.write_text(json.dumps([approval("DrewFerg11")]), encoding="utf-8")
    command = [sys.executable, str(SCRIPT), "approvers", "--file", str(history)]
    good = subprocess.run([*command, "--owner", "DrewFerg11"], capture_output=True, text=True)
    assert good.returncode == 0 and json.loads(good.stdout) == {"approved_by": ["DrewFerg11"]}
    bad = subprocess.run([*command, "--owner", "someone-else"], capture_output=True, text=True)
    assert bad.returncode == 2 and "approved by DrewFerg11, not by someone-else" in bad.stderr
