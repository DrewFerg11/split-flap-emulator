"""The firmware repin tool, against a fake GitHub API and fake downloads."""

import hashlib
import importlib.util
import json
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location(
    "repin_firmware", ROOT / "tools" / "repin_firmware.py"
)
repin_firmware = importlib.util.module_from_spec(spec)
sys.modules["repin_firmware"] = repin_firmware
spec.loader.exec_module(repin_firmware)

COMMITS = {f"fw/controller/v0.1.0-rc.{n}": str(n) * 40 for n in (6, 7, 8)}


def payload(name):
    return f"contents of {name}".encode()


def release(tag, *, draft=False, qemu=True, sums=True, tamper=None, prefix=None):
    version = tag.split("/v", 1)[1]
    prefix = prefix or f"split-flap-controller-fw-v{version}"
    names = [f"{prefix}-controller.bin", f"{prefix}-controller.elf"]
    if qemu:
        names += [prefix + ending for ending in repin_firmware.ROLES.values()]
    lines = [f"{hashlib.sha256(payload(n)).hexdigest()}  {n}" for n in names if n != tamper]
    if tamper:
        lines.append(f"{'0' * 64}  {tamper}")
    assets = [{"name": n, "browser_download_url": f"https://dl/{n}"} for n in names]
    if sums:
        assets.append({"name": "SHA256SUMS", "browser_download_url": f"https://dl/{tag}/SUMS"})
    return {"tag_name": tag, "draft": draft, "assets": assets, "sums": "\n".join(lines) + "\n"}


def fake_github(releases):
    by_url = {f"https://dl/{r['tag_name']}/SUMS": r["sums"].encode() for r in releases}

    def api(path):
        if path.startswith("/repos/DrewFerg11/split-flap/releases"):
            return releases
        tag = path.rsplit("/", 1)[1].replace("%2F", "/")
        return {"sha": COMMITS[tag]}

    def fetch(url):
        return by_url.get(url) or payload(url.rsplit("/", 1)[1])

    return api, fetch


@pytest.fixture
def pins(tmp_path):
    manifest = tmp_path / "controller-release.json"
    pin = tmp_path / "firmware.json"
    manifest.write_text(
        json.dumps(
            {
                "repository": "DrewFerg11/split-flap",
                "tag": "fw/controller/v0.1.0-rc.7",
                "commit": COMMITS["fw/controller/v0.1.0-rc.7"],
                "chip": "esp32s3",
                "flash_mib": 16,
                "assets": {},
            }
        )
    )
    pin.write_text(
        json.dumps(
            {
                "repository": "https://github.com/DrewFerg11/split-flap.git",
                "ref": "fw/controller/v0.1.0-rc.7",
                "commit": COMMITS["fw/controller/v0.1.0-rc.7"],
            }
        )
    )
    return manifest, pin


def test_versions_order_candidates_before_their_final_release():
    tags = ["v0.1.0-rc.10", "v0.1.0-rc.9", "v0.1.0", "v0.2.0-rc.1", "v0.1.0-rc.2"]
    ordered = sorted(tags, key=lambda t: repin_firmware.version_key(f"fw/controller/{t}"))
    assert ordered == ["v0.1.0-rc.2", "v0.1.0-rc.9", "v0.1.0-rc.10", "v0.1.0", "v0.2.0-rc.1"]
    assert repin_firmware.version_key("fw/module/v0.1.0-rc.2") is None
    assert repin_firmware.version_key("app/premier-league/v0.1.0") is None


def test_the_newest_usable_controller_release_is_chosen():
    releases = [
        release("fw/controller/v0.1.0-rc.7"),
        release("fw/controller/v0.1.0-rc.9", draft=True),
        release("fw/controller/v0.1.0-rc.10", qemu=False),
        release("fw/controller/v0.1.0-rc.11", sums=False),
        release("fw/controller/v0.1.0-rc.8"),
        {"tag_name": "fw/module/v0.1.0-rc.3", "assets": []},
    ]
    assert repin_firmware.choose(releases)["tag_name"] == "fw/controller/v0.1.0-rc.8"
    assert repin_firmware.choose(releases, "fw/controller/v0.1.0-rc.7")["tag_name"].endswith("rc.7")
    with pytest.raises(repin_firmware.RepinError, match="rc.10"):
        repin_firmware.choose(releases, "fw/controller/v0.1.0-rc.10")


def test_a_newer_release_rewrites_both_pins(pins):
    manifest, pin = pins
    api, fetch = fake_github(
        [release("fw/controller/v0.1.0-rc.7"), release("fw/controller/v0.1.0-rc.8")]
    )
    result = repin_firmware.repin(manifest, pin, api, fetch)
    assert result["changed"] is True
    assert result["tag"] == "fw/controller/v0.1.0-rc.8"
    assert result["previous_tag"] == "fw/controller/v0.1.0-rc.7"
    new = json.loads(manifest.read_text())
    assert new["commit"] == COMMITS["fw/controller/v0.1.0-rc.8"] and new["chip"] == "esp32s3"
    assert (
        new["assets"]["app"]["name"] == "split-flap-controller-fw-v0.1.0-rc.8-controller-qemu.bin"
    )
    for role, asset in new["assets"].items():
        assert asset["sha256"] == hashlib.sha256(payload(asset["name"])).hexdigest(), role
    assert json.loads(pin.read_text())["ref"] == "fw/controller/v0.1.0-rc.8"
    assert json.loads(pin.read_text())["commit"] == new["commit"]


def test_an_up_to_date_pin_is_left_alone(pins):
    manifest, pin = pins
    before = manifest.read_text(), pin.read_text()
    api, fetch = fake_github([release("fw/controller/v0.1.0-rc.7")])
    assert repin_firmware.repin(manifest, pin, api, fetch)["changed"] is False
    assert (manifest.read_text(), pin.read_text()) == before


def test_an_asset_that_disagrees_with_its_checksum_is_refused(pins):
    manifest, pin = pins
    name = "split-flap-controller-fw-v0.1.0-rc.8-controller-qemu.bin"
    api, fetch = fake_github([release("fw/controller/v0.1.0-rc.8", tamper=name)])
    before = manifest.read_text()
    with pytest.raises(repin_firmware.RepinError, match="SHA-256"):
        repin_firmware.repin(manifest, pin, api, fetch)
    assert manifest.read_text() == before


def test_checksum_files_parse_with_and_without_the_binary_marker():
    sums = repin_firmware.parse_sums(f"{'a' * 64}  one.bin\n{'b' * 64} *two.bin\nnot a line\n")
    assert sums == {"one.bin": "a" * 64, "two.bin": "b" * 64}


def test_the_token_goes_to_the_api_and_never_to_asset_downloads(monkeypatch):
    sent = []
    monkeypatch.setattr(
        repin_firmware,
        "_request",
        lambda url, token, accept=None: sent.append((url, token)) or b"[]",
    )
    api, fetch = repin_firmware.github("secret")
    api("/repos/DrewFerg11/split-flap/releases")
    fetch("https://example.invalid/asset.bin")
    assert sent == [
        ("https://api.github.com/repos/DrewFerg11/split-flap/releases", "secret"),
        ("https://example.invalid/asset.bin", None),
    ]


def test_a_redirect_to_another_host_drops_the_token():
    handler = repin_firmware._KeepTokenAtHome()
    request = repin_firmware.urllib.request.Request(
        "https://api.github.com/x", headers={"Authorization": "Bearer secret"}
    )
    away = handler.redirect_request(request, None, 302, "Found", {}, "https://cdn.example/x")
    home = handler.redirect_request(request, None, 302, "Found", {}, "https://api.github.com/y")
    assert not away.has_header("Authorization")
    assert home.get_header("Authorization") == "Bearer secret"


def test_a_release_recut_under_the_pinned_tag_is_refused(pins, monkeypatch):
    manifest, pin = pins
    api, fetch = fake_github([release("fw/controller/v0.1.0-rc.7")])
    monkeypatch.setitem(COMMITS, "fw/controller/v0.1.0-rc.7", "a" * 40)
    with pytest.raises(repin_firmware.RepinError, match="re-cut"):
        repin_firmware.repin(manifest, pin, api, fetch)


def test_an_older_release_needs_allow_older(pins):
    manifest, pin = pins
    releases = [release("fw/controller/v0.1.0-rc.6"), release("fw/controller/v0.1.0-rc.7")]
    tag = "fw/controller/v0.1.0-rc.6"
    with pytest.raises(repin_firmware.RepinError, match="--allow-older"):
        repin_firmware.repin(manifest, pin, *fake_github(releases), tag=tag)
    result = repin_firmware.repin(manifest, pin, *fake_github(releases), tag=tag, allow_older=True)
    assert result["changed"] is True
    assert json.loads(pin.read_text())["ref"] == tag


def test_a_pin_the_fetch_tool_would_refuse_is_never_written(pins):
    manifest, pin = pins
    before = manifest.read_text(), pin.read_text()
    bad = release("fw/controller/v0.1.0-rc.8", prefix="not:a:plain:name")
    with pytest.raises(repin_firmware.RepinError, match="would not load"):
        repin_firmware.repin(manifest, pin, *fake_github([bad]))
    assert (manifest.read_text(), pin.read_text()) == before
