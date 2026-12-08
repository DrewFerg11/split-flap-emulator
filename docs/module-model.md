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

## Motor friction and the start-up threshold

A drive starts the shaft only when the torque it applies exceeds the static
friction; below that the shaft stays at rest and the firmware sees a stall.
The defaults in `sfemu_motor_params_default` are chosen from what the bench
shows, and the reasoning is kept here so a later measurement can replace it.

**What a duty applies.** The torque at duty `d` from rest is
`ke * d * V / R`: with `ke` = 0.011 V*s/rad, 12 V and 6 ohm that is 22 mNm per
unit duty, so 20 % applies 4.4 mNm and 25 % applies 5.5 mNm. The worst module
the default spread produces (winding +5 %, back-EMF -5 %) applies 0.905 of
that, 3.98 mNm at 20 %.

**What the firmware needs.** The module firmware drives slow decay (drive and
brake PWM), starts every move and every homing at its `slow` duty (20 %) and
ramps from there to `fast` (40 %) or `home` (25 %). The bench modules start at
20 % and 25 % with those defaults. So 20 % has to break away, for every module
the variation can make.

**The defaults.**

| Parameter | Value | Reasoning |
| --- | --- | --- |
| Static friction | 2.5 mNm | Breaks away at 11.4 % duty for the nominal module, and between 9.3 % and 13.8 % across the ±10 % friction draw and the ±5 % winding and back-EMF spreads. In the worst corner 20 % applies 3.98 mNm against 2.75 mNm of friction, a margin of 1.45. A duty of 5 % or less never starts a module. |
| Kinetic friction | 0.8 mNm | The current table (`core/current.h`) reads about 89 mA moving at full duty for the 33 mm module, which is `ke * 0.089 A` = 1.0 mNm of running torque. Viscous friction (2e-6 N*m*s/rad) takes about 0.2 mNm of it at the speeds a drum turns at, leaving 0.8 mNm. The 200 mm row (130 mA) implies 1.4 mNm; it shares the 33 mm numbers until the larger drum is calibrated. |
| Viscous friction | 2e-6 N*m*s/rad | Unchanged. It matters only at high shaft speed (0.2 mNm at 100 rad/s). |

Kinetic friction stays at or below static friction; one friction draw scales
both, so that holds for every realized module.

**What is not known.** The bench only shows that 20 % and 25 % start the drum.
An earlier bench note, that a quarter duty did not start from rest and half
duty did, predates the slow-decay drive (the module firmware's README says low
duties start the motor now); it does not describe the current firmware, and
calibrating to it put break-away at 8 mNm, above what 20 % can apply. No
measurement says how low a duty still starts the real drum, so the value is
the conservative end: low enough that the firmware's defaults start with
margin, not tuned to a threshold nobody has measured. One bench reading would
pin it down: run each module from rest with the firmware's unramped `drive`
mode in 1 % steps and record the lowest duty that turns the drum, with the
supply voltage, for several modules. That gives the break-away torque and its
spread directly. Reading the settled count rate at a few duties would fix the
kinetic and viscous terms the same way.

**Known limit: stopping distance.** After a brake the model's drum runs on
much farther than the bench drum does. The bench firmware's default brake lead
is 8 counts and its learned lead is capped at 600; the model stops a drum that
has been driven for one flap at 20 % about 150 to 850 counts past the brake
point (0.7 to 4 flaps, depending on kinetic friction), and farther after a
longer move. The brake torque the winding gives (`ke^2 * w / R`) is tiny at
these speeds and the drum inertia (5.2e-5 kg*m^2) is large, so the stop is set
by Coulomb friction alone. A bench drum is stopped by something the model does
not have (a gear ratio that multiplies the back-EMF braking, or a much larger
load). That is a separate part of the model from the break-away threshold and
is not changed here; raising kinetic friction to hide it would contradict the
measured running current.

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
