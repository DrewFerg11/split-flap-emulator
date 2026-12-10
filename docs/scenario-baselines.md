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
