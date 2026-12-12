# Performance and stability

`bench-wall` (built from `shims/module/tests/bench-wall.cpp`) runs a 21-row
wall of 63 real module processes under the lockstep world and prints one JSON
line. `CI / Native` runs it as the `performance (21-row wall)` job and uploads
the line as an artifact.

```sh
cmake --build build/release --target bench-wall
build/release/shims/module/bench-wall --modules 63
```

## What is measured

- **Idle speed:** virtual seconds per host second while the bus is quiet (5
  virtual seconds).
- **Active speed:** the same while the controller sends a discover or unassign
  frame every 20 virtual milliseconds (2 virtual seconds). Frames in flight
  force the narrow window, so this is the expensive case.
- **Peak memory:** the parent's peak plus the largest module process's peak
  for each module, in megabytes.
- **Stability:** the workload runs twice with the same seed. The runs must
  give identical virtual end time, round count, byte events, bytes delivered
  and bus counters, or the benchmark fails.

## Recorded numbers

Measured in the development container on a Windows 11 host (Docker Desktop,
WSL2 backend), Release build:

| Modules | Idle speed | Active speed | Peak memory | Same-seed runs |
| --- | --- | --- | --- | --- |
| 3 | 10.4 | 5.0 | 4 MB | identical |
| 63 | 0.51 | 0.06 | 262 MB | identical |

So a 63-module wall runs at about half of real time when quiet and about one
sixteenth of real time under constant traffic. Most of the host time is the
operating system's, not the model's (one grant is a round trip through every
module process); the idle window width is the main tuning knob (see the
[QEMU guide](../qemu/README.md)).

## Regression thresholds

CI fails when the 63-module run drops below an idle speed of 0.1, an active
speed of 0.01 or exceeds 600 MB, or when the same seed gives different
results. The floors sit about five times below the numbers above because shared
runners are slower and noisier than a workstation; they catch a large
regression, not a small one. Tighten them when CI timings for this job have
been recorded over several runs.
