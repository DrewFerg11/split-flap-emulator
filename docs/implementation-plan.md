# Implementation plan

This plan breaks the emulator into phases. Each phase becomes a set of GitHub issues titled `P<phase>.<n>: ...`.
Each issue is one pull request with a Conventional Commit title.
For consolidated issues, the original step numbers below point to the surviving issue. Its PR covers all listed steps.

## Goal

Run the real split-flap controller and module firmware against emulated hardware, so firmware changes can be tested
before they reach real boards. The emulator supplies a physical model (motor, encoder, flap drum, hall sensor,
motor-current sense), an RS-485 bus model, and a scenario runner that drives the display the way a user or host does
and checks what the virtual drums show.

## Design summary

- **Two modes, one model, one scenario format.**
  - **Native:** firmware source is compiled for the PC against hardware shims. Fast, covers a full wall of modules.
  - **QEMU:** the released controller binary runs unchanged on an emulated ESP32 (`esp32dev`), attached to the same
    bus model and to native module processes. Slower, covers a few modules, and serves as the release gate.
- **One virtual clock.** Firmware time, bus timing and the model timeline share it. Guest time continues across
  resets. In QEMU mode the QEMU virtual clock (`-icount`) is the authority.
- **Hidden mechanics.** The model owns the true mechanics (counts per revolution, hall offset, backlash, direction).
  Firmware settings never rewrite them, so the firmware has to calibrate against them.
- **Firmware is fetched, never patched.** A pinned ref of the firmware repository is fetched at build time. Build
  identity (ref, dirty state, defines, shim digest) is recorded in `build-info.json`.
- **Linux builds run in Docker.** Windows hosts use the development container.
- **Names.** Python package `split_flap_emulator`, command-line tool `sfemu`, container image `split-flap-emulator`.

## Repository layout (target)

```text
src/split_flap_emulator/   Python: runner, scenarios, reports, CLI
core/                      C: virtual clock, world hub, physical model, bus model (+ C tests)
shims/                     Native shims for the controller and module firmware
qemu/                      QEMU build and launcher
hardware/                  Hardware configuration YAML (rows x modules, mechanics, faults)
scenarios/                 Scenario YAML
tests/                     pytest
tools/                     Verifier and build helper scripts
docs/                      Guides and architecture decision records
.github/workflows/         CI, security and release workflows
```

## Phases

Dependencies: P0 first. P1 and P2 run in parallel. P3 and P4 follow P2. P5 needs P1, P3 and P4. P6 can start early
against mock data. P7 follows P3, P4, P5 and P6. P8 needs P1, P4, P5 and P6. P9 and P10 come last.
Items marked **[firmware repo]** change the firmware repository and are reviewed and merged by its maintainer.

### P0: Foundation

- P0.1 Repository layout, `pyproject.toml` (package, `sfemu` entry point, version from git tags), ruff and pytest config.
- P0.2 Development environment: Docker-based Linux build image and `docs/development.md`.
- P0.3 Community files: CONTRIBUTING, pull request and issue templates, CODEOWNERS, Dependabot.
- P0.4 Architecture decision record: modes, clock authority, process model, licence boundary.
- P0.5 Workflows: CI / Lint, CI / Test, CI / Labeler, Security / CodeQL, Security / Dependencies.

### P1: Firmware seam and source

- P1.1 **[firmware repo]** Module hardware seam header (GPIO, encoder, PWM, ADC, UID, time, bus), designed together
  with the PY32 port.
- P1.2 **[firmware repo]** Document the controller library's hardware dependencies (the shim contract). Building it
  against the shims is checked in P5.1.
- P1.3 Firmware pin file, fetch script, local-checkout override. The fetched source is never patched.
- P1.4 Build identity: `build-info.json` with firmware ref, dirty state, defines and shim digest.

### P2: Core runtime (C)

- P2.1 Virtual clock: speed 0.25x to 50x, lockstep protocol, per-process local time.
- P2.2 World hub: event queue, module process lifecycle, reset by re-exec while physical state persists.
- P2.3 Seeded random streams and the hardware-configuration loader.
- P2.4 Spike: lockstep cost with 20+ module processes. Report numbers before P5 and P8 start.
- P2.5 C test harness with AddressSanitizer and UndefinedBehaviorSanitizer.

### P3: Physical model (C)

- P3.1 DC motor and H-bridge: start-up threshold, brake versus coast, inertia.
- P3.2 Encoder, drum and flap geometry, hall sensor, backlash and slip.
- P3.3 Motor-current sense, stall and jam, using the bench current data.
- P3.4 Per-module configuration and variation, including different module sizes.
- P3.5 Model unit tests with analytic cases and calibration-truth checks.

### P4: Bus model (C)

- P4.1 RS-485 at 250 kbps 8N1: byte timing, half duplex, driver-enable gating, collisions.
- P4.2 Receive buffers, overflow, noise, dropped and corrupted bytes.
- P4.3 ENUM chain wiring across several rows, with a head pin per row. Verify timing, collisions, and enumeration
  across topologies using the pinned firmware protocol header ([#23](https://github.com/DrewFerg11/split-flap-emulator/issues/23)).
- P4.4 Consolidated into P4.3.

### P5: Native mode

- P5.1 Controller shims: Arduino core, `Serial`, `HardwareSerial`, `Preferences` (file-backed), time, random.
  Include shim unit tests and a native firmware build and console boot check
  ([#25](https://github.com/DrewFerg11/split-flap-emulator/issues/25)).
- P5.2 Consolidated into P5.1.
- P5.3 Module native build on the hardware seam, with per-module time (needs P1.1).
- P5.4 Native runner: validate hardware YAML, convert it to the core's versioned JSON, spawn the world,
  controller and N modules, and verify enumeration and clean teardown
  ([#28](https://github.com/DrewFerg11/split-flap-emulator/issues/28)).
- P5.5 Run the firmware repository's own unit tests at the pinned ref in CI.

### P6: Runner and scenarios (Python)

- P6.1 Consolidated into P5.4.
- P6.2 Scenario schema and executor using P5.4, driving the controller console with a defined "settled" condition and an
  acceptance band on flap alignment.
- P6.3 `sfemu` CLI with `run`, `validate`, `list`, and speed control, plus state and timeline JSON, reports,
  provenance, and exit codes ([#32](https://github.com/DrewFerg11/split-flap-emulator/issues/32)).
- P6.4 Consolidated into P6.3. Packaging and the user guide depend on P6.3.
- P6.5 Core scenarios: enumerate N modules, home, flap to X, calibrate, a 21-row table re-sort, module reset and
  settings re-push, self-test, and stall handling. Include behavioral regression baselines and CI drift checks
  ([#34](https://github.com/DrewFerg11/split-flap-emulator/issues/34)).
- P6.6 Consolidated into P6.5.

### P7: Fault injection

- P7.1 Module-local faults: hall stuck or noisy, encoder channel dead or swapped, and motor dead, slipping,
  stalled, or jammed. Cover activation and firmware outcomes in native scenarios
  ([#36](https://github.com/DrewFerg11/split-flap-emulator/issues/36)).
- P7.2 Consolidated into P7.1.
- P7.3 Bus: drops, corruption, collision storms.
- P7.4 Power loss, brownout, controller reset mid-move.
- P7.5 Consolidated into P10.2.

### P8: QEMU mode

- P8.1 QEMU build (pinned fork as an unmodified library plus a launcher), cached in CI.
- P8.2 `esp32dev` controller build, flash image, boot test.
- P8.3 In-process bus attach: UART, driver-enable and ENUM pins, virtual-clock timestamps, byte pacing, `-icount`.
- P8.4 Native modules lockstepped to the QEMU controller.
- P8.5 Scenarios in QEMU mode, parity checks against native, and a known-limits document.

### P9: Panel, packaging, docs

- P9.1 Live panel and replay page.
- P9.2 Container image. It builds firmware at run time and never ships it inside the image.
- P9.3 Documentation site and user guide.

### P10: Release gate and hardening

- P10.1 Release gate: released firmware binaries run in QEMU mode.
- P10.2 Complete the fault scenarios after P7.1, P7.3 and P7.4, including repeated 16-bit PY32 encoder wraps.
  Run deterministic cases in native CI and use the same scenarios in the nightly soak and fault matrix.
  The nightly work also depends on the baselines in P6.5
  ([#50](https://github.com/DrewFerg11/split-flap-emulator/issues/50)).
- P10.3 Reusable workflow so the firmware repository can run the emulator on its pull requests.
- P10.4 Performance and stability baselines.

### P11: Deferred spikes (not started)

- P11.1 ESP32-S3 release gate using a QEMU build with an S3 machine (UART works; output pins need observation).
- P11.2 PY32 module under QEMU (custom machine) or Renode.
- P11.3 USB-CDC console support for S3 and C3 builds.

## GitHub workflows

Workflow `name:` values are grouped by function, so they sort together in the Actions sidebar.

| Name | File | Purpose | Trigger |
|---|---|---|---|
| CI / Lint | `ci-lint.yml` | ruff, clang-format, actionlint | PR, push |
| CI / Test | `ci-test.yml` | pytest (3.11 to 3.13), C tests with sanitizers | PR, push |
| CI / Native | `ci-native.yml` | Build firmware at the pinned ref, run native scenarios | PR |
| CI / QEMU | `ci-qemu.yml` | Build and cache QEMU; QEMU-mode scenarios | PR (paths), push (paths: `qemu/**`), nightly, weekly rebuild |
| CI / Container | `ci-container.yml` | Build the image without publishing | PR |
| CI / Docs | `ci-docs.yml` | Build the documentation site and check its links | PR, push |
| CI / Labeler | `ci-labeler.yml` | Conventional Commit title check and labels | PR |
| CI / Nightly | `ci-nightly.yml` | Soak, fault matrix, firmware head | cron |
| CI / Firmware pin | `ci-firmware-pin.yml` | Pull request moving the firmware pin to a newer controller release ([firmware pin](firmware-pin.md)) | daily, manual |
| Security / CodeQL | `security-codeql.yml` | C and Python analysis | PR, weekly |
| Security / Dependencies | `security-dependencies.yml` | Dependency review | PR |
| Release | `release.yml` | Gate (released firmware binaries in QEMU mode; needs approval in the `release` environment), then publish the image to GHCR and create the release | tag push |
| Reusable / Native | `reusable-native.yml` | Native scenarios against a given firmware ref, called from the firmware repository | `workflow_call` |
| Reusable / Native self-test | `reusable-native-selftest.yml` | Calls Reusable / Native from this repository to check the call works | manual |

Required status checks on `main` are added to the branch ruleset by the maintainer once these workflows exist.

## Releases

- The maintainer creates and pushes a semantic-version tag locally (`vX.Y.Z`, or `vX.Y.Z-rc.N` for a release
  candidate). Only repository admins can create `v*` tags.
- Pushing the tag starts the Release workflow's gate. It runs in the `release` environment, whose only approver is the repository
  admin. Nothing is published until that approval is given and the gate passes.
- No workflow creates tags or releases without that approval.

## Conventions for every issue

- States the goal, scope, acceptance criteria, tests, and dependencies on earlier issues.
- One pull request per issue, with a Conventional Commit title (`feat(core): ...`, `docs: ...`, `ci: ...`).
- Pull requests stop at "ready to merge". Merging, tagging and releasing are done by the maintainer.
- Unit tests at every layer: protocol, bus timing, enumeration, model maths, shims, scenario schema, packaging.

## Open decisions

- Which checks become required on `main`.

## Out of scope

- The bench bridge board (a spare module board used as a serial-to-RS-485 adapter). The emulator models the
  production controller board, which has its own transceiver and drives the driver-enable and ENUM head pins.
- Electrical emulation of the PCBs, the hardware CAD, and the display applications.

## Settled decisions

- Tags are created locally by the maintainer, with semantic versioning (`vX.Y.Z`).
- Only the repository admin approves the release gate.
- Container image: `ghcr.io/drewferg11/split-flap-emulator`. Python package: `split_flap_emulator`. CLI: `sfemu`.
