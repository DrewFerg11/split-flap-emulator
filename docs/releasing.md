# Releasing

A release starts with a semantic-version tag that the maintainer creates and
pushes from `main`. No workflow creates, moves or deletes tags, and only
repository admins can push `v*` tags (the `release tags` ruleset).

| Tag | Meaning |
| --- | --- |
| `v1.2.3` | A release. |
| `v1.2.3-rc.1` | A release candidate, published as a pre-release. |

A version with major number 0 (`v0.1.0`) is also a pre-release.

## The chain

Pushing the tag starts **Release / Gate** (`release-gate.yml`):

1. **check the tag.** The tag has the release format and its commit is on
   `main`.
2. **gate.** The job waits for the admin's approval (the `release`
   environment, which only deploys from `v*` tags), then runs
   `tools/run_release_gate.sh` against the tagged commit and keeps the results
   as the `gate-evidence` artifact.
3. **container** (`release-container.yml`, *Release / Container*). Builds the
   image from the tagged commit, smoke-tests it, publishes it.
4. **github release** (`release-github.yml`, *Release / GitHub Release*).
   Publishes the release with the evidence attached.

Steps 3 and 4 are called workflows that run only if the gate succeeded, and
they have no other trigger, so nothing is published without the approval and a
passing gate.

## Who can approve

Only the repository owner. Three things enforce it, and the last one catches
the others drifting:

- Only admins can push `v*` tags, so only an admin can start a release.
- The `release` environment's only required reviewer is the owner, and it
  deploys only from `v*` tags.
- The gate's first step reads the run's approval history from the API and fails
  unless every approval of the environment is the owner's (and there is at least
  one). So a reviewer added to the environment later cannot release without this
  step failing. The approval record is kept in the gate's evidence
  (`approvals.json`).

## What the gate checks

- The firmware pin (`firmware.json`) is the released controller named in
  `qemu/controller-release.json`, by tag and by commit.
- The released controller image downloads and matches the checksums pinned in
  that file, and boots in QEMU (the ROM, the bootloader, the application).
- Every native scenario passes, and matches its reviewed baseline, including
  the slow 21 by 3 table (see [scenario baselines](scenario-baselines.md)).
- The Python test suite passes.

A test that is skipped has checked nothing, so the gate fails if the QEMU boot
test or the native scenario tests are reported as skipped.

**Not checked yet:** scenarios driven through the controller's console in QEMU.
The released controller is an ESP32-S3 image, and the S3 machine in QEMU has no
bus attachment, so those tests skip and the scenarios are checked natively
instead. The release notes say so. See [QEMU limits](qemu-limits.md).

## What is published

- **Image:** `ghcr.io/drewferg11/split-flap-emulator:<version>`. A release
  candidate gets only its own version tag. `latest` moves only for a release
  that is not a pre-release. The image carries no firmware.
- **GitHub release:** titled `Split-Flap Emulator <version>`, marked a
  pre-release for a candidate or a 0.x version, with notes naming the image
  and its digest, the firmware pin, the pinned checksums and the gate run, and
  `gate-evidence.zip` attached (logs, test reports, the baseline runs and a
  summary).

The release workflow checks that the tag still names the gated commit before
and after it creates the release, and deletes the release (not the tag) if it
moved. It never overwrites an existing release.

## Cutting a release candidate

Use a release candidate to exercise the whole chain.

1. Make sure `main` is green and holds what you want to release. To see what
   the gate will check about the firmware: `python tools/release.py pin`.
2. Tag the commit on `main` and push the tag:

   ```sh
   git switch main && git pull
   git tag -a v0.1.0-rc.1 -m "Release candidate 0.1.0-rc.1"
   git push origin v0.1.0-rc.1
   ```

3. In **Actions**, open the *Release / Gate* run and approve the `release`
   deployment.
4. When the run finishes, check the release page and the package, and read the
   gate's summary.

To rehearse the gate's checks without a tag, run them yourself in the
development container (it needs the QEMU library from `qemu/build.sh`):

```sh
bash tools/dev.sh bash tools/run_release_gate.sh build/gate-evidence v0.0.0-rehearsal "$(git rev-parse HEAD)"
```

## When something fails

- **The gate fails:** nothing is published. Fix it on `main` and tag a new
  version. Do not move or reuse a tag.
- **The container job fails:** nothing is pushed unless the failure is after the
  push step; check the package. The GitHub release is not created.
- **The release job fails after the image is published:** the image exists
  without a release. Fix the cause and tag a new version, and delete the
  orphaned image version in the package settings if it should not stay.

## One-time setup

- The `release` environment needs the admin as its reviewer and may deploy only
  from `v*` tags. The `release tags` ruleset restricts creating, moving and
  deleting those tags to admins.
- GitHub creates the container package on the first push. After that, the
  repository must have write access to it (the package's *Manage Actions
  access* setting) for later pushes to succeed, and the package should be linked
  to the repository.
