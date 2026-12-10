# Native controller peripherals

The peripheral library supplies the bench controller's Arduino and Preferences
interfaces. The owner supplies the clock, GPIO and byte transport. UART
`flush()` advances one frame time per queued byte, and the owner delivers RX
events during those advances. Settings are stored under an explicit per-run
root. A successful write atomically replaces one blob.

The pinned controller still starts a FreeRTOS bus worker and a separate
console task. It also links ESP32 board, network, filesystem and update
services from its runtime. Building the real controller and verifying the
`?` boot response require a cooperative firmware entry point for this
single-threaded runner. See the
[firmware shim contract PR](https://github.com/DrewFerg11/split-flap/pull/80).
