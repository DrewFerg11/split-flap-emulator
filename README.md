# split-flap-emulator

[![CI / Test](https://img.shields.io/github/actions/workflow/status/DrewFerg11/split-flap-emulator/ci-test.yml?branch=main&label=CI%20%2F%20Test&logo=github)](https://github.com/DrewFerg11/split-flap-emulator/actions/workflows/ci-test.yml)
[![CI / QEMU](https://img.shields.io/github/actions/workflow/status/DrewFerg11/split-flap-emulator/ci-qemu.yml?branch=main&label=CI%20%2F%20QEMU&logo=github)](https://github.com/DrewFerg11/split-flap-emulator/actions/workflows/ci-qemu.yml)
[![nightly](https://img.shields.io/github/actions/workflow/status/DrewFerg11/split-flap-emulator/ci-nightly.yml?branch=main&label=nightly&logo=github)](https://github.com/DrewFerg11/split-flap-emulator/actions/workflows/ci-nightly.yml)
[![Release](https://img.shields.io/github/v/release/DrewFerg11/split-flap-emulator?include_prereleases&logo=github)](https://github.com/DrewFerg11/split-flap-emulator/releases)
[![Container](https://img.shields.io/badge/container-ghcr.io-2496ED?logo=docker&logoColor=white)](https://github.com/DrewFerg11/split-flap-emulator/pkgs/container/split-flap-emulator)
[![Python](https://img.shields.io/python/required-version-toml?tomlFilePath=https%3A%2F%2Fraw.githubusercontent.com%2FDrewFerg11%2Fsplit-flap-emulator%2Fmain%2Fpyproject.toml&logo=python&logoColor=white)](pyproject.toml)
[![License](https://img.shields.io/github/license/DrewFerg11/split-flap-emulator)](LICENSE)
[![Issues](https://img.shields.io/github/issues/DrewFerg11/split-flap-emulator?logo=github)](https://github.com/DrewFerg11/split-flap-emulator/issues)
[![Last commit](https://img.shields.io/github/last-commit/DrewFerg11/split-flap-emulator?logo=github)](https://github.com/DrewFerg11/split-flap-emulator/commits/main)
[![Discord](https://img.shields.io/badge/dynamic/json?url=https%3A%2F%2Fdiscord.com%2Fapi%2Fv9%2Finvites%2FBp3BUVTgJx%3Fwith_counts%3Dtrue&query=%24.approximate_member_count&suffix=%20members&label=Discord&logo=discord&logoColor=white&color=5865F2)](https://discord.gg/Bp3BUVTgJx)

An emulator for the [split-flap](https://github.com/DrewFerg11/split-flap) display hardware, so firmware changes
can be tested before they reach real boards.

The emulator runs the real controller and module firmware against emulated hardware. It does not re-implement
the firmware's logic. A model of the physical system (motor, encoder, flap drum, hall sensor, motor-current sense,
and the RS-485 bus between the controller and the modules) stands in for the electronics and mechanics, and
tests drive the display the way a user or host application does, then check what the virtual drums show.

## What it does

Two modes share one physical model, one bus model and one scenario format:

- **Native:** the controller and module firmware source is built for the PC against hardware shims. It is
  fast and runs a full wall: the 21 by 3 table of 63 modules is one of the checked scenarios.
- **QEMU:** the firmware repository's released ESP32-S3 controller image runs unchanged on an emulated CPU,
  with the bus model attached to its UART and pins and native modules on the bus. It checks the binary that
  ships, and is part of the release gate.

Scenarios drive the controller's serial console and check what the virtual drums show. The checked-in set
covers enumeration across rows, homing, flap moves, calibration, stalls, bus noise and timeouts, sensor and
motor faults, power loss and brownout, the PY32's 16-bit encoder wrap and the module self-test. Every move
lands within a few encoder counts of its target, and a QEMU run ends within a hundredth of a flap of the same
scenario in native mode.

The firmware repository runs the native scenarios on every pull request that changes the controller, module
or bus code, and this repository's nightly run tests the firmware's `main` branch, with a soak over many
random seeds and every scenario checked against its reviewed baseline.

The command-line tool is `sfemu`.

## Get started

The [user guide](docs/guide/index.md) covers installing the tool or the [container image](docs/container.md),
describing a wall, writing scenarios and reading a run's output. [Known limits](docs/guide/limits.md) says what
the emulator does not check.

Questions and ideas: the split-flap [Discord](https://discord.gg/Bp3BUVTgJx).

## Not in scope

Emulating the PCBs electrically, the hardware CAD, and the display applications.

## License

GPL-2.0-only. See [LICENSE](LICENSE).
