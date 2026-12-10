"""Fixture adapter for the production QEMU console launcher."""

from pathlib import Path
from subprocess import Popen

from split_flap_emulator.qemu_console import Console, missing_pieces
from split_flap_emulator.qemu_console import start_launcher as _start_launcher

__all__ = ["Console", "missing_pieces", "start_launcher"]


def start_launcher(tmp_path: Path, processes: list[Popen], launcher_args: list[str]) -> Console:
    console = _start_launcher(tmp_path / f"flash-{len(processes)}.bin", launcher_args)
    processes.append(console.process)
    return console
