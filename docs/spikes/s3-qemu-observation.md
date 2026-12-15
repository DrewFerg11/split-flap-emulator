# Spike: observing an ESP32-S3 controller's bus from stock QEMU

- **Status:** Executed
- **Date:** 2026-12-13 (implementation plan step **P11.1**, issue #53)
- **Inputs:** the released controller image `fw/controller/v0.1.0-rc.3` (firmware
  commit `02401f0`), the pinned QEMU fork (`qemu/qemu.json`) used unmodified as a
  library, and `qemu/spikes/s3probe.c`, a probe that loads the library the way
  the launcher does. Everything ran in the development container.
- **Relates to:** issue #45 (QEMU-mode scenarios), [QEMU limits](../qemu-limits.md),
  the [QEMU guide](../../qemu/README.md), plan steps P8.5 and P10.1.

## Question

QEMU mode attaches the controller's bus UART and two output pins to the bus model
(`qemu/attach.h`). For the ESP32 the library calls back into the launcher
(PICSimLab callbacks). The ESP32-S3 machine has none. Can the launcher get what
the attachment needs from the **stock** S3 machine, without patching QEMU?

The attachment needs four things from the guest: the bytes written to the bus
UART, changes of the driver-enable pin (GPIO4) and the ENUM head (GPIO7), the
virtual clock, and a way to inject received bytes. No pin has to be driven into
the controller.

## Answer in brief

1. **Observing pins from outside works, with no patch, and is exact.** Each pin
   change arrives synchronously with its virtual time. Better than the sampling
   this spike expected to need.
2. **The released controller cannot reach its bus in the stock S3 machine, for a
   reason unrelated to how we observe it.** It never makes its first bus
   transmission, because boot is stuck in the Wi-Fi/Bluetooth radio calibration,
   which QEMU cannot complete (there is no S3 radio model).
3. **Recommendation:** keep the observation design, and ask the firmware
   repository for a released controller variant that never starts the radio.
   Details and fallbacks below.
4. **Follow-up:** test builds from the firmware repository (its issue #102)
   confirmed the radio start as the cause. With the radio off, the controller
   reaches its bus on the stock S3 machine, and with native modules attached it
   enumerates all three of them; a home and a move then complete over the UART0
   console. That used a prototype backend, which is open as #123 and is **not
   part of this change**. The persisted-setting route did not work: under the
   release's QIO flash mode the framework wipes NVS at boot under QEMU. The
   standing ask is a released variant with the radio off and DIO flash mode. See
   "Follow-up: the test builds" and the decision record, #125.

## What was found

### Observation: what works

All the functions needed are exported by the library as built, so none of this
needs a QEMU patch: `qemu_init`, `qemu_main_loop`, `qemu_clock_get_ns`,
`object_resolve_path_type`, `qemu_allocate_irq`, `qdev_connect_gpio_out_named`,
`qemu_set_fd_handler`, `qemu_chr_find` and `qemu_chr_be_write`. They take and
return opaque pointers, so the probe needs no QEMU headers.

- **Pins.** The S3's GPIO model (a thin subclass of the ESP32 one) has a named
  output line per pin, `esp32_gpios`, raised whenever an *enabled* pin's output
  changes. After `qemu_init` builds the machine, the probe finds the device
  (type `esp32s3.gpio`) and connects its own handler to those lines. From the
  released image it saw the status LED (GPIO15) fall at about 0.8 to 1.0 s of
  virtual time and a panel LED (GPIO14) at about 3.0 s, each stamped with the
  exact virtual time. The firmware's pin table confirms the wiring this relies
  on: bus UART1 on GPIO5 and 6, driver-enable GPIO4, ENUM head GPIO7.
- **Bus UART.** The S3 machine binds its UART0 and UART1 to the first and second
  `-serial`. The probe gives UART1 a socket chardev it owns and reads it from
  QEMU's main loop, where it can also read the virtual clock. It attached without
  error. No bytes arrived (see below), so **byte capture and its timing are
  untested**.
- **Injection.** `qemu_chr_find` and `qemu_chr_be_write` are exported and would
  deliver bytes to the guest's UART1. **Not exercised.**

### The blocker: the controller never reaches its bus

The released image boots, prints its console banner on UART0 (the console
mirror the firmware added in rc.3 works under QEMU), prints "placing modules
(ENUM chain)", and then does nothing visible: no driver-enable edge, no ENUM
edge, no byte on UART1, no further console output. The first thing the
enumeration does is raise driver-enable and send a frame, so the guest is not
getting that far.

Where it is: reading each CPU's program counter through QEMU's GDB stub,

- core 1 is idle (`esp_cpu_wait_for_intr`), as it should be;
- core 0 sits at one address in the **boot ROM**, `0x40036a46`, every time it is
  sampled, over many seconds. That is `rom_pkdet_vol_start`, a radio peak-detector
  calibration routine (symbols from Espressif's ROM ELF for this chip);
- QEMU's debugger stops at translation-block boundaries, so a constant address
  means a tight loop: the guest is polling an analog front-end that does not exist.

To test that this is the cause and not a coincidence, a copy of the ROM image
(a data file the machine loads; QEMU itself is untouched) was patched so that
routine returns at once. Core 0 then moved on and stopped in `txdc_cal_v70`,
called from `txdc_cal_init`: the **next step of the same radio calibration
sequence**, this one in the firmware's own PHY library. So the controller is
walking the Wi-Fi/Bluetooth PHY calibration and each analog step spins forever.
What starts the radio during boot was **not identified**; the stack decode was
inconclusive, so "radio calibration" is the best reading of the symbol names, not a
traced cause. It is the first thing to confirm with the firmware repository.

Ruled out along the way: the `-icount` clock setting and the UART1 socket (the
same result with each switched off) and watching the wrong pins (the probe saw
every pin of the first bank). A single-core run (`-smp 1`) crashed QEMU, so the
machine needs both cores.

## Follow-up: the test builds

The firmware repository answered the request (its issue #102) with a throwaway
test build from its `main` (`835e5bb`, environment `controller`) in which the
network task never starts the radio. It is not a release, and its files are not
in this repository. The same probe, on the same stock machine, saw:

- driver-enable (GPIO4) and the ENUM head (GPIO7) initialised low at about
  3.0 s of virtual time;
- GPIO4 high at 3.325 s, then `a5 ff 10 00 4c 30` on UART1 (an unassign
  broadcast), then GPIO4 low, and the same frame again;
- GPIO7 high at 3.391 s, after the firmware's 50 ms wait;
- two discovery frames, each framed by GPIO4 high and low.

That is the sequence in the firmware's enumeration, so the radio start was the
blocker, and nothing else needed patching. With a prototype of the launcher's S3
backend (`qemu/s3.c`, open as #123 and not merged) attached to three native
modules, the controller's boot-time enumeration completes: it assigns addresses 1, 2 and 3 to the three modules'
UIDs, and each module then answers 19 polls. Run with
`-icount shift=3,sleep=off`, 40 s of virtual time pass in about 30 s of wall
time.

How the prototype backend (#123) gets what the ESP32 library would have called
back with:

- **Pins** arrive synchronously, on the guest's virtual clock, from the GPIO
  model's named output lines.
- **Transmit bytes** are written by the guest into a socket chardev and read
  later, so their time is inferred. The glue reads the socket before it applies
  every pin change and every pump, and stamps what it finds with the moment
  driver-enable last rose. The guest writes a frame between raising and dropping
  driver-enable and the emulated UART takes the bytes at once, so this is the time
  the ESP32 library would have reported; and reading before a falling edge keeps
  the edge from overtaking the frame.
- **Received bytes** go in through `qemu_chr_be_write`, from the pump timer on
  QEMU's main loop.

### What the first test build could not show

- **The console.** That build printed nothing on UART0 after the boot log, and
  commands sent to UART0 caused no bus traffic. It had been built from a checkout
  that lacked the firmware's UART0 console mirror; later builds have it (below).
- **LittleFS** logged `mount failed (-84)` on every boot. Its cause is now known:
  the flash mode (below).

### Later builds: the persisted setting, QIO and DIO

The firmware repository then added the radio-off option as a persisted setting
(NVS partition `nvs`, namespace `sfnet`, key `radio_off`, `u8` 1 = off), and
`tools/make_nvs.py` wrote that key into the image. It did not work:

- The UART0 console works in that build (banner, version, commands in and out).
- With the key in the image the controller still stalled in the same ROM
  calibration. Polling the flash file during boot showed the whole NVS partition
  erased about 1.0 s in, before the application banner, and reformatted. The key
  was gone before the firmware could read it.
- It was not the page format: the bytes were identical to Espressif's generator.
  An image holding NVS that the firmware itself had written on the previous boot
  was wiped the same way.
- The firmware repository's explanation: at boot the Arduino core erases the
  whole `nvs` partition when `nvs_flash_init()` returns `NO_FREE_PAGES` or
  `NEW_VERSION_FOUND`. Its own code does not erase it.

A valid LittleFS image also failed to mount under QEMU with `Corrupted dir pair`.
Two further builds separated the cause, one with the radio off at build time
(`-DSFCTL_RADIO_OFF`, QIO flash) and the same build with DIO flash:

| | QIO flash | DIO flash |
| --- | --- | --- |
| NVS key injected into the image, after 1 s of boot | wiped | kept |
| LittleFS mount errors in the boot log | 7 lines | none |
| Enumeration of three native modules | placed | placed |
| `radio`, `1 home`, `1 f 5`, `2 home`, `2 f 7` over UART0 | complete | complete |

So **QIO flash mode under QEMU is the cause** of both the NVS wipe and the
LittleFS failure, and a persisted setting in the image cannot work with QIO.
Why QIO fails was not traced. A hypothesis from reading the pinned source: the S3
SPI controller model (`hw/ssi/esp32s3_spi.c`) counts a command's dummy cycles as
single-lane bits rounded up to bytes, while QIO sends the address, mode bits and
dummy cycles over four lanes. That has not been tested. The decision to take a
firmware variant now and revisit QEMU later is recorded in #125.

## What is still not tested

- **The timing of transmit bytes against the chip.** The backend stamps them at
  the rising edge of driver-enable, as the ESP32 attachment effectively does; how
  close that is to the S3's real UART was not measured, and a controller that
  drops driver-enable early cannot be detected in QEMU mode (`attach.h`).
- **Replays.** Two runs with the same seed were not compared byte for byte.
- **A released image.** Everything above used throwaway or branch builds. Nothing
  is released: the variant (radio off, DIO flash) has to be published in a tagged
  release before it can be pinned.
- **The backend is a prototype.** It is open as #123, not merged, and not covered
  by a test against a released image.

## Options

| Option | What it takes | Verdict |
| --- | --- | --- |
| **A. A released QEMU variant of the controller:** radio off (`-DSFCTL_RADIO_OFF`) and DIO flash mode, published as its own asset set next to the normal one. | One more env on the firmware side, which exists as a branch build; a tagged release with the assets and the `.elf`. Production is unchanged. | **Chosen for now** (#125). |
| A0. A persisted radio-off setting in the image (the first ask). | A key written into the NVS partition by the image builder. | **Falsified:** under QIO flash the framework wipes NVS at boot, so the key is lost. Works only with DIO flash, where option A needs no setting at all. |
| B. Emulate the radio in QEMU. | A PHY/RF register model for the S3: a QEMU patch, large, and what it must model is the closed PHY library's behaviour. | No. |
| C. Neutralise the calibration in the ROM. | Patch the ROM copy per routine. Shown to work for one routine, but the next calibration step is in the firmware's own library, which we do not patch. | No: it does not scale and edits what we test. |
| D. Give up QEMU scenarios on the S3. | QEMU only boots the released image; scenarios stay native. Rewrite #45's QEMU criterion. | The fallback if A is not delivered. |
| E. Fix QIO flash reads in QEMU. | A patch to the S3 SPI controller model, carried or sent to the fork's author. | Possible later (#125); it would make DIO unnecessary. |

## Recommendation

1. **Keep the observation design.** The S3 backend of the launcher's glue
   resolves the GPIO device and connects to the lines for pins 4 and 7, taps UART1
   through a chardev, reads the virtual clock and injects through
   `qemu_chr_be_write`. The bus model, the native modules and the lockstep stay
   as they are. No QEMU patch. A prototype is open as #123.
2. **Take the firmware variant** (option A): a tagged release with the radio off
   and DIO flash mode as its own asset set, with the `.elf`. This is the standing
   ask on the firmware repository's issue #102. The persisted-setting route (A0)
   is dropped for QEMU use.
3. **Then finish the work:** pin that release, add S3 scenarios in QEMU mode and
   re-enable the S3 console tests (`missing_pieces`), and compare the results with
   native mode.
4. If the firmware cannot offer (2), take option D and rewrite #45, or look at
   option E.

## Reproducing

In the development container, with the QEMU library built (`qemu/build.sh`) and
the image fetched (`python tools/fetch_controller_release.py --out build/controller`):

```sh
gcc -O1 -o build/s3probe qemu/spikes/s3probe.c -ldl
cp build/controller/flash.bin build/flash-run.bin
S3PROBE_NO_ICOUNT=1 build/s3probe build/qemu/lib/libqemu-xtensa.so all -- \
  -M esp32s3 -L build/qemu/src/pc-bios \
  -drive file=build/flash-run.bin,if=mtd,format=raw -nographic \
  -global driver=timer.esp32s3.timg,property=wdt_disable,value=true \
  -serial file:build/uart0.log
```

`all` watches every pin of the first bank; give pin numbers (`4 7`) to watch
only those. Add `-gdb tcp:127.0.0.1:1234` and read the program counters with a
GDB client to repeat the diagnosis; the ROM and firmware symbol files are
Espressif's `esp-rom-elfs` release and the release's `.elf` asset.
