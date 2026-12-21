# Split-flap emulator user guide

The emulator runs the real split-flap controller and module firmware against a
model of the display hardware: motor, encoder, flap drum, hall sensor,
motor-current sense and the RS-485 bus between the controller and the modules.
Tests drive the wall the way a user or host application does, then check what
the virtual drums show.

Read the pages in this order:

1. [Install](install.md): get the tool and its toolchain.
2. [Hardware files](../../hardware/README.md): describe a wall in YAML.
3. [Scenarios](../../scenarios/README.md): the steps a run performs, and the
   checked-in examples.
4. [Command line and outputs](../cli.md): `sfemu run`, `sfemu replay`, the
   live panel and the files a run writes.
5. [Modes](modes.md): native and QEMU, and which to use.
6. [Known limits](limits.md): what the emulator does not check.

To run the emulator on firmware pull requests, see
[the reusable workflow](../reusable-workflow.md).

For contributors: [development container](../development.md), [the firmware pin](../firmware-pin.md),
[regression baselines](../scenario-baselines.md), the
[performance baselines](../performance.md), the
[module model](../module-model.md) and the [QEMU build](../../qemu/README.md).
