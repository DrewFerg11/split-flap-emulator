#!/usr/bin/env python3
"""Fail unless a pytest JUnit report ran at least one test and skipped none.

A test that is skipped has checked nothing, so a CI job that exists to run a set
of tests must not pass because they all skipped.

Usage: require_ran.py REPORT.xml
Exit codes: 0 when tests ran with no skip, failure or error; 1 otherwise.
"""

from __future__ import annotations

import sys
import xml.etree.ElementTree as ET


def counts(path: str) -> tuple[int, int, int]:
    """Tests, skipped, and failed (failures plus errors) in a JUnit report."""
    root = ET.parse(path).getroot()
    suites = [root] if root.tag == "testsuite" else list(root.iter("testsuite"))
    tests = sum(int(s.get("tests", 0)) for s in suites)
    skipped = sum(int(s.get("skipped", 0)) for s in suites)
    failed = sum(int(s.get("failures", 0)) + int(s.get("errors", 0)) for s in suites)
    return tests, skipped, failed


def main(argv: list[str]) -> int:
    if len(argv) != 1:
        print(__doc__.strip().splitlines()[-2], file=sys.stderr)
        return 1
    tests, skipped, failed = counts(argv[0])
    print(f"{tests} tests, {skipped} skipped, {failed} failed")
    return 0 if tests > 0 and skipped == 0 and failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
