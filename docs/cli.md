# Scenario command line

Install the emulator from the repository with `pip install -e .`. For QEMU
runs, build the pinned controller image, QEMU library, launcher and native
module executable as described in the [QEMU guide](../qemu/README.md). Set
`SFEMU_QEMU_LAUNCHER`, `SFEMU_QEMU_LIB`, `SFEMU_QEMU_SRC`,
`SFEMU_FLASH_IMAGE` and, if needed, `SFEMU_MODULE`.

```sh
sfemu --version
sfemu list scenarios
sfemu validate scenarios/three-modules.yaml
sfemu run scenarios/three-modules.yaml --hardware hardware/three-modules.yaml \
  --mode qemu --speed max --seed 1 --out runs/three-modules \
  --build-info build/build-info.json
```

`run` defaults to QEMU, seed 1, and `max` speed. `realtime` requests QEMU
clock alignment with the host. The emulator can fall behind the host when
the model or guest is busy. `--mode native` uses the cooperative controller
with native modules. Set `SFEMU_NATIVE_WALL` to the `sfemu-native-wall`
executable and `SFEMU_MODULE` to `sfemu-module`. The native real-time mode
paces virtual advances against the host clock. Hardware input
accepts [wall YAML](../hardware/README.md) or the versioned JSON used by the C
launcher. The YAML seed applies unless the command line overrides it.
Generate the build identity with [build_info.py](../tools/README.md) for the
build being run. The runner validates its structure and includes it verbatim
as data in the run directory.

A run requires a new directory. Exit codes are `0` for a passing run, `1`
for a scenario failure, and `2` for an invalid input or operational error.
Command syntax errors use `64`.

## Live panel and replay

`sfemu run ... --panel [PORT]` serves a live panel on 127.0.0.1 (a free port
unless one is given), prints its address, and waits up to two minutes for a
browser to connect before the scenario starts. The panel shows each drum's
position, the steps as they finish and the console, and follows the run until
its report arrives. A browser that connects late still sees every step.
The server answers only the loopback names and nothing else.

Every run also writes `replay.html`: one self-contained page (no external
files, so it opens offline) with the same view, a step slider and a play
button. `sfemu replay RUN_DIR [--out FILE]` rebuilds it from a run directory.

## Run artifacts

| File | Contents |
| --- | --- |
| `state.json` | Schema 1. `time_ns` is the last sample's virtual time or null. `modules` contains one-based `module`, virtual `time_ns`, `flaps`, `position_flaps` and `generation` for each observed module. The continuous QEMU clock allows the sample times to differ. |
| `timeline.json` | Schema 1. Each entry in `events` has a one-based `step`, `action`, `detail` (the step's argument as text), `started_s`, `ended_s`, `status`, `console` (the lines the step consumed) and, when readable, `drums` (one-based `module`, `flaps` and `position_flaps` after the step). Times are monotonic wall seconds since the first step began. |
| `report.json` | Schema 1. Contains `scenario`, `mode`, `speed`, `seed`, `status`, and `error` (null or diagnostic text). |
| `report.md` | Human-readable run result and any failure diagnostic. |
| `console.log` | Captured controller and launcher output. |
| `build-info.json` | The supplied build identity. |
| `replay.html` | The offline replay page. |

Status values are `passed`, `failed`, and `error`. A scenario failure retains
the timeline and console output. The state file contains only observations
collected before the run ended.
