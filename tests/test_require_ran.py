"""The skip guard CI / QEMU applies to its test report."""

import importlib.util
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("require_ran", ROOT / "tools" / "require_ran.py")
require_ran = importlib.util.module_from_spec(spec)
sys.modules["require_ran"] = require_ran
spec.loader.exec_module(require_ran)


def report(tmp_path, **suite):
    attributes = " ".join(f'{name}="{value}"' for name, value in suite.items())
    path = tmp_path / "report.xml"
    path.write_text(f'<testsuites><testsuite name="pytest" {attributes}/></testsuites>')
    return str(path)


def test_a_report_with_tests_and_no_skips_passes(tmp_path):
    assert require_ran.main([report(tmp_path, tests=5, skipped=0, failures=0, errors=0)]) == 0


def test_any_skip_fails(tmp_path):
    assert require_ran.main([report(tmp_path, tests=5, skipped=1, failures=0, errors=0)]) == 1


def test_a_report_that_ran_nothing_fails(tmp_path):
    assert require_ran.main([report(tmp_path, tests=0, skipped=0)]) == 1


def test_failures_and_errors_fail(tmp_path):
    assert require_ran.main([report(tmp_path, tests=3, failures=1)]) == 1
    assert require_ran.main([report(tmp_path, tests=3, errors=1)]) == 1


def test_a_bare_testsuite_root_is_read(tmp_path):
    path = tmp_path / "report.xml"
    path.write_text('<testsuite name="pytest" tests="2" skipped="0" failures="0" errors="0"/>')
    assert require_ran.counts(str(path)) == (2, 0, 0)
