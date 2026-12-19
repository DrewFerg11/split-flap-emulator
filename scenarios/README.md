# scenarios

Scenarios are YAML documents with `schema: 1`, a `name`, and an ordered
`steps` list. See [three-modules.yaml](three-modules.yaml) for enumeration,
homing and movement against the QEMU controller with native module processes.

| Step | Value |
| --- | --- |
| `send` | One console command. Quote commands that begin with `*`. |
| `wait_for` | A literal substring in the next lines received from the console. Consumes lines through the match. |
| `wait_for_all` | A list of distinct literal substrings in the next console lines. All must appear within one timeout, in any order. |
| `assert_console` | A literal substring in the lines already consumed since the most recent `send`. |
| `advance` | Positive virtual milliseconds. |
| `wait_settled` | Empty. Wait for all modules to be idle with a quiet bus for `quiet_ms`. |
| `assert_flap` | Mapping with one-based hardware `module`, zero-based `flap`, and optional `tolerance_flaps`. Distance wraps at the end of the drum. |
| `inject_fault` | Mapping with one-based hardware `module`, fault `kind`, and exactly one of `at_ms` (an absolute virtual time) and `in_ms` (virtual milliseconds after this step runs, at least 100), plus `duration_ms` for `power_loss` (required) and `brownout` (default 10). `in_ms` times a fault from a point in the scenario: placed after the `wait_for` of the Nth move, it strikes after N moves. |
| `set_bus_noise` | Replace RX noise using a 32-bit `seed` and optional `drop_ppm`, `duplicate_ppm`, and `bit_flip_ppm` rates (0 to 1,000,000 each). Omitted rates are zero. |

A module on the firmware's default settings homes and then moves on to flap 0,
the blank (`foff` 8142 counts past the hall edge, `rest` 0), so after
`N home` the controller reports `[N] at flap 0:` and not `[N] homed`. A scenario
that wants homing alone sets `rest -1` first.

Defaults are 30 wall-clock seconds per wait, a 20 virtual millisecond quiet
period, and a flap tolerance of 0.25. Set `timeout_s`, `quiet_ms`, and
`tolerance_flaps` at the top level to override them. Acceptance bands can
range from 0 to 0.5 flaps.

The QEMU controller runs continuously. `advance` waits for at least the
requested virtual time after the step begins. Settling uses the simulated bus
and motor state. Flap assertions sample the actual model position. The QEMU
and native backends can schedule `reset`, `hall_stuck_high`, `hall_stuck_low`,
`hall_noisy`, `hall_restore`, `motor_jam`, `motor_dead`, `motor_restore`, `power_loss` and
`brownout` on a native module. Faults must be scheduled before their absolute
virtual timestamp. A firmware reset preserves the physical state and active
physical faults. A reset chip's pins float, so the motor coasts and the bus
driver and enumeration output are released.

`power_loss` and `brownout` reset the module and then keep its supply down for
`duration_ms` of virtual time: the drum coasts on its momentum, the module hears
and answers nothing, and no hall edge reaches it. When the supply returns the
firmware boots fresh, reports itself unplaced, and the controller must place it
again and re-push its saved settings. A brownout is the short kind (a sag below
the reset threshold, 10 ms unless set); the mechanics are the same. Unsupported fault
kinds fail with the scenario and step number.

`set_bus_noise` applies to each receiver immediately and replaces the
previous rates. Use a seed with no rates to restore clean reception.

With the binaries and image listed in [the QEMU guide](../qemu/README.md),
install the development dependencies and run
`pytest tests/test_scenario_qemu.py -rs` to exercise the checked-in scenario.

## Native regression scenarios

Run the same three-module scenario with `--mode native`, or pair a
scenario below with its wall description. The
[baseline guide](../docs/scenario-baselines.md) covers capturing and
checking run artifacts.

| Scenario | Hardware | Checks |
| --- | --- | --- |
| [Mixed rows](mixed-wall-enumeration.yaml) | [Mixed sizes](../hardware/mixed-sizes.yaml) | All three modules are placed across two uneven rows. |
| [Calibration](calibrate-module.yaml) | [Three modules](../hardware/three-modules.yaml) | The controller measures two revolutions and saves a flap offset. |
| [Stall and recovery](stall-and-recover.yaml) | [Three modules](../hardware/three-modules.yaml) | A low-duty home stalls and homing succeeds after restoring normal duties. |
| [Bus timeouts and recovery](bus-timeouts-and-recovery.yaml) | [Three modules](../hardware/three-modules.yaml) | A seeded drop triggers a retry, sustained noise causes timeouts, and the wall enumerates after noise is cleared. |
| [Self-test](self-test.yaml) | [Self-test](../hardware/self-test.yaml) | The module self-test passes on a sound module, reports `counts run backwards` for a module whose encoder wires are swapped (`direction: -1`), and `no encoder counts` for a module whose motor dies before its test. |
| [Hot plug](hot-plug.yaml) | [Three modules](../hardware/three-modules.yaml) | A module loses power and comes back with no address or settings, and the controller finds it with no command sent, places the wall again, pushes its saved flap offset back and homes it there. QEMU mode only: the controller's hot-plug check runs in its console task, which the native build does not have. |
| [Power loss and recovery](power-loss-and-recovery.yaml) | [Three modules](../hardware/three-modules.yaml) | A 300 ms power loss on one module and a brownout on another each reset them. The controller places them again, re-pushes their saved settings, and the settings are still the ones saved before. |
| [PY32 encoder wrap](py32-encoder-wrap.yaml) | [Three modules](../hardware/three-modules.yaml) | One module makes twenty revolutions of forward moves, which passes the PY32's 16-bit encoder counter through three or more wraps, then homes. Its baseline pins every move's error, so a position lost in a wrap (a jump of 65,536 counts) is drift; the seam's unit tests check the counts exactly. |
| [21-row move](table-21x3-move.yaml) | [21-row table](../hardware/table-21x3.yaml) | Every module is placed and reports completion of a broadcast flap move. |
