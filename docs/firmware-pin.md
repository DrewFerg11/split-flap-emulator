# The firmware pin

The emulator tests one firmware commit, named twice:

| File | What it pins |
| --- | --- |
| `firmware.json` | The firmware source native mode builds: the controller library and the module firmware, from one commit. |
| `qemu/controller-release.json` | The released controller image QEMU mode boots (the `controller-qemu` assets), with the SHA-256 of each. |

Both name the same commit, a controller release (`fw/controller/vX.Y.Z[-rc.N]`).
`tools/fetch_controller_release.py` refuses a manifest whose commit differs from
`firmware.json`, so native and QEMU runs always compare the same firmware.

The pin decides what the emulator's own checks run against: CI, the reviewed
baselines, QEMU mode and the release gate. It does not decide what a firmware pull
request is tested against: the firmware repository's `CI / Emulator` builds the pull
request's own commit ([reusable workflow](reusable-workflow.md)), and the nightly
run also tests the firmware's `main` branch ([nightly](nightly.md)).

## Moving it

`CI / Firmware pin` (`.github/workflows/ci-firmware-pin.yml`) runs once a day and
can be run by hand. `tools/repin_firmware.py` takes the newest controller release
that publishes the QEMU build and a `SHA256SUMS` file. When that release is newer
than the pin, the tool downloads the four `controller-qemu` assets, checks each
against `SHA256SUMS`, resolves the tag's commit and rewrites both files. The fetch
tool then assembles the flash image from the new manifest, and the job opens a pull
request titled `build: pin controller vX.Y.Z...` that lists the firmware commits in
between.

Every check runs on that pull request against the new firmware. A baseline drift or
a parity difference is a change in the firmware's behaviour: re-capture the baseline
in the same pull request when the change is intended
([scenario baselines](scenario-baselines.md)), or fix the firmware when it is not.

Run by hand, the workflow takes an optional `tag` to pin a given release instead of
the newest. A release older than the pin is refused unless the run's `allow_older`
box is ticked (`--allow-older`), so a typo cannot move the pin backwards. The pinned
tag must also still name the pinned commit: a release re-cut under the same tag is
refused, to be checked before it is pinned again. The tool checks the new pin with
the fetch tool's own manifest and pin checks before it writes anything, and sends
its token only to the GitHub API, never to an asset download or across a redirect
to another host. It runs locally the same way:

```sh
GH_TOKEN=$(gh auth token) python3 tools/repin_firmware.py            # the newest release
GH_TOKEN=$(gh auth token) python3 tools/repin_firmware.py --tag fw/controller/v0.1.0-rc.7
```

## The REPIN_TOKEN secret

A pull request opened with a workflow's own `GITHUB_TOKEN` starts no other
workflows, so none of the required checks would run on it. Give the repository a
`REPIN_TOKEN` secret and the workflow pushes the branch and opens the pull request
with it instead, and the checks start as for any other pull request. The token
needs, on this repository only:

- **Contents:** read and write (to push the branch)
- **Pull requests:** read and write (to open the pull request)

A fine-grained personal access token or a GitHub App installation token both work.
Without the secret the workflow still opens the pull request, with a note to close
and reopen it, which starts the checks.
