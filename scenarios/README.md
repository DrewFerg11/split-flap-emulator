# scenarios

Scenarios are YAML documents with `schema: 1`, a `name`, and an ordered
`steps` list. See [three-modules.yaml](three-modules.yaml) for enumeration,
homing and movement against the QEMU controller with native module processes.

| Step | Value |
| --- | --- |
| `send` | One console command. Quote commands that begin with `*`. |
| `wait_for` | A literal substring in the next lines received from the console. Consumes lines through the match. |
| `assert_console` | A literal substring in the lines already consumed since the most recent `send`. |
| `advance` | Positive virtual milliseconds. |
| `wait_settled` | Empty. Wait for all modules to be idle with a quiet bus for `quiet_ms`. |
| `assert_flap` | Mapping with one-based hardware `module`, zero-based `flap`, and optional `tolerance_flaps`. Distance wraps at the end of the drum. |
| `inject_fault` | Mapping with one-based hardware `module`, fault `kind`, and absolute virtual time `at_ms`. |

Defaults are 30 wall-clock seconds per wait, a 20 virtual millisecond quiet
period, and a flap tolerance of 0.25. Set `timeout_s`, `quiet_ms`, and
`tolerance_flaps` at the top level to override them. Acceptance bands can
range from 0 to 0.5 flaps.

The QEMU controller runs continuously. `advance` waits for at least the
requested virtual time after the step begins. Settling uses the simulated bus
and motor state. Flap assertions sample the actual model position. The QEMU
backend supports the `reset` fault for a native module. A reset must be
scheduled before its absolute virtual timestamp and preserves the model's
physical state. Unsupported fault kinds fail with the scenario and step number.

With the binaries and image listed in [the QEMU guide](../qemu/README.md),
install the development dependencies and run
`pytest tests/test_scenario_qemu.py -rs` to exercise the checked-in scenario.
