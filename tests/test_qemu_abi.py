"""Tests for the QEMU callback-ABI checker against fixture source trees."""

from __future__ import annotations

import json
import shutil
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
CHECKER = REPO_ROOT / "tools" / "check_qemu_abi.py"
RECORD = REPO_ROOT / "qemu" / "abi.json"
HEADER = REPO_ROOT / "qemu" / "abi.h"


def make_source(tmp_path: Path, *, mutate=None) -> Path:
    """Write a fixture QEMU tree whose declarations match the record."""
    record = json.loads(RECORD.read_text(encoding="utf-8"))
    fields = list(record["callbacks"]["fields"])
    if mutate is not None:
        fields = mutate(fields)
    by_file: dict[str, list[str]] = {}
    for export in record["exports"]:
        by_file.setdefault(export["file"], []).append(export["prototype"])
    by_file.setdefault(record["callbacks"]["file"], []).append(
        "typedef struct {\n    " + "\n    ".join(fields) + "\n} callbacks_t;"
    )
    for struct in record["structs"]:
        by_file.setdefault(struct["file"], []).append(
            f"struct {struct['name']} {{\n    " + "\n    ".join(struct["fields"]) + "\n};"
        )
    for constant in record["constants"]:
        by_file.setdefault(constant["file"], []).append(constant["declaration"])
    for name, lines in by_file.items():
        path = tmp_path / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return tmp_path


def run_checker(source: Path, *extra: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, str(CHECKER), "--source", str(source), *extra],
        cwd=REPO_ROOT,
        capture_output=True,
        text=True,
    )


def test_matching_source_passes(tmp_path):
    result = run_checker(make_source(tmp_path))
    assert result.returncode == 0, result.stderr
    assert "matches the pinned source" in result.stdout


def test_reformatted_source_still_passes(tmp_path):
    source = make_source(tmp_path)
    path = source / "hw/xtensa/esp32_picsimlab.c"
    path.write_text(path.read_text().replace("int pin, int value", "int  pin,\n  int value"))
    assert run_checker(source).returncode == 0


def test_reordered_field_is_a_mismatch(tmp_path):
    source = make_source(tmp_path, mutate=lambda f: [f[1], f[0], *f[2:]])
    result = run_checker(source)
    assert result.returncode == 1
    assert "callbacks_t differs" in result.stderr


def test_added_field_is_a_mismatch(tmp_path):
    source = make_source(tmp_path, mutate=lambda f: [*f, "void (*extra)(int a);"])
    assert run_checker(source).returncode == 1


def test_retyped_field_is_a_mismatch(tmp_path):
    source = make_source(
        tmp_path, mutate=lambda f: [f[0].replace("int value", "long value"), *f[1:]]
    )
    assert run_checker(source).returncode == 1


def test_changed_prototype_is_a_mismatch(tmp_path):
    source = make_source(tmp_path)
    path = source / "include/sysemu/sysemu.h"
    path.write_text(
        path.read_text().replace("int qemu_main_loop(void)", "void qemu_main_loop(void)")
    )
    result = run_checker(source)
    assert result.returncode == 1
    assert "prototype not found" in result.stderr


def test_changed_timer_struct_is_a_mismatch(tmp_path):
    source = make_source(tmp_path)
    path = source / "include/qemu/timer.h"
    path.write_text(path.read_text().replace("int scale;", "int scale;\n    int extra;"))
    result = run_checker(source)
    assert result.returncode == 1
    assert "struct QEMUTimer differs" in result.stderr


def test_changed_constant_is_a_mismatch(tmp_path):
    source = make_source(tmp_path)
    path = source / "include/qemu/timer.h"
    path.write_text(path.read_text().replace("QEMU_CLOCK_VIRTUAL = 1,", "QEMU_CLOCK_VIRTUAL = 2,"))
    result = run_checker(source)
    assert result.returncode == 1
    assert "QEMU_CLOCK_VIRTUAL not as recorded" in result.stderr


def test_header_that_drifts_from_the_record_fails(tmp_path):
    source = make_source(tmp_path)
    header = tmp_path / "abi.h"
    header.write_text(HEADER.read_text().replace("const short int *pinmap;", ""))
    result = run_checker(source, "--header", str(header))
    assert result.returncode == 1
    assert str(header) in result.stderr


def test_missing_source_file_is_an_input_error(tmp_path):
    result = run_checker(tmp_path)
    assert result.returncode == 2


def test_library_exports_are_checked(tmp_path):
    if shutil.which("nm") is None or shutil.which("cc") is None:
        return
    record = json.loads(RECORD.read_text(encoding="utf-8"))
    names = [e["name"] for e in record["exports"]]
    source = make_source(tmp_path / "src")
    c_file = tmp_path / "lib.c"

    def build(defined: list[str]) -> Path:
        c_file.write_text("".join(f"int {n}(void) {{ return 0; }}\n" for n in defined))
        library = tmp_path / "libfake.so"
        subprocess.run(["cc", "-shared", "-fPIC", "-o", str(library), str(c_file)], check=True)
        return library

    good = run_checker(source, "--library", str(build(names)))
    assert good.returncode == 0, good.stderr
    bad = run_checker(source, "--library", str(build(names[:-1])))
    assert bad.returncode == 1
    assert names[-1] in bad.stderr
