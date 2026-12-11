# Native controller peripherals

The peripheral library supplies the bench controller's Arduino and Preferences
interfaces. The owner supplies the clock, GPIO and byte transport. UART
`flush()` advances one frame time per queued byte, and the owner delivers RX
events during those advances. Settings are stored under an explicit per-run
root. A successful write atomically replaces one blob.

The [cooperative firmware entry point](https://github.com/DrewFerg11/split-flap/pull/81)
builds the real bus and bench console on one thread. With that firmware
available locally, configure and run the boot check using its `firmware/`
directory. When the firmware pin includes `bench.h`, CMake uses the pin
automatically.

```sh
cmake --preset asan-ubsan -DSFEMU_CONTROLLER_FIRMWARE_DIR=/path/to/split-flap/firmware
cmake --build --preset asan-ubsan
ctest --preset asan-ubsan -R controller
```

See the [firmware shim contract](https://github.com/DrewFerg11/split-flap/pull/80)
for the timing and platform boundaries.
