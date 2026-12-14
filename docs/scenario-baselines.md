# Scenario regression baselines

Run a scenario with the same backend, speed and seed used by its baseline.
The comparison tool reads the run artifacts documented in the
[CLI guide](cli.md). It compares the ordered steps and the controller's
move completions, including the target flap, signed error and learned brake
lead in encoder counts.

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
minutes, so it is skipped unless asked for (`--include-slow`), and nothing runs it on a
schedule yet: it is checked by hand and by the release gate (plan step
P10.1), and a nightly run is planned (P10.2). `--reuse`
compares the runs already in `--out` and runs nothing, so a drift can be looked at
again without paying for the build and the run.

| Scenario | Error tolerance | What the baseline pins |
| --- | --- | --- |
| `three-modules` | 200 counts | Three homes and three flap moves, with their signed errors and learned leads. |
| `stall-and-recover` | 0 | The step sequence and its one move, the rest move a home ends on (identical in 30 runs). |
| `mixed-wall-enumeration`, `calibrate-module`, `bus-timeouts-and-recovery` | 0 | The step sequence only: these scenarios print no flap-move reports, so there are no move results to compare. |
| `table-21x3-move` (slow) | 0 | The 126 move completions of the 63-module table. |

Native runs reproduce exactly except for one thing. In `three-modules`, the
final error of a flap move after a home varies from run to run, because the
instant a command reaches the controller depends on host timing and the drum is
still rolling when it is read. Over 30 runs the spread was 0, 0, 0, 11, 58 and
112 counts for the six moves (a flap is about 209 counts), the homes did not
vary, and the learned lead stayed at its limit of 600. The 200-count tolerance
is above that spread and far below the thousands of counts a real behavior
change moves: raising counts per revolution by about 6 % shifted three moves by
1,700 to 8,600 counts and was reported as drift. The other scenarios reproduced
exactly in repeated runs, so their tolerance is 0.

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
