# Scenario regression baselines

Run a scenario with the same backend, speed and seed used by its baseline.
The comparison tool reads the run artifacts documented in the
[CLI guide](cli.md). It compares the ordered steps, the controller's
move completions, including the target flap, signed error and learned brake
lead in encoder counts, and the results of a calibration: the counts per
revolution `cal` measured and the flap offset `here` saved, which must match
exactly.

```sh
python tools/compare_baseline.py check runs/example path/to/baseline.json
```

The checker exits with 0 for a match, 1 for drift and 2 for unusable
inputs. A failed scenario cannot be promoted into a baseline. Runs with
missing or additional steps or move completions are reported as drift.

## The checked-in baselines

`scenarios/baselines/` holds one reviewed baseline per native scenario and
`index.json`, which names each scenario's wall description and marks the slow
ones. All were captured natively with the default speed and seed, against the
firmware pinned in `firmware.json`.

```sh
python tools/check_baselines.py --build-info build-info.json   # run and check all
python tools/check_baselines.py --build-info build-info.json --only three-modules
python tools/check_baselines.py --build-info build-info.json --include-slow
python tools/check_baselines.py --build-info build-info.json --reuse   # re-check the runs already in --out
```

`CI / Native` runs this after the native scenario tests and fails the job on
drift; the table goes in the job summary. The 21 by 3 table takes a few
minutes, so it is skipped unless asked for (`--include-slow`); the release gate
(plan step P10.1) and `CI / Nightly` ([nightly.md](nightly.md)) run it. `--reuse`
compares the runs already in `--out` and runs nothing, so a drift can be looked at
again without paying for the build and the run.

| Scenario | Error tolerance | What the baseline pins |
| --- | --- | --- |
| `three-modules` | 10 counts, lead 2 | Three homes and three flap moves, with their signed errors and learned leads. |
| `stall-and-recover` | 10 counts, lead 2 | The step sequence and its one move, the rest move a home ends on. |
| `calibrate-module` | 0 | The step sequence and the calibration: 10856 counts per revolution measured, and the flap offset saved. |
| `mixed-wall-enumeration`, `bus-timeouts-and-recovery`, `self-test` | 0 | The step sequence only: these scenarios print no flap-move reports, so there are no move results to compare. |
| `power-loss-and-recovery` | 10 counts, lead 2 | The step sequence and the home after the faults, which runs on settings the controller re-pushed. |
| `py32-encoder-wrap` | 10 counts, lead 2 | The 42 moves through three wraps of the PY32's 16-bit encoder counter, each within a few counts of its target. |
| `table-21x3-move` (slow) | 10 counts, lead 2 | The 126 move completions of the 63-module table. |

Native runs reproduce almost exactly. With the geared drive model
([module model](module-model.md), "The drive") a braked drum stops within
milliseconds, so the move results barely depend on when a command reaches the
controller: over 10 runs each on one machine, every move error and learned lead
in `three-modules` and `stall-and-recover` was identical, and two runs of the
63-module table matched. Every move ends within 4 counts of its target (a flap
is about 209 counts). On a CI runner one learned lead in `three-modules` came
out 6 where the workstation gave 8: the lead the firmware learns follows each
move's own overshoot, which shifts by a count or two with when a command lands.
So the scenarios that report moves allow 10 counts of error and 2 of lead, a
small margin above that spread and far below the hundreds of counts a real
behaviour change moves; the others pin both exactly.

Before the gearbox was modelled the drums coasted for seconds, every move
ended more than a revolution past its target and the learned lead sat at its
600-count cap, so `three-modules` needed a 200-count tolerance for host
timing. Those baselines were re-captured when the model changed (#130).

## Update a baseline

1. Inspect the run report and console output and confirm the intended
   behavior with the scenario's existing assertions.
2. Capture a candidate with explicit tolerances in encoder counts.

   ```sh
   python tools/compare_baseline.py capture runs/example baseline.candidate.json \
     --error-counts 0 --lead-counts 0
   ```

3. Diff the candidate against the current baseline. Review any changed
   target, signed error, learned lead or tolerance before replacing the
   checked-in file. Commit the baseline update with its explanation.

The candidate records step durations in wall seconds for diagnosis.
If a scenario needs timing comparison, `--step-seconds` sets an absolute
tolerance. Normal behavior baselines leave timing comparison disabled
because wall time varies with the runner. Release performance thresholds
are tracked in [P10.4](https://github.com/DrewFerg11/split-flap-emulator/issues/52).
