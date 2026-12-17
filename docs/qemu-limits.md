# What QEMU mode can and cannot check

QEMU mode runs the controller firmware, built at the pinned firmware commit, as
a guest and attaches it to the simulated bus. The modules on that bus are native processes running
the module firmware against the drum and motor model. This page says what that
arrangement can find and what it cannot. The [QEMU guide](../qemu/README.md)
has the details behind each point, and the [user guide](guide/limits.md) lists
limits shared by both modes.

## What it checks

- **The real controller binary.** The image is the firmware repository's
  released ESP32-S3 controller build, checked against pinned checksums
  (`qemu/controller-release.json`): the release's QEMU build of the controller,
  which is the production source with the radio fixed off and DIO flash (see
  below). It boots through the ROM and bootloader into the application, prints
  its banner and help text on UART0 and answers its console. A build that
  compiles but does not boot is found here and not in native mode.
- **The protocol end to end.** Enumeration, placement, pings, flap moves,
  homing and calibration run between the controller and the modules over the
  simulated bus, paced at the bus's baud rate.
- **Recovery paths.** Bus noise (dropped, duplicated and bit-flipped bytes),
  module resets, power loss and brownout, stuck hall sensors and jammed or
  dead motors can be scheduled in a scenario, and the controller must notice,
  retry and place modules again.
- **Scenario parity with native mode.** The core scenarios run in both modes.
  `CI / QEMU` compares the end state of each run: the same steps, the same
  modules, the same flap counts, and drum positions within a tolerance. The
  report is `tools/check_parity.py`; its table appears in the job summary and
  as the `parity-report` artifact.

## What it cannot check

- **The exact production image.** QEMU mode runs the release's QEMU build, not
  the production one. The emulated chip has no radio, so the production image
  stalls in the radio's calibration; and the S3 machine returns bad data for QIO
  flash reads, so the production image loses its settings at boot. The QEMU
  build differs only in those two settings (radio fixed off, DIO flash), so the
  network code (Wi-Fi, the web UI, MQTT, update checks) is not run in QEMU mode,
  and neither is the production flash mode. The reasons and the alternatives
  are recorded in #125.
- **Other controller chips.** Only the ESP32-S3 controller is built and released
  by the firmware repository. The ESP32 machine and its callbacks remain in the
  launcher (`SFEMU_QEMU_CHIP=esp32`) for a controller image built for it.
- **The PY32 module firmware as a binary.** The modules are the module
  firmware compiled for the host, not an emulated PY32 core. Peripheral timing
  and the PY32's own hardware limits are not exercised (plan step P11.2).
- **Early release of the driver-enable pin.** The guest transmits instantly,
  so the firmware's `flush()` returns at once and the pin drops before the
  frame would have left a real wire. A controller that releases the driver too
  early, clipping its own frame, is not caught here. Native mode blocks virtual
  time for the frame's duration and is where that fault is found.
- **Exact timing between the guest and the host.** The instants at which a
  host process delivers typed console lines to the guest are not part of the
  run, so two runs of one script agree on module behaviour but not on the last
  count of a status read. Scenarios therefore assert outcomes, not counts read
  at a particular moment.
- **Where a drum stops.** The drum and motor model stops a moving drum much
  later than the firmware's default brake lead assumes
  ([module model](module-model.md), "Known limit: stopping distance"): in the
  three-module scenario every home and move ends more than a revolution past its
  target, in both modes (#130). The scenarios assert that a move completes and
  names the flap asked for, not the position reached.
- **Bus effects finer than a lockstep window.** A module byte that starts and
  ends inside one window reaches the other receivers at its end, and two head
  edges inside one pump coalesce into the level the chain holds.
- **A controller and module from different firmware revisions.** By default
  both come from the one pinned revision; a local module override can use a
  different protocol version from the controller image.
- **Faults in the electronics.** The PCBs are not modelled, so supply
  integrity, transceiver behaviour and connector faults are out of reach.

## Reading the parity table

| Parity | Meaning |
| --- | --- |
| `match` | Both modes passed, ran the same steps and ended with each drum within the position tolerance. |
| `differs` | The runs disagree. The detail names the step list, module set, flap count or drum position that differs, and the test fails. |
| `skipped` | There was no native run to compare. Native mode needs a firmware revision with the cooperative controller entry point; at a pin without it, only the QEMU side runs and the table says so. |

The position tolerance is 1 flap. The first comparisons against the released
S3 image (`fw/controller/v0.1.0-rc.4`) were within 0.25 flaps in four of the
five core scenarios. The exception is the three-module scenario, whose homes
and moves overshoot by more than a revolution (#130). Those long moves turn the
difference in when the controller's commands land into a gap that depends on
the machine (3.6 to 3.8 flaps on a workstation, 8.9 on a CI runner), so no
tolerance means anything there. Its drum positions are left out of the
comparison (`positions not compared` in the table, with the gap still shown)
and its steps, modules and flap counts are compared as usual, until #130 is
fixed (`tests/test_cli_qemu_scenarios.py`).
