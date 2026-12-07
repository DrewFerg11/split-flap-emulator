# Module description and variation

One module description drives everything the physical model needs to know
about a module. This page states what the description holds, how a scenario
seed turns it into one particular module, and the line between what the model
knows and what the firmware may touch. The code is `core/module.h`,
`core/module.c` and the loader in `core/hwconfig.c`.

## What a module description holds

| Field | Meaning | Default |
| --- | --- | --- |
| `size` | Size class: `"33mm"` or `"200mm"`. Selects the bench-table row for the current sense. | `"33mm"` |
| `flaps` | Flaps on the drum, 1 to 1024. | 52 |
| `counts_per_revolution` | Encoder counts (both quadrature edges) per nominal drum turn. Values within range are rounded to the nearest whole count when building a module description. | required |
| `direction` | `1`, or `-1` for swapped encoder wires. | 1 |
| `hall_offset_degrees` | Degrees from the hall magnet's falling edge to flap zero's center. | required |
| `backlash_degrees` | Gear-train backlash, in degrees of shaft rotation. | required |
| `uid` | The 96-bit module identity, 24 hex digits. | derived from the seed |
| `row` | Display row the module sits in. | required |

The file form is the per-module object of the hardware description
(`core/hwconfig.h`, schema version 1). The last four optional keys are
additions inside schema 1: an older reader ignores keys it does not know, so
no version bump is needed.

Beyond the file, a description carries the nominal motor and friction
parameters (`sfemu_motor_params`), the current-sense table
(`sfemu_current_params`) and the variation spread. The two size classes
differ today in one number, the full-duty move current from the bench table
(89 mA for 33 mm, 130 mA for 200 mm). Everything else is shared until the
larger drum is calibrated; a size-specific value goes into the defaults
function, not into callers.

A module that gives no `uid` gets one derived from the scenario seed and its
index, through a stream of its own, so identities are reproducible without
disturbing the variation draws.

## Seeded variation

`sfemu_module_realize(desc, scenario_seed, module_index)` produces a module's
**true values**: the description's numbers moved by seeded draws. The draws
come from the mechanics-variation stream for that module (`core/rng.h`), taken
in a fixed order every time, so the result depends only on the description,
the seed and the index. The same inputs always give the same module; a
different seed, or a different module under the same seed, gives a different
one.

Each draw is uniform in [-1, 1] with a fixed resolution and scales one
quantity:

| Draw | Applied to | Spread (default) |
| --- | --- | --- |
| 1 | Winding resistance | ±5 % |
| 2 | Back-EMF constant | ±5 % |
| 3 | Static **and** kinetic friction together | ±10 % |
| 4 | Backlash | ±20 % |
| 5 | Hall position | ±0.5 degrees |

One friction draw scales both friction values so kinetic friction never
overtakes static friction. A spread of zero gives exactly the nominal value,
and the draw is still taken, so a later change to one spread never reshuffles
the others. The spreads are validated: relative spreads lie in [0, 0.5).

## True values and firmware settings

The model's true values (the realized motor, drum and current parameters) are
fixed when a module is assembled and are never written again. The firmware
sees the model only through its reads (encoder count, hall level, the current
sense) and its commands (drive, brake, coast). The one configuration surface
it has is `sfemu_module_settings`: a duty ceiling and whether its starts
ramp. These shape what the firmware commands; they cannot change a true
value, so a firmware that is wrong about its hardware stays wrong in the
model. `core/tests/test-module.c` runs a module through a sequence of
settings and commands and asserts after each that every true value is exactly
what was realized.
