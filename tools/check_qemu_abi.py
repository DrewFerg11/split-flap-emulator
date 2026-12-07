#!/usr/bin/env python3
"""Check the pinned QEMU source and library against the recorded callback ABI.

The launcher registers a table of callbacks (``callbacks_t``) with the QEMU
library before ``qemu_init`` and calls a handful of exported functions. Both
are an ABI the pinned source defines, so a pin bump must prove they did not
change. ``qemu/abi.json`` records the expected struct fields and prototypes;
this script compares them with:

  * the QEMU source tree (``--source``): the callback table, every recorded
    prototype, struct layout (the launcher sizes its timer storage from it)
    and constant;
  * the launcher header (``--header``, default ``qemu/abi.h``): the struct the
    launcher compiles against, between its ``SFEMU-ABI`` markers;
  * optionally the built library (``--library``): every exported name is a
    defined dynamic symbol.

Comparison ignores whitespace, so reformatting upstream is not a change but a
reordered, added, removed or retyped field is.

Exit codes: 0 when everything matches, 1 on any mismatch, 2 on a usage or
input error (missing file, unreadable record).
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

DEFAULT_RECORD = Path("qemu") / "abi.json"
DEFAULT_HEADER = Path("qemu") / "abi.h"


class InputError(Exception):
    """A missing or unreadable input, as opposed to an ABI mismatch."""


def compact(text: str) -> str:
    """Drop all whitespace so layout changes do not register as ABI changes."""
    return re.sub(r"\s+", "", text)


def read_text(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except OSError as error:
        raise InputError(f"cannot read {path}: {error}") from error


def struct_body(text: str, name: str, where: str, keyword: str = "typedef") -> str:
    """Return the compacted body of a struct declaration.

    ``keyword`` is ``typedef`` for ``typedef struct { ... } <name>;`` and
    ``struct`` for ``struct <name> { ... };``.
    """
    if keyword == "typedef":
        pattern = r"typedef\s+struct\s*\{(.*?)\}\s*" + re.escape(name) + r"\s*;"
        shown = f"typedef struct {{...}} {name};"
    else:
        pattern = r"struct\s+" + re.escape(name) + r"\s*\{(.*?)\}\s*;"
        shown = f"struct {name} {{...}};"
    match = re.search(pattern, text, re.S)
    if match is None:
        raise InputError(f"{where}: no '{shown}' found")
    # Comments inside the body are not part of the layout.
    body = re.sub(r"/\*.*?\*/|//[^\n]*", "", match.group(1), flags=re.S)
    return compact(body)


def check(record: dict, source: Path, header: Path, library: Path | None) -> list[str]:
    """Return a list of mismatch descriptions; empty means the ABI matches."""
    problems: list[str] = []
    callbacks = record["callbacks"]
    expected = compact("".join(callbacks["fields"]))

    source_file = source / callbacks["file"]
    actual = struct_body(read_text(source_file), callbacks["struct"], str(source_file))
    if actual != expected:
        problems.append(
            f"{source_file}: {callbacks['struct']} differs from qemu/abi.json "
            f"(source has {actual!r}, record has {expected!r})"
        )

    header_text = read_text(header)
    begin, end = header_text.find("SFEMU-ABI-BEGIN"), header_text.find("SFEMU-ABI-END")
    if begin < 0 or end < begin:
        raise InputError(f"{header}: SFEMU-ABI-BEGIN/END markers missing")
    header_body = struct_body(header_text[begin:end], callbacks["struct"], str(header))
    if header_body != expected:
        problems.append(
            f"{header}: {callbacks['struct']} differs from qemu/abi.json "
            f"(header has {header_body!r}, record has {expected!r})"
        )

    for export in record["exports"]:
        path = source / export["file"]
        if compact(export["prototype"]) not in compact(read_text(path)):
            problems.append(f"{path}: prototype not found: {export['prototype']}")

    for struct in record.get("structs", []):
        path = source / struct["file"]
        expected_fields = compact("".join(struct["fields"]))
        actual_fields = struct_body(read_text(path), struct["name"], str(path), struct["keyword"])
        if actual_fields != expected_fields:
            problems.append(
                f"{path}: struct {struct['name']} differs from qemu/abi.json "
                f"(source has {actual_fields!r}, record has {expected_fields!r})"
            )

    for constant in record.get("constants", []):
        path = source / constant["file"]
        if compact(constant["declaration"]) not in compact(read_text(path)):
            problems.append(
                f"{path}: {constant['name']} not as recorded: {constant['declaration']}"
            )

    if library is not None:
        problems.extend(check_library(record, library))
    return problems


def check_library(record: dict, library: Path) -> list[str]:
    """Every recorded export must be a defined dynamic symbol of the library."""
    try:
        listing = subprocess.run(
            ["nm", "-D", "--defined-only", str(library)],
            check=True,
            capture_output=True,
            text=True,
        ).stdout
    except (OSError, subprocess.CalledProcessError) as error:
        raise InputError(f"cannot list symbols of {library}: {error}") from error
    defined = {line.split()[-1] for line in listing.splitlines() if line.strip()}
    return [
        f"{library}: exported symbol missing: {export['name']}"
        for export in record["exports"]
        if export["name"] not in defined
    ]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--source", type=Path, required=True, help="pinned QEMU source tree")
    parser.add_argument("--record", type=Path, default=DEFAULT_RECORD, help="ABI record")
    parser.add_argument("--header", type=Path, default=DEFAULT_HEADER, help="launcher ABI header")
    parser.add_argument("--library", type=Path, help="built library to check exports of")
    args = parser.parse_args(argv)
    try:
        record = json.loads(read_text(args.record))
        problems = check(record, args.source, args.header, args.library)
    except (InputError, json.JSONDecodeError, KeyError) as error:
        print(f"check_qemu_abi: {error}", file=sys.stderr)
        return 2
    for problem in problems:
        print(f"check_qemu_abi: {problem}", file=sys.stderr)
    if problems:
        return 1
    print(f"callback ABI {record['abi_version']} matches the pinned source")
    return 0


if __name__ == "__main__":
    sys.exit(main())
