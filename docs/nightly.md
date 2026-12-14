# Nightly checks

`CI / Nightly` (`.github/workflows/ci-nightly.yml`, plan step P10.2) runs the
checks that are too long or too wide for a pull request. It starts at 03:30 UTC
every day and can be started by hand (Actions, CI / Nightly, Run workflow), with
the number of soak seeds as its one input.

It runs twice, as two jobs: once against the firmware commit pinned in
`firmware.json`, and once against the head of the firmware repository's `main`
branch. The second one is how a firmware change that breaks the emulator shows
up the next night instead of at the next pin bump. Against `main` the baselines
move whenever the firmware's behaviour does, and that is the signal; the job's
summary names the commit it tested.

Each job runs `tools/run_nightly.sh`, which does these steps and records the
result of each:

| Step | What it checks |
| --- | --- |
| `native-scenarios` | `tests/test_cli_native.py`: a reset with saved settings, stuck and restored hall sensor, jammed and dead motor, dropped and clashing bus bytes. Fails if any test was skipped. |
| `baselines` | Every scenario against its reviewed baseline, the slow 21 by 3 table (63 modules) included. |
| `soak` | `tools/soak.py`: each soak scenario once for each of 200 seeds, checking what the scenario itself asserts. These include the PY32 encoder-wrap scenario and the power loss and brownout scenario, so every fault class is in the soak. |

The soak's seeds are `GITHUB_RUN_NUMBER * 1000` and the next 199, so each night
covers new ones. A failure names its seed, and the summary prints the command
that repeats it:

```sh
sfemu run scenarios/three-modules.yaml --hardware hardware/three-modules.yaml \
  --mode native --seed 4242 --out runs/repeat --build-info build/identity.json
```

## Failures

A failed night opens one issue titled **Nightly run failing**, or comments on it
if it is open already. The text links the run and includes each job's summary.
A night that passes again comments too. Nothing closes the issue except the
maintainer. The workflow has write access to issues for this, and nothing else
beyond reading the repository.

The evidence (logs, the pytest report, every baseline and soak run directory) is
attached to the run as `nightly-pinned` and `nightly-main`.

## Running it locally

```sh
bash tools/dev.sh bash tools/run_nightly.sh build/nightly pinned 20 1000
bash tools/dev.sh bash tools/run_nightly.sh build/nightly main 20 1000
```

A soak of 200 seeds takes about twenty-five minutes (a run is about a second and a half); the rest about four.
