#!/usr/bin/env python3
"""Write a copy of a PlatformIO config with the unpinned platform line pinned.

The firmware's ``platformio.ini`` names ``platform = espressif32`` without a
version, so the Arduino core and mbedTLS a build uses depend on the day it runs.
The emulator pins the platform itself and builds from this derived copy, leaving
the firmware tree untouched.

The substitution must match exactly one ``platform = espressif32`` line. A
firmware change to that line (pinned, renamed, or duplicated) is therefore an
error here, so a pin bump is reviewed instead of silently building something
else.

Usage: pin_platform.py SOURCE TARGET PLATFORM     (PLATFORM like espressif32@8.0.0)

Exit codes: 0 on success, 2 when the line is not found exactly once or an
argument is unusable.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

LINE = re.compile(r"(?m)^(platform\s*=\s*)espressif32[ \t]*$")


def pin_platform(text: str, platform: str) -> str:
    """Return ``text`` with its single unpinned platform line replaced."""
    if not re.fullmatch(r"espressif32@\d+\.\d+\.\d+", platform):
        raise ValueError(f"platform must look like espressif32@X.Y.Z, got {platform!r}")
    result, count = LINE.subn(lambda match: match.group(1) + platform, text)
    if count != 1:
        raise ValueError(f"expected exactly one 'platform = espressif32' line, found {count}")
    return result


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        print(__doc__.split("\n\n")[2], file=sys.stderr)
        return 2
    source, target, platform = argv
    try:
        text = Path(source).read_text(encoding="utf-8")
        pinned = pin_platform(text, platform)
    except (OSError, ValueError) as error:
        print(f"pin_platform: {source}: {error}", file=sys.stderr)
        return 2
    Path(target).write_text(pinned, encoding="utf-8", newline="")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
