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
   repository for a way to start the controller with the radio off, which the QEMU
   image builder can set. Details and fallbacks below.
4. **Follow-up, confirmed:** the firmware repository supplied a throwaway test
   build that skips the radio start (firmware issue #102). On the stock S3
   machine it reaches its bus, and with native modules attached it enumerates
   all three of them. See "Follow-up: the no-radio test build".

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

## Follow-up: the no-radio test build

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
blocker, and nothing else needed patching. With the launcher's S3 backend
(`qemu/s3.c`) attached to three native modules, the controller's boot-time
enumeration completes: it assigns addresses 1, 2 and 3 to the three modules'
UIDs, and each module then answers 19 polls. Run with
`-icount shift=3,sleep=off`, 40 s of virtual time pass in about 30 s of wall
time.

How the backend gets what the ESP32 library would have called back with:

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

### What the test build could not show

- **The console.** This build prints nothing on UART0 after the boot log, and
  commands sent to UART0 caused no bus traffic: after enumeration only the
  periodic polls continue. The rc.3 image mirrored its console to UART0. Scenarios
  drive the controller through the console, so a move or a home could not be
  tried. The firmware repository has been asked (issue #102).
- **LittleFS** still logs `mount failed (-84)` on every boot. It is unrelated.

## What is still not tested

- **A move and a home on the S3 in QEMU.** They need the console on UART0 (above).
- **The timing of transmit bytes against the chip.** The backend stamps them at
  the rising edge of driver-enable, as the ESP32 attachment effectively does; how
  close that is to the S3's real UART was not measured, and a controller that
  drops driver-enable early cannot be detected in QEMU mode (`attach.h`).
- **Replays.** Two runs with the same seed were not compared byte for byte.
- **A released image.** Everything above used the throwaway build; the real
  setting comes in a later controller release.

## Options

| Option | What it takes | Verdict |
| --- | --- | --- |
| **A. A way to start the controller with the radio off.** A persisted setting honoured before any Wi-Fi, Bluetooth or PHY start; `tools/fetch_controller_release.py` writes it into the flash image. | A small firmware change, in the next controller release. The released binary is otherwise unmodified. | **Recommended.** |
| B. Emulate the radio in QEMU. | A PHY/RF register model for the S3: a QEMU patch, large, and what it must model is the closed PHY library's behaviour. | No. |
| C. Neutralise the calibration in the ROM. | Patch the ROM copy per routine. Shown to work for one routine, but the next calibration step is in the firmware's own library, which we do not patch. | No: it does not scale and edits what we test. |
| D. Give up QEMU scenarios on the S3. | QEMU only boots the released image; scenarios stay native. Rewrite #45's QEMU criterion. | The fallback if A is refused. |

## Recommendation

1. **Keep the observation design.** The S3 backend of the launcher's glue would
   resolve the GPIO device and connect to the lines for pins 4 and 7, tap UART1
   through a chardev, read the virtual clock and inject through
   `qemu_chr_be_write`. The bus model, the native modules and the lockstep stay
   as they are. No QEMU patch.
2. **Ask the firmware repository for a radio-off start** (option A): can the
   controller read a persisted setting, early in boot, that skips starting the
   radio? Once it can, the QEMU image builder sets it. If the setting cannot be
   persisted in a place our image builder can write (NVS or the file system), say
   where it can.
3. **Then finish the prototype.** Done for enumeration: `qemu/s3.c` attaches the
   stock S3 machine to the real bus model (above). What remains is a move and a
   home, which need the console, and re-enabling the S3 console tests
   (`missing_pieces`) once a release has both the radio-off setting and the
   console on UART0.
4. If the firmware cannot offer (2), take option D and rewrite #45.

Separately, the released image reports a LittleFS mount failure ("Corrupted dir
pair") on boot under QEMU. It is not the blocker here and its cause is unknown,
but it may matter if a radio-off setting would live in the file system.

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
