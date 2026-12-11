# Modes

Two modes share one physical model, one bus model and one scenario format.

| | Native | QEMU |
| --- | --- | --- |
| Controller | The firmware source, compiled for the PC against shims | The released binary on an emulated ESP32 |
| Modules | Native processes running the module firmware source | The same native processes, locked to QEMU's clock |
| Wall size | A full wall | A few modules |
| Speed | Fast | Slower |
| Use it for | Everyday scenario and fault testing | Checking that released binaries behave |

Choose with `sfemu run --mode native` or `--mode qemu` (the default). In both
modes the controller sees the same console, so a scenario runs unchanged in
either; the [command-line page](../cli.md) covers speed control and seeds.

A given seed always gives the same run: the hardware seed fixes every module's
true values, and fault and noise streams are seeded from the scenario.
