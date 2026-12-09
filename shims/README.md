# shims

Native hardware shims: platform headers and implementations that stand in for
real hardware, so the controller and module firmware compile for the PC
against the same seam they use on a board.

The controller shims arrive with plan steps P5.1 and P5.2. The module build
(P5.3) is here, in `module/`.

## Module native build

`sfemu-module` is one split-flap module as a native process: the firmware's
`firmware/module/src/node.cpp`, compiled unchanged from the firmware tree,
over an implementation of the firmware's hardware seam
(`firmware/module/include/hw.h`) and bus UART (`firmware/module/src/usart.h`)
written against the physical model in `core/`. The hub spawns one process per
module; each holds its state in file-static variables, and the hub's grants
carry it through local time (`docs/spikes/lockstep.md`).

```
sfemu-module <hardware.json> <module-index> <scenario-seed>
             [--loop-cost-ns N] [--physics-step-ns N]
```

The module's true values and 96-bit UID are realized from the hardware
description, the index and the scenario seed, so the same arguments always give
the same module. The hub registers this argv; a RESET re-execs it unchanged.

| Source | What it is |
|---|---|
| `module/seam.{h,cpp}` | The seam: time, pins, encoder, hall interrupt, PWM, ADC, UID, bus UART |
| `module/process.cpp` | `main()`: arguments, hub socket, firmware `setup()`/`loop()`, re-exec reset |
| `module/tests/test-seam.cpp` | Seam unit tests (in-memory link, no hub, no firmware) |
| `module/tests/test-module.cpp` | End to end: a module process under a hub and a bus model |
| `../core/client.{h,c}` | Client side of the hub protocol |

### Time, grants and inputs

- A `loop()` pass costs `--loop-cost-ns` of local time (default 10 us). Blocking
  calls (`delayMicroseconds`, `bus_write`) advance local time themselves.
- The model steps on a fixed grid of local time (`--physics-step-ns`, default
  10 us), so a run does not depend on grant sizes. The hall interrupt runs at
  the exact falling edge, with the encoder count of that instant.
- Local time never passes the newest grant's deadline. A call that would cross it
  sends `REACHED` for the grant and blocks for the next message, so a
  `delayMicroseconds` of 14 ms inside a 4 ms grant simply spans several grants.
  Every `ADVANCE` is answered by exactly one `REACHED`; the hub counts them
  (`sfemu_hub_await_grants`).
- Everything the module does is reported as an `EVENT` stamped with the local time
  it happened at, never later than the grant it ran under: RS-485 driver enable
  and each transmitted byte (at its start bit), `ENUM_OUT`, and the LED. Formats
  are in `core/protocol.h`.
- The hub sends bus bytes the module's receiver hears (with their stop-bit end
  time and framing-error and collision flags) and the `ENUM_IN` level as `INPUT`
  messages. Inputs go out in time order and before the grant that passes their
  time. Applied lazily when the firmware polls (`bus_read`, `enumIn`), they leave
  the receive queue exactly as the UART interrupt would have. An input stamped
  in the past is applied at the next poll.

### PWM mapping

| Channel 1 | Channel 2 | Model |
|---|---|---|
| 0 | 0 | coast |
| period | period | brake |
| period | c | drive at duty (period - c) / period (the direction the encoder rises) |
| c | period | reverse drive: **not modelled** (the motor model turns one way); braked and counted |
| other | other | coast |

The motor model has a single direction of rotation, so the firmware's reverse
drive (the self-test's second half, manual `C_DRIVE` with a negative duty)
cannot move the drum yet.

### Building against a firmware tree

The seam is detected at configure time. `SFEMU_MODULE_FIRMWARE_DIR` (a CMake
cache variable, default: the pinned tree fetched into the build directory) names
the firmware tree, the directory holding `module/` and `shared/`. When it has
`module/include/hw.h`, the module targets and their tests build; otherwise
configuration succeeds, prints `Module native build: SKIPPED`, and ctest lists
the skipped test `module-native-skipped` (exit code 0, not a failure).

Until the pin in `firmware.json` includes the seam, point the build at a
checkout that does:

```
python tools/fetch_firmware.py --local ~/src/split-flap        # prints its path, read-only
cmake --preset asan-ubsan -DSFEMU_MODULE_FIRMWARE_DIR=$HOME/src/split-flap/firmware
cmake --build --preset asan-ubsan
ctest --preset asan-ubsan -R module
```

Bumping the pin once the firmware change that adds `hw.h` has merged: edit
`firmware.json` to the merge commit, reconfigure from a clean build directory,
and the module suites run in CI with no other change (the skipped test goes
away). The module unit tests run only when the seam is present, so the bump is
also the moment they join CI.

### The world loop (P8.4)

The loop that was only in `module/tests/test-module.cpp` is now `core/world.{h,c}`
(`sfemu_world`), and the QEMU launcher drives it from QEMU's virtual clock
(`qemu/README.md`, "Native modules"). `module/tests/test-world.cpp` runs it with
three module processes against a scripted controller.

- Grants are per client (`sfemu_hub_send_advance`); the world grants every module
  the same window, waits for all `REACHED`, then routes. The seam's physics grid
  makes the result independent of the window.
- A module hears bytes only through `INPUT`. The world ends each window at the end
  of the earliest byte in flight, so a byte already on the bus (the controller's
  frames, a module's reported bytes) is delivered exactly at its stop bit. Bytes
  another module sends within a window reach the others at the end of that window
  (modules ignore replies, so this changes nothing for the protocol, only the
  bus-listener's view of module-to-module timing); while a driver is on or a byte
  is in flight the window is one byte time (40 us), so that is less than a byte.
- A reset by re-exec carries the physical state through an unlinked temporary
  file (`SFEMU_MODULE_RESUME_FD`): the microcontroller's reset does not stop the
  drum or move the ENUM_IN level.
