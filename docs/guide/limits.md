# Known limits

The emulator models the physical system, not the electronics, so it cannot
find faults that live there.

- **Not modelled:** the PCBs electrically, the display applications, and
  reverse motor polarity (the drum model turns one way; a reverse drive brakes
  and is counted).
- **Timing approximations:** modules run in lockstep windows. A module byte
  that starts and ends inside one window reaches the other receivers at the
  end of that window, late by less than the window width. A module's own
  timeline does not depend on the window width.
- **Real-time pacing:** `--speed realtime` aligns virtual time to the host
  clock but can fall behind when the model or guest is busy.
- **QEMU mode** runs the ESP32 controller build only, with a few modules. The
  [QEMU guide](../../qemu/README.md) lists its known limits, and
  [what QEMU mode can and cannot check](../qemu-limits.md) summarises them.
- **Native mode** needs a firmware revision with the cooperative controller
  entry point; at a pin without it, native runs report that the controller is
  unavailable.
- **Fault injection** covers sensors, motors, the bus, and module resets and
  power loss. A controller reset in the middle of a move is not yet covered.
