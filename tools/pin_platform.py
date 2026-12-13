#!/usr/bin/env python3
"""Write a copy of a PlatformIO config that builds on the emulator's platform version.

An older firmware's ``platformio.ini`` names ``platform = espressif32`` without a
version, so the Arduino core and mbedTLS a build uses depend on the day it runs.
The emulator pins the platform itself and builds from this derived copy, leaving
the firmware tree untouched. A newer firmware pins the platform on that line
itself; the copy then keeps it when it is the version the emulator expects.

The config must hold exactly one ``platform = espressif32`` line. A firmware
change to that line is therefore reviewed instead of silently building something
else: a renamed or duplicated line is an error, and so is a firmware pinned to a
different version than the emulator's (update ``qemu/controller.json`` once the
new version has been reviewed). A trailing ``;`` comment on the line is kept.

Usage: pin_platform.py SOURCE TARGET PLATFORM     (PLATFORM like espressif32@8.0.0)

Exit codes: 0 on success, 2 when the line is not found exactly once or an
argument is unusable.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

LINE = re.compile(
    r"(?m)^(platform\s*=\s*)espressif32(?:[ \t]*@[ \t]*(\d+\.\d+\.\d+))?([ \t]*(?:;.*)?)$"
)


def pin_platform(text: str, platform: str) -> str:
    """Return ``text`` with its single platform line on the version ``platform``."""
    if not re.fullmatch(r"espressif32@\d+\.\d+\.\d+", platform):
        raise ValueError(f"platform must look like espressif32@X.Y.Z, got {platform!r}")
    wanted = platform.split("@", 1)[1]

    def replace(match: re.Match) -> str:
        found = match.group(2)
        if found is None:
            return match.group(1) + platform + match.group(3)
        if found != wanted:
            raise ValueError(
                f"the firmware pins espressif32@{found} but the emulator builds {platform}; "
                "review the firmware's platform and update qemu/controller.json"
            )
        return match.group(0)

    result, count = LINE.subn(replace, text)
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
