"""Boot the released controller image under QEMU and check its console.

Runs only when the QEMU pieces exist, so an ordinary ``pytest`` stays fast. The
environment names them (see ``qemu_console``): SFEMU_QEMU_LAUNCHER,
SFEMU_QEMU_LIB, SFEMU_QEMU_SRC and SFEMU_FLASH_IMAGE.
"""

from __future__ import annotations

import subprocess

import pytest

from qemu_console import Console, missing_pieces, start_launcher

pytestmark = pytest.mark.skipif(
    bool(missing_pieces()),
    reason="QEMU boot test needs " + ", ".join(missing_pieces()),
)

BOOT_TIMEOUT_S = 90
HELP_TIMEOUT_S = 30
BUS_TIMEOUT_S = 120
BANNER = "Split-flap controller (modules over RS-485)"


@pytest.fixture
def start_console(tmp_path):
    """Start the launcher on the controller image; returns a console factory.

    ``modules`` attaches that many stand-in modules to the bus (the launcher's
    --modules option); zero leaves the bus unattached.
    """
    processes: list[subprocess.Popen] = []

    def start(modules: int = 0) -> Console:
        args = ["--modules", str(modules)] if modules else []
        return start_launcher(tmp_path, processes, args)

    yield start
    for process in processes:
        process.kill()
        process.wait()


def test_controller_boots_and_answers_help(start_console):
    console = start_console()
    banner = console.wait_for(BANNER, BOOT_TIMEOUT_S)
    assert "? for commands" in banner
    console.send("?\n")
    console.wait_for("Split-flap controller - modules over RS-485", HELP_TIMEOUT_S)
    console.wait_for("STOP ALL", HELP_TIMEOUT_S)


def test_console_commands_reach_the_modules_and_replies_return(start_console):
    """enum places the stand-in modules over the ENUM chain and scan finds them."""
    modules = 3
    console = start_console(modules)
    console.wait_for(BANNER, BOOT_TIMEOUT_S)
    console.send("enum\n")
    console.wait_for(f"{modules} modules placed", BUS_TIMEOUT_S)
    console.send("scan 5\n")
    console.wait_for(f"{modules} modules found", BUS_TIMEOUT_S)
