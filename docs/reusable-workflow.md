# Running the emulator on firmware pull requests

The firmware repository can run the emulator's native scenarios on its own
pull requests by calling the reusable workflow
`.github/workflows/reusable-native.yml`.

```yaml
name: Emulator
on: pull_request

jobs:
  emulator:
    # Replace <commit-sha> with a commit of this repository that contains the
    # workflow (see "Pin a version"), and use the same value for emulator-ref.
    uses: DrewFerg11/split-flap-emulator/.github/workflows/reusable-native.yml@<commit-sha>
    with:
      firmware-ref: ${{ github.event.pull_request.head.sha }}
      emulator-ref: <commit-sha>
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

The job fails, rather than skipping, when the firmware revision lacks either
seam the native wall needs: the cooperative controller entry point or the
module hardware seam. The error names what is missing. A pull request must not
pass because nothing could be checked.

## Pin a version

Reference the workflow by a commit SHA, or by a release tag once one is cut
(this repository has no release yet, so a tag in the example would not
resolve), and update it deliberately. The scenarios and tools come from `emulator-ref`, so a moving
`main` would change results without a change in the firmware repository.

## Trying a call

`Reusable / Native self-test` (`reusable-native-selftest.yml`) is a scratch caller that runs by hand
(`workflow_dispatch`) with a firmware ref and calls the workflow from this
repository.
