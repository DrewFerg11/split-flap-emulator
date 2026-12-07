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
`CI / QEMU Build` caches the result keyed on the pin, the build script, the ABI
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
