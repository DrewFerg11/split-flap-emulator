# Running the emulator on firmware pull requests

The firmware repository can run the emulator's native scenarios on its own
pull requests by calling the reusable workflow
`.github/workflows/reusable-native.yml`.

```yaml
name: Emulator
on: pull_request

jobs:
  emulator:
    uses: DrewFerg11/split-flap-emulator/.github/workflows/reusable-native.yml@v0.1.0
    with:
      firmware-ref: ${{ github.event.pull_request.head.sha }}
      emulator-ref: v0.1.0
```

## Inputs

| Input | Default | Meaning |
| --- | --- | --- |
| `firmware-ref` | required | Firmware commit, branch or tag to test. |
| `firmware-repository` | `DrewFerg11/split-flap` | Where the firmware lives. |
| `emulator-ref` | `main` | Emulator revision supplying scenarios and tools. Give the same version as the `uses:` reference. |

## Outputs

| Output | Meaning |
| --- | --- |
| `firmware-commit` | The full commit the scenarios ran against. |
| `result` | `passed` when every native scenario passed. |

## What it does

It checks out the emulator and the firmware, builds the native controller,
wall and module executables in the development container, and runs the native
scenario tests (`tests/test_cli_native.py`) against that firmware.

The job fails, rather than skipping, when the firmware revision has no
cooperative controller entry point: a pull request must not pass because
nothing could be checked.

## Pin a version

Reference the workflow by a release tag or a commit SHA and update it
deliberately. The scenarios and tools come from `emulator-ref`, so a moving
`main` would change results without a change in the firmware repository.

## Trying a call

`CI / Reusable Self-test` is a scratch caller that runs by hand
(`workflow_dispatch`) with a firmware ref and calls the workflow from this
repository.
