# qemu

The QEMU build and launcher: a pinned QEMU used as an unmodified library, plus
the glue that attaches the bus model to an emulated ESP32 running the released
controller binary (plan phase P8).

## What is here

| File | Role |
| --- | --- |
| `qemu.json` | The pin: fork repository, branch, full commit, target and library name. |
| `build.sh` | Fetches exactly the pinned commit, builds the Xtensa system emulator, and links its objects into `libqemu-xtensa.so` without `main()`. Run in the development container. |
| `launcher.c` | The entry point the library leaves out: loads the library, registers the callback table, runs `qemu_init` and the main loop. |
| `abi.h`, `abi.json` | The callback ABI: the `callbacks_t` table and the exported functions the launcher depends on. |
| `tests/fake-qemu.c` | A stand-in library with the same exports, so launcher behaviour is tested without building QEMU. |

QEMU itself is never patched: the build script writes only below its output
directory, and the pinned tree must be exactly the pinned commit.

## Build

```
bash tools/dev.sh bash qemu/build.sh        # result: build/qemu/lib/libqemu-xtensa.so
```

The first build compiles all of QEMU's Xtensa target and takes a long time;
`CI / QEMU` (its `library` job) caches the result keyed on the pin, the build script, the ABI
record and the development image, and rebuilds from scratch weekly.

## Launcher

```
launcher --version [--lib PATH]
launcher [--lib PATH] [--] <qemu arguments...>
```

The library comes from `--lib`, else `$SFEMU_QEMU_LIB`, else
`libqemu-xtensa.so` via the dynamic loader. `--version` loads the library,
checks every export the ABI record lists, and prints the ABI version and the
QEMU pin. Exit status 3 means the library or one of its exports could not be
loaded; otherwise the launcher returns QEMU's own exit status. The callbacks it
registers discard events until the bus attachment (P8.3).

## The callback ABI and pin bumps

The library has no header of its own: the callback table's layout is whatever
`hw/xtensa/esp32_picsimlab.c` declares at the pinned commit. `abi.json` records
that layout and the exported prototypes, and `abi.h` is the launcher's copy of
the table. `tools/check_qemu_abi.py` compares the record with the source tree,
the header and (given `--library`) the built library's dynamic symbols. It runs
at the start of `build.sh`, so a pin bump that changes the ABI fails within
seconds, before the long build, and again on the result in CI.

To bump the pin: change `commit` in `qemu.json`, run `build.sh`, and if the ABI
check fails, update `abi.json`, `abi.h` and the launcher together in the same
change and say what moved.

## Controller image and boot test

`build-controller.sh` builds the controller firmware for `esp32dev` at the
commit in `firmware.json` and assembles `build/controller/flash.bin`, a 4 MiB
raw image, with `tools/make_flash_image.py`. The image places the bootloader
(0x1000), partition table (0x8000), OTA-data initialiser and application where
the build's own partition table says; unwritten flash, including the file-system
partition, stays erased like a freshly flashed board.

Two things are pinned here because the firmware leaves them open:

- **PlatformIO platform.** The firmware's `platformio.ini` names
  `platform = espressif32` without a version, so the Arduino core and mbedTLS a
  build uses depend on the day it runs. `controller.json` pins the platform and
  `tools/pin_platform.py` writes a derived copy of the firmware's config with only
  that line changed; the firmware tree is never edited. A firmware change to that
  line is an error, so it gets reviewed when the pin moves.
- **Case-sensitive filesystem.** The firmware's own `lib/sfctl/src/network.h`
  would shadow the Arduino core's `Network.h` on a case-insensitive filesystem.
  On a Windows or macOS bind mount, build with
  `SFEMU_FIRMWARE_CACHE=/tmp/firmware bash qemu/build-controller.sh` so the
  firmware tree sits on the container's own filesystem.

The boot test (`tests/test_qemu_boot.py`) starts the launcher on the
`esp32-picsimlab` machine with UART0 on stdio, waits for the controller's banner,
sends `?` and checks the help text. It runs only when `SFEMU_QEMU_LAUNCHER`,
`SFEMU_QEMU_LIB`, `SFEMU_QEMU_SRC` and `SFEMU_FLASH_IMAGE` name the pieces;
`CI / QEMU` builds them and sets those variables.

## Controller chips

`SFEMU_QEMU_CHIP` (`esp32`, the default, or `esp32s3`) selects the machine
(`machine_arguments` in `src/split_flap_emulator/qemu_console.py`), and
`controller.json` may name the controller's `chip` and `flash_mib` (default
`esp32`, 4). `tools/make_flash_image.py --chip` places the bootloader at the
chip's offset: 0x1000 on the ESP32, 0x0 on the ESP32-S3.

What a boot of an ESP32-S3 controller shows today, from a boot of the released
controller image in the pinned QEMU with the same launcher and no changes:

- The stock `esp32s3` machine runs the fork's ROM (`pc-bios/esp32s3_rev0_rom.bin`),
  the bootloader and the application's start-up; the log appears on UART0.
- The pin, UART and I2C callbacks of the launcher (`callbacks_t`, ABI above) are
  defined only in `hw/xtensa/esp32_picsimlab.c`, the `esp32-picsimlab` machine.
  The S3 machine has none, at the pinned commit and at the fork's head, so
  the launcher takes the bus from outside instead (see "The ESP32-S3 bus"
  below).
- The S3 controller's console is mirrored on UART0 at 115200 (output and
  input), next to the ESP-IDF boot log, so scenarios drive it there. The
  launcher needs that console given as the first `-serial` (the harness passes
  `-serial mon:stdio`); see "The ESP32-S3 bus" below.
- The emulator runs the release's QEMU build of the controller
  (`controller-qemu` assets, from `fw/controller/v0.1.0-rc.4` on): the same
  source with the radio fixed off and DIO flash mode. The emulated chip has no
  radio, so the production image stalls in the radio's calibration and never
  reaches the bus; and the S3 machine returns bad data for QIO flash reads, so
  the production image loses NVS at boot and cannot mount LittleFS. Why this
  variant rather than a changed QEMU is recorded in #125.
- The image expects octal PSRAM, which the machine does not provide; the
  firmware logs the failure and continues without it. The firmware reports that
  it never requires PSRAM (the framework ignores a missing chip and uses it
  only as extra heap), so console scenarios are safe without it. Heap
  headroom under heavy load (web UI, MQTT and updates together) has not been
  measured without PSRAM; treat running out of memory there as a QEMU
  limitation.

Running scenarios against an S3 controller needs the UART console above and
the bus below; `CI / QEMU` runs them on every change to QEMU mode and nightly.

### The ESP32-S3 bus

With `-M esp32s3` and `--modules` or `--native-modules`, the launcher
(`s3.c`, `s3.h`) gets from the stock machine what the ESP32 library would call
back with, using only symbols the unmodified library exports:

- the two pins, driver-enable on GPIO4 and the ENUM head on GPIO7 (the S3
  controller's defaults), from the GPIO model's named output lines, connected once
  `qemu_init` has built the machine;
- the bus UART's transmit bytes, from a socket chardev the launcher binds as the
  **second** `-serial` (UART1). The first `-serial` is the console on UART0 and is
  the caller's to give (`-serial null` if unused); the launcher refuses a command
  line with any other number of them, because with none the bus would be taken for
  the console;
- received bytes, delivered with `qemu_chr_be_write` from the pump timer.

Pins arrive at the instant the guest writes them. The transmit bytes are read
later, so the glue reads the socket before it applies each pin change and each
pump and stamps the bytes with the moment driver-enable last rose (`glue.c`,
"Bytes from the stock S3 machine"). Everything else, the bus model, the native
modules and the lockstep, is as for the ESP32.

The controller image must not start its radio: the emulated chip has none, and the
ROM's calibration then never finishes (`docs/spikes/s3-qemu-observation.md`).
Released controller images before the firmware repository's radio-off setting
do start it, so on them this path stalls before the first frame. Without it, the
controller's boot-time enumeration places native modules (checked with a
throwaway test build, not a release).

## Bus attachment

With `--modules N` the launcher attaches the controller's bus to the bus model
inside the launcher process and answers it with `N` stand-in modules:

```
launcher --lib build/qemu/lib/libqemu-xtensa.so --modules 3 -- -M esp32-picsimlab ...
```

The attachment (`attach.c`) is independent of QEMU and is tested on a fake
clock; `glue.c` supplies QEMU's virtual clock and timers.

- **Wiring.** UART2 is the bus (GPIO16 receive, GPIO17 transmit). Driver-enable
  (GPIO4) and the ENUM head (GPIO18) are observed through the pin-write callback;
  the pin map handed to QEMU is `{2, 4, 18}`, so pins 1 and 2 are those two.
- **Time.** The launcher adds `-icount shift=3,sleep=off` (unless `-icount` is
  already given), so virtual time follows executed instructions and a replay of
  the same guest is identical. Events are stamped with
  `qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)`.
- **Transmit.** The emulated UART drains its FIFO at one instant, so every byte
  of a frame arrives at the same virtual time. Each is queued on the bus at that
  time and the bus re-serialises them at 40 microseconds per byte.
- **Receive.** A virtual-clock timer settles the bus one byte time at a time
  while anything is in flight, and injects each received byte with
  `qemu_picsimlab_uart_receive` once its stop bit has ended, so injection is
  paced at the wire rate and is at most one byte time (40 microseconds) late.
  The guest's UART FIFO (128 bytes) is the guest's own: a driver that does not
  drain it in time loses bytes as it would on hardware.
- **Stand-in modules.** `stub-modules.cpp` speaks the bus protocol of the pinned
  firmware (`shared/sfbus.h`, parsed with its own parser) and nothing more: ENUM
  discovery, assignment and advance, ping, and a fixed status. Replies start
  500 microseconds after the command, and discovery replies wait a further
  `slot * 2000` microseconds, as the module firmware does. They have no
  mechanics; the physical model is behind the native modules (below). The
  stand-ins stay the default: they need nothing but the launcher, so they are
  what CI runs while the pinned firmware has no module hardware seam.

### Known limit: driver-enable dropped too early

Because transmit is instantaneous in the guest, the firmware's `flush()` returns
at once and it drops driver-enable at the instant it queued the frame, long
before the bytes would have left a real wire. The attachment applies a falling
edge only after the last queued byte has ended (and a rising edge that arrives
first cancels it). A controller that drops driver-enable *too early* on real
hardware, clipping its own frame, therefore cannot be detected in QEMU mode.
Native mode, where `flush()` blocks virtual time for the frame's duration, is
where that fault is caught.

### Pins and the timer

`timer_init_full` is initialised on first use, not at start: QEMU creates its
clock lists inside `qemu_init`, and a timer initialised earlier is bound to no
list. The launcher provides the timer's storage, so `QEMUTimer`'s layout is part
of the recorded ABI (`abi.json`, version 2).

## Native modules

With `--native-modules` the same attachment is answered by the module firmware
itself: one `sfemu-module` process per module of a hardware description
(`shims/module`), each running the firmware's own `node.cpp` over the physical
model, in place of the protocol-level stand-ins.

```
launcher --lib build/qemu/lib/libqemu-xtensa.so \
         --native-modules qemu/tests/hardware-3.json \
         [--module-bin build/<dir>/shims/module/sfemu-module] \
         [--module-seed N] [--idle-window-us N] -- -M esp32-picsimlab ...
```

`--native-modules` takes the hardware JSON of `core/hwconfig.h` (one module per
entry, listed row by row); `--modules` and `--native-modules` are alternatives.
The module program comes from `--module-bin`, else `$SFEMU_MODULE`, else the
`sfemu-module` of the launcher's own build tree. `--module-seed` is the scenario
seed handed to every module (default 1): the same description, seed and index
always realize the same module, UID included. The module targets exist only
when the firmware tree has the module hardware seam (`shims/README.md`).

### QEMU is the clock authority

The attachment's virtual-clock timer pumps the world (`core/world.h`) with
QEMU's virtual time. One pump grants every module process a window of local
time, waits for all of them to reach it, applies what they reported to the bus
model in a fixed order (driver on and off, a byte at its start bit, ENUM_OUT),
settles the bus, and hands each module the bytes its receiver heard as stamped
inputs. The guest's bytes and pin changes enter the bus model as before, and the
bytes the bus delivers to the controller are injected into UART2 at wire pace.
The ENUM head pin (GPIO18) feeds the chain: a change is stamped with the guest's
instant and reaches the first module's ENUM_IN at exactly that instant.

The modules never run ahead of QEMU: a module's window ends at or before the
virtual time of the pump that grants it. The world is pumped at least every idle
window while the guest runs, and every byte time (40 microseconds) while a driver
is on or a byte is in flight.

### Grant width

`docs/spikes/lockstep.md` recommends batched grants, because the cost of a round
is the handshake through every module. The world batches where that is safe and
is exact where it matters:

- **A byte on the bus ends a window.** A window never extends past the end (nor
  across the start) of the earliest byte in flight, so a module is granted
  exactly up to the stop bit of each byte it is about to hear and receives it
  stamped with that very time. Every byte the controller sends, and every byte a
  module has reported whose stop bit is still ahead, therefore reaches the other
  modules with no delay at all.
- **While the bus is busy, a window is one byte time.** A driver that is on, or a
  byte in flight, means a reply may start inside the window; a window no wider
  than one byte time makes everything one module sends reach the others (and the
  next module's ENUM_IN) less than a byte late.
- **While the bus is quiet, a window is the idle width** (default 1 ms, 25 byte
  times; `--idle-window-us`). Anything a module starts inside such a window,
  typically the first bytes of an answer 500 microseconds after a command, is
  delivered to the controller when the window ends: late by less than the idle
  width, with the first bytes arriving together and the rest at wire pace. A
  module's own behaviour does not depend on the width at all (its physics step on
  a grid of its own local time); `test-world` runs the same enumeration with a
  200 microsecond and a 4 millisecond idle width and gets an identical trace.

A grant round with three modules costs about 0.1 ms of host time in the
development container. That is only so because of a hub fix in this change: the
hub used to leave the frame of a short read undispatched until the next poll
timed out, which cost a 5 ms poll slice per round and is the handshake floor the
lockstep spike measured (an addendum there has the re-measured table). The idle
width then trades fidelity for wall time. One run each of the console script
"enum, six settings, three homes, six flap moves" (release build, three modules,
the development container on a Windows host, the controller's boot of about
4.5 s included):

| idle width | 200 us | 500 us | 1000 us | 2000 us | 4000 us |
| --- | ---: | ---: | ---: | ---: | ---: |
| wall time of the script | 20.5 s | 16.9 s | 16.0 s | 14.3 s | 13.9 s |

The default of 1 ms keeps the first bytes of an answer within 25 byte times of
the wire for a run about 12 % longer than with 2 ms.

### Process lifecycle

The launcher spawns the module processes before QEMU starts and waits for each
to announce itself. On exit it sends every module a SHUTDOWN, waits, kills any
straggler and reaps them, so no module outlives a clean exit; the same code runs
from an `atexit` handler. If the launcher is killed outright, the modules see
their socket close and leave. A module that stops answering a grant ends the run
(exit status 4, with a message), as a controller waiting for it could never get
an answer. The hub's reset by re-exec of a module keeps working
(`sfemu_world_reset_module`); nothing in QEMU mode asks for it yet, since the
module firmware has no way to reset itself.

### Enumerate, home and flap with three modules

`tests/test_qemu_native_modules.py` runs the real controller image against
`qemu/tests/hardware-3.json` (three modules in one row) and types what a person
would: `enum` places the three modules in chain order (the order of the
hardware file, UIDs checked), `home` finds each module's hall edge, and `f <n>`
turns each drum to a flap. It runs when `SFEMU_MODULE` names the module program
as well as the four QEMU pieces above, and prints its wall time (`-s`).

Wall time of the scenario, three runs (release build, same host as above):

| | run 1 | run 2 | run 3 |
| --- | ---: | ---: | ---: |
| launcher start to the banner and the controller's own enumeration | 5.6 s | 5.7 s | 5.5 s |
| `enum` | 0.7 s | 0.7 s | 0.7 s |
| `home`, each of three modules | 0.8 to 1.3 s | 0.9 to 1.2 s | 0.8 to 1.2 s |
| `f <n>`, each of three modules | 0.5 to 1.0 s | 0.5 to 1.0 s | 0.5 to 0.9 s |
| **whole scenario** | **11.6 s** | **11.5 s** | **11.2 s** |

The `test` self-test is not part of it: reverse drive is not modelled by the
motor, so it cannot pass.

**The firmware's default duties start the modelled drum.** `slow` 20 %, `home`
25 % and `fast` 40 % are used as they are: the scenario sets nothing on the
modules, and `test_the_default_duties_start_the_drum_in_the_model` fails if a
change to the model or to the firmware's defaults stops them starting. The
model's break-away friction is set so that the slow duty, where every move and
every homing starts, turns the drum with margin for the module variation
(`docs/module-model.md`, "Motor friction and the start-up threshold"). An earlier
calibration did not start at 20 % or 25 %, and the scenario worked around it
with `slow 50` and `home 60`.

**Finding: a flap move completes, but where the drum stops is not accurate.**
`f <n>` runs, reports `at flap <n>` and learns a brake lead, but the drum stops
far beyond the target. With the defaults, homing finishes 10323, 9715 and 9856
counts past the hall edge (0.95, 0.89 and 0.91 of a revolution, modules 1 to 3),
and after that homing `1 f 5` shows flap 16.64, `2 f 7` shows 43.19 and `3 f 12`
shows 7.48 (errors of 11509, 6197 and 8974 counts, about 55, 30 and 43 flaps);
the learned lead saturates at 600 counts, its cap, on all three. With the
earlier `slow 50`, `home 60` workaround the same moves ended 1 to 6 flaps past
the target, so this is not an effect of the duty alone. The cause is the motor
and drum model, not the bus, the lockstep or the seam: the seam maps the
firmware's brake onto a shorted winding correctly, and the shorted winding
(`ke^2 * w / R`, 0.02 mNm per rad/s) plus 0.8 mNm of kinetic friction cannot
stop a drum of 5.2e-5 kg*m^2 in anything like the 8 counts of the firmware's
default brake lead. A drum driven one flap at 20 % and then braked runs on
another 0.7 to 4 flaps depending on kinetic friction. `docs/module-model.md`
("Known limit: stopping distance") gives the numbers and what would have to
change in the model. The scenario therefore asserts that each move completes
and names the flap asked for, not the position reached; the positions and the
homing overshoot are recorded as test properties.

**Determinism.** The modules are deterministic: the same description, seed and
inputs give the same run (`test-world` replays one exactly). Under QEMU the
console is the other input, and the instants at which a host process delivers
typed lines to the guest are not part of the run, so two runs of the same script
agree on the module's behaviour but not on the last count of a status read.

### Known limits

- **Module output born inside a window** reaches the other receivers at the end
  of the window (less than one byte late while the bus is busy, less than the idle
  width while it is quiet); see "Grant width".
- **Two head edges inside one pump** coalesce into the level the chain holds when
  the world reaches the first edge.
- **The early driver drop of the controller** (above) applies unchanged: the
  controller's frame is queued whole, and a controller that releases the driver
  before its frame has left cannot be caught in QEMU mode.
- **Protocol version.** The controller, native modules and stand-ins use
  the same firmware pin by default. A local module firmware override can use
  a different protocol version from the controller image.

QEMU CI builds the native module from the pinned firmware and runs the native
scenario alongside the stand-in tests.
