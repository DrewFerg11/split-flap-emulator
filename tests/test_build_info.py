"""Tests for the build identity: digests, generation, and CLI validation."""

from __future__ import annotations

import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

from split_flap_emulator import buildinfo, cli
from test_fetch_firmware import make_fixture_repository

REPO_ROOT = Path(__file__).resolve().parents[1]

GENERATOR = REPO_ROOT / "tools" / "build_info.py"

FETCH_SCRIPT = REPO_ROOT / "tools" / "fetch_firmware.py"


COMMIT_40 = "a" * 40

EMPTY_DIGEST = hashlib.sha256(b"").hexdigest()


def run_fetch(**kwargs: object) -> dict:
    """Run the fetch script with keyword arguments as its options."""

    argv = [sys.executable, str(FETCH_SCRIPT)]

    for key, value in kwargs.items():
        argv += [f"--{key.replace('_', '-')}", str(value)]

    proc = subprocess.run(argv, capture_output=True, text=True)

    assert proc.returncode == 0, proc.stderr

    return json.loads(proc.stdout)


def run_generator(*args: str) -> subprocess.CompletedProcess[str]:

    proc = subprocess.run(
        [sys.executable, str(GENERATOR), *args],
        capture_output=True,
        text=True,
    )

    assert proc.returncode == 0, proc.stderr

    return proc


def make_repo_root(root: Path) -> Path:
    """A minimal repository root: fetch script, empty digest trees, pin file."""

    (root / "tools").mkdir(parents=True)

    shutil.copy(FETCH_SCRIPT, root / "tools" / "fetch_firmware.py")

    (root / "shims").mkdir()

    (root / "core").mkdir()

    return root


def write_fetch_json(path: Path, **overrides: object) -> Path:

    record = {
        "source": "fresh",
        "repository": "https://firmware.invalid/repo.git",
        "ref": "main",
        "commit": COMMIT_40,
        "dirty": False,
        "path": "/cache/firmware",
    }

    record.update(overrides)

    path.write_text(json.dumps(record), encoding="utf-8")

    return path


def generate_into(root: Path, fetch: Path, out: Path, *extra: str) -> dict:

    run_generator(
        "--fetch",
        str(fetch),
        "--repo-root",
        str(root),
        "--compiler",
        "gcc test 9.9",
        "--out",
        str(out),
        "--define",
        "X=1",
        "--define",
        "A=2",
        *extra,
    )

    return json.loads(out.read_text(encoding="utf-8"))


def validate_args(info_path: Path, root: Path, fixture: Path) -> list[str]:

    return [
        "build-info",
        "validate",
        str(info_path),
        "--repo-root",
        str(root),
        "--local",
        str(fixture),
    ]


def test_empty_tree_has_the_empty_digest(tmp_path: Path) -> None:

    assert buildinfo.digest_tree(tmp_path / "missing") == EMPTY_DIGEST

    assert buildinfo.digest_tree(tmp_path) == EMPTY_DIGEST


def test_digest_changes_with_content_not_path_order(tmp_path: Path) -> None:

    (tmp_path / "sub").mkdir(parents=True)

    (tmp_path / "z.txt").write_text("z", encoding="utf-8")

    (tmp_path / "sub" / "a.txt").write_text("a", encoding="utf-8")

    created_late = buildinfo.digest_tree(tmp_path)

    # Creating the same content in a different order yields the same digest.

    other = tmp_path / "other-tree"

    other.mkdir()

    (other / "z.txt").write_text("z", encoding="utf-8")

    (other / "sub").mkdir()

    (other / "sub" / "a.txt").write_text("a", encoding="utf-8")

    assert buildinfo.digest_tree(other) == created_late

    # Adding one file changes the digest.

    (tmp_path / "new.txt").write_text("x", encoding="utf-8")

    assert buildinfo.digest_tree(tmp_path) != created_late


def test_generator_output_is_byte_deterministic(tmp_path: Path) -> None:

    root = make_repo_root(tmp_path / "root")

    fetch = write_fetch_json(tmp_path / "fetch.json")

    header_one = tmp_path / "h1.gen.h"

    header_two = tmp_path / "h2.gen.h"

    one = generate_into(root, fetch, tmp_path / "out" / "b1.json", "--header", str(header_one))

    two = generate_into(root, fetch, tmp_path / "out" / "b2.json", "--header", str(header_two))

    assert one == two

    one_json = tmp_path / "out" / "b1.json"

    two_json = tmp_path / "out" / "b2.json"

    assert one_json.read_bytes() == two_json.read_bytes()

    assert header_one.read_bytes() == header_two.read_bytes()

    # Defines are recorded sorted by name, whatever their command-line order.

    assert one["build"]["defines"] == {"A": "2", "X": "1"}


def test_records_dirty_and_clean_builds(tmp_path: Path) -> None:

    root = make_repo_root(tmp_path / "root")

    clean_fetch = write_fetch_json(tmp_path / "clean.json")

    dirty_fetch = write_fetch_json(tmp_path / "dirty.json", dirty=True, source="local")

    clean = generate_into(root, clean_fetch, tmp_path / "clean.json")

    dirty = generate_into(root, dirty_fetch, tmp_path / "dirty.json")

    assert clean["firmware"]["dirty"] is False

    assert clean["firmware"]["source"] == "fresh"

    assert dirty["firmware"]["dirty"] is True

    assert dirty["firmware"]["source"] == "local"


def test_local_source_without_origin_keeps_null_repository(tmp_path: Path) -> None:
    """A local checkout with no origin reports null provenance."""
    root = make_repo_root(tmp_path / "root")
    fetch_path = write_fetch_json(
        tmp_path / "fetch.json",
        source="local",
        repository=None,
    )
    out = tmp_path / "info.json"
    info = generate_into(root, fetch_path, out, "--compiler", "gcc t")
    assert info["firmware"]["repository"] is None
    # The recorded identity survives structural validation with the null.
    assert cli.main(["build-info", "show", str(out)]) == 0


def test_c_header_carries_the_identity(tmp_path: Path) -> None:

    root = make_repo_root(tmp_path / "root")

    fetch = write_fetch_json(tmp_path / "fetch.json", dirty=True)

    header_path = tmp_path / "build-info.gen.h"

    info = generate_into(root, fetch, tmp_path / "info.json", "--header", str(header_path))

    header = header_path.read_text(encoding="utf-8")

    defines = {
        line.split(" ", 1)[1].split(" ", 1)[0]: line.split(" ", 1)[1].split(" ", 1)[1]
        for line in header.splitlines()
        if line.startswith("#define ")
    }

    assert defines["SFEMU_FIRMWARE_COMMIT"] == json.dumps(COMMIT_40)

    assert defines["SFEMU_FIRMWARE_DIRTY"] == "1"

    assert defines["SFEMU_EMULATOR_VERSION"] == json.dumps(info["emulator"]["version"])

    assert defines["SFEMU_DIGEST_CORE"] == json.dumps(info["digests"]["core"])


def test_cli_show_prints_the_identity(tmp_path: Path, capsys) -> None:

    root = make_repo_root(tmp_path / "root")

    fetch = write_fetch_json(tmp_path / "fetch.json")

    info_path = tmp_path / "info.json"

    info = generate_into(root, fetch, info_path)

    assert cli.main(["build-info", "show", str(info_path)]) == 0

    assert json.loads(capsys.readouterr().out) == info


def test_cli_validate_matches_derived_identity(tmp_path: Path) -> None:

    fixture = tmp_path / "fixture"

    head = make_fixture_repository(fixture)

    root = make_repo_root(tmp_path / "root")

    (root / "firmware.json").write_text(
        json.dumps({"repository": str(fixture), "ref": "main", "commit": head}),
        encoding="utf-8",
    )

    fetch = run_fetch(local=fixture, pin=root / "firmware.json")

    fetch_json = tmp_path / "fetch.json"

    fetch_json.write_text(json.dumps(fetch), encoding="utf-8")

    info_path = tmp_path / "info.json"

    generate_into(root, fetch_json, info_path)

    assert cli.main(validate_args(info_path, root, fixture)) == 0


def test_cli_validate_detects_tampering(tmp_path: Path, capsys) -> None:

    fixture = tmp_path / "fixture"

    head = make_fixture_repository(fixture)

    root = make_repo_root(tmp_path / "root")

    (root / "firmware.json").write_text(
        json.dumps({"repository": str(fixture), "ref": "main", "commit": head}),
        encoding="utf-8",
    )

    fetch = run_fetch(local=fixture, pin=root / "firmware.json")

    fetch_json = tmp_path / "fetch.json"

    fetch_json.write_text(json.dumps(fetch), encoding="utf-8")

    info_path = tmp_path / "info.json"

    info = generate_into(root, fetch_json, info_path)

    info["firmware"]["commit"] = "b" * 40

    info_path.write_text(json.dumps(info), encoding="utf-8")

    assert cli.main(validate_args(info_path, root, fixture)) == 1

    assert "firmware.commit" in capsys.readouterr().err


def test_cli_validate_reports_undeducible_identity(tmp_path: Path, capsys) -> None:

    bare = tmp_path / "bare"

    bare.mkdir()

    structurally_valid = {
        "schema": 1,
        "emulator": {"name": "split_flap_emulator", "version": "0.0.0"},
        "firmware": {
            "source": "local",
            "repository": "r",
            "ref": "main",
            "commit": COMMIT_40,
            "dirty": False,
        },
        "build": {"defines": {}, "compiler": "gcc"},
        "digests": {"algorithm": "sha256", "shims": EMPTY_DIGEST, "core": EMPTY_DIGEST},
    }

    info_path = tmp_path / "info.json"

    info_path.write_text(json.dumps(structurally_valid), encoding="utf-8")

    argv = ["build-info", "validate", str(info_path), "--repo-root", str(bare)]

    assert cli.main(argv) == 3

    assert "cannot derive" in capsys.readouterr().err


def test_digest_framing_separates_records(tmp_path: Path) -> None:
    """A file imitating a sibling's name and bytes digests differently."""
    honest = tmp_path / "honest"
    honest.mkdir()
    (honest / "a").write_bytes(b"hello")
    (honest / "b").write_bytes(b"world")

    forged = tmp_path / "forged"
    forged.mkdir()
    (forged / "a").write_bytes(b"hellob\0world")

    assert buildinfo.digest_tree(honest) != buildinfo.digest_tree(forged)


def prepared_identity(tmp_path: Path) -> tuple[Path, Path, Path, dict]:
    """A matching identity (local fixture source), its root and fixture."""
    fixture = tmp_path / "fixture"
    head = make_fixture_repository(fixture)
    root = make_repo_root(tmp_path / "root")
    (root / "firmware.json").write_text(
        json.dumps({"repository": str(fixture), "ref": "main", "commit": head}),
        encoding="utf-8",
    )
    fetch_json = tmp_path / "fetch.json"
    fetch_json.write_text(
        json.dumps(run_fetch(local=fixture, pin=root / "firmware.json")),
        encoding="utf-8",
    )
    info_path = tmp_path / "info.json"
    info = generate_into(root, fetch_json, info_path)
    return root, fixture, info_path, info


def test_cli_validate_checks_defines_and_compiler_when_given(tmp_path: Path, capsys) -> None:
    root, fixture, info_path, _ = prepared_identity(tmp_path)
    base = validate_args(info_path, root, fixture)

    assert cli.main([*base, "--define", "A=2", "--define", "X=1"]) == 0
    assert cli.main([*base, "--compiler", "gcc test 9.9"]) == 0

    assert cli.main([*base, "--define", "FAKE=1"]) == 1
    assert "build.defines" in capsys.readouterr().err
    assert cli.main([*base, "--compiler", "clang other"]) == 1
    assert "build.compiler" in capsys.readouterr().err


def test_structure_rejects_unknown_firmware_source(tmp_path: Path) -> None:
    _, _, _, info = prepared_identity(tmp_path)

    for bad in ("garbage", None):
        info["firmware"]["source"] = bad
        try:
            buildinfo.validate_structure(info)
        except buildinfo.BuildInfoError as exc:
            assert "firmware.source" in str(exc)
        else:
            raise AssertionError(f"source {bad!r} should be rejected")


def test_null_repository_needs_a_local_source(tmp_path: Path) -> None:
    _, _, _, info = prepared_identity(tmp_path)
    info["firmware"]["repository"] = None

    info["firmware"]["source"] = "local"
    buildinfo.validate_structure(info)

    for source in ("fresh", "cache"):
        info["firmware"]["source"] = source
        try:
            buildinfo.validate_structure(info)
        except buildinfo.BuildInfoError as exc:
            assert "firmware.repository" in str(exc)
        else:
            raise AssertionError(f"null repository with source {source!r} should fail")


def test_cli_validate_detects_provenance_swap(tmp_path: Path, capsys) -> None:
    """Claiming a fetched source for a local derivation is a mismatch."""
    root, fixture, info_path, info = prepared_identity(tmp_path)
    # A fetched record carries a repository, so the swap is structurally valid.
    info["firmware"]["source"] = "fresh"
    info["firmware"]["repository"] = "https://firmware.invalid/repo.git"
    info_path.write_text(json.dumps(info), encoding="utf-8")

    assert cli.main(validate_args(info_path, root, fixture)) == 1
    assert "firmware.source" in capsys.readouterr().err


def test_fresh_and_cache_sources_compare_equal() -> None:
    recorded = {"firmware": {"source": "fresh"}}
    assert buildinfo.diff({"firmware": {"source": "cache"}}, recorded) == []


def test_cli_validate_reports_bad_fetch_output(tmp_path: Path, capsys) -> None:
    root, _, info_path, _ = prepared_identity(tmp_path)
    (root / "tools" / "fetch_firmware.py").write_text("print('not json')\n", encoding="utf-8")

    argv = ["build-info", "validate", str(info_path), "--repo-root", str(root)]
    assert cli.main(argv) == 3
    assert "not valid JSON" in capsys.readouterr().err


def test_cli_usage_error_has_its_own_exit_status(capsys) -> None:
    assert cli.main(["build-info", "validate", "--no-such-flag"]) == 64
    assert "usage" in capsys.readouterr().err.lower()


def test_digest_order_is_plain_string_order(tmp_path: Path) -> None:
    """Upper case sorts before lower case on every OS (Path order does not)."""
    (tmp_path / "a.txt").write_bytes(b"lower")
    (tmp_path / "B.txt").write_bytes(b"upper")

    expected = hashlib.sha256()
    for name, content in (("B.txt", b"upper"), ("a.txt", b"lower")):
        expected.update(name.encode() + b"\0" + str(len(content)).encode() + b"\0" + content)

    assert buildinfo.digest_tree(tmp_path) == expected.hexdigest()


def test_binary_identity_file_is_an_unusable_file(tmp_path: Path, capsys) -> None:
    path = tmp_path / "info.json"
    path.write_bytes(b"\xff\xfe\x00not text")

    assert cli.main(["build-info", "show", str(path)]) == 2
    assert "not valid UTF-8" in capsys.readouterr().err


def test_cli_rejects_local_with_cache_dir(tmp_path: Path) -> None:
    argv = ["build-info", "validate", "--local", str(tmp_path), "--cache-dir", str(tmp_path)]
    assert cli.main(argv) == 64


def test_cli_validate_notes_unchecked_build_inputs(tmp_path: Path, capsys) -> None:
    root, fixture, info_path, _ = prepared_identity(tmp_path)

    assert cli.main(validate_args(info_path, root, fixture)) == 0
    err = capsys.readouterr().err
    assert "build.defines not checked" in err
    assert "build.compiler not checked" in err

    argv = [*validate_args(info_path, root, fixture), "--compiler", "gcc test 9.9"]
    assert cli.main(argv) == 0
    err = capsys.readouterr().err
    assert "build.defines not checked" in err
    assert "build.compiler not checked" not in err


def test_c_header_rejects_non_ascii_values(tmp_path: Path) -> None:
    _, _, _, info = prepared_identity(tmp_path)
    info["build"]["compiler"] = "gcc café"

    try:
        buildinfo.to_c_header(info)
    except buildinfo.BuildInfoError as exc:
        assert "printable ASCII" in str(exc)
    else:
        raise AssertionError("non-ASCII header value should be rejected")


def test_generator_rejects_non_ascii_before_writing(tmp_path: Path) -> None:
    root = make_repo_root(tmp_path / "root")
    fetch = write_fetch_json(tmp_path / "fetch.json", ref="café")
    out = tmp_path / "info.json"
    header = tmp_path / "h.h"

    proc = subprocess.run(
        [
            sys.executable,
            str(GENERATOR),
            "--fetch",
            str(fetch),
            "--repo-root",
            str(root),
            "--compiler",
            "gcc",
            "--out",
            str(out),
            "--header",
            str(header),
        ],
        capture_output=True,
        text=True,
    )

    assert proc.returncode == 2
    assert "printable ASCII" in proc.stderr
    assert not out.exists() and not header.exists()


def run_generator_raw(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(GENERATOR), *args],
        capture_output=True,
        text=True,
    )


def test_generator_rejects_invalid_fetch_record(tmp_path: Path) -> None:
    """A malformed fetch record fails generation instead of shipping."""
    root = make_repo_root(tmp_path / "root")

    for overrides in ({"dirty": "false"}, {"commit": None}):
        fetch = write_fetch_json(tmp_path / "fetch.json", **overrides)
        out = tmp_path / "info.json"
        header = tmp_path / "h.h"
        proc = run_generator_raw(
            "--fetch",
            str(fetch),
            "--repo-root",
            str(root),
            "--compiler",
            "gcc",
            "--out",
            str(out),
            "--header",
            str(header),
        )
        assert proc.returncode == 2, overrides
        assert "not a valid identity" in proc.stderr
        assert not out.exists() and not header.exists()


def test_cli_validate_reports_invalid_derived_record_as_derivation(tmp_path: Path, capsys) -> None:
    root, _, info_path, _ = prepared_identity(tmp_path)
    (root / "tools" / "fetch_firmware.py").write_text(
        'print(\'{"source": "local", "repository": "r", "ref": "main", '
        '"commit": "nope", "dirty": false}\')\n',
        encoding="utf-8",
    )

    argv = ["build-info", "validate", str(info_path), "--repo-root", str(root)]
    assert cli.main(argv) == 3
    assert "invalid record" in capsys.readouterr().err


def test_c_header_marks_unknown_repository(tmp_path: Path) -> None:
    root = make_repo_root(tmp_path / "root")
    header = tmp_path / "h.h"
    fetch = write_fetch_json(tmp_path / "fetch.json", source="local", repository=None)
    generate_into(root, fetch, tmp_path / "info.json", "--header", str(header))

    text = header.read_text(encoding="utf-8")
    assert '#define SFEMU_FIRMWARE_REPOSITORY ""' in text
    assert "#define SFEMU_FIRMWARE_REPOSITORY_KNOWN 0" in text
    assert "None" not in text

    known = tmp_path / "known.h"
    fetch = write_fetch_json(tmp_path / "fetch2.json")
    generate_into(root, fetch, tmp_path / "info2.json", "--header", str(known))
    assert "#define SFEMU_FIRMWARE_REPOSITORY_KNOWN 1" in known.read_text(encoding="utf-8")


def test_emulator_name_is_validated_and_compared(tmp_path: Path, capsys) -> None:
    root, fixture, info_path, info = prepared_identity(tmp_path)

    for bad in (None, ""):
        broken = json.loads(json.dumps(info))
        broken["emulator"]["name"] = bad
        try:
            buildinfo.validate_structure(broken)
        except buildinfo.BuildInfoError as exc:
            assert "emulator.name" in str(exc)
        else:
            raise AssertionError(f"emulator.name {bad!r} should be rejected")

    info["emulator"]["name"] = "something_else"
    info_path.write_text(json.dumps(info), encoding="utf-8")
    assert cli.main(validate_args(info_path, root, fixture)) == 1
    assert "emulator.name" in capsys.readouterr().err
