# Container image

The image carries the `sfemu` tool and the toolchain, and no firmware. At run
time the entrypoint fetches the firmware commit named in `firmware.json` into
a cache directory and builds the native executables there, so the image never
contains a firmware-linked build or a copy of the firmware source.

```sh
docker build -t split-flap-emulator .
docker run --rm -v sfemu-cache:/home/sfemu/.cache/sfemu split-flap-emulator build
docker run --rm -v sfemu-cache:/home/sfemu/.cache/sfemu -v "$PWD/out:/out" \
  split-flap-emulator run /opt/sfemu/scenarios/three-modules.yaml \
  --hardware /opt/sfemu/hardware/three-modules.yaml --out /out/run
```

| Command | Effect |
| --- | --- |
| `build` | Fetch the pinned firmware and build the module (and the native wall, when the firmware has a cooperative controller entry point). |
| `run SCENARIO ...` | `build`, then `sfemu run ... --mode native` with the build identity. When the pinned firmware has no cooperative controller entry point there is no native wall to run: `run` says so and exits with status 2 without running anything. |
| anything else | Passed to `sfemu`, or run as a program (`bash`). |

Mount a volume on `/home/sfemu/.cache/sfemu` to keep the fetch and build
between runs. The base image is pinned by digest. QEMU mode is not part of
the image yet.

## File ownership

The container runs as the user `sfemu`, uid 1000. A named volume on the cache
directory starts out writable by that user. A host directory mounted with
`-v "$PWD/out:/out"` is owned by whoever created it, and on Linux the run
cannot create its output there unless that is uid 1000. Either:

- create the directory ahead of time and give it to uid 1000
  (`mkdir out && sudo chown 1000:1000 out`), or
- run as your own user with `--user "$(id -u):$(id -g)"`, and also mount the
  cache from a host directory you own (`-v "$PWD/cache:/home/sfemu/.cache/sfemu"`),
  because the cache inside a named volume belongs to uid 1000 and a different
  user cannot refill it.

Docker Desktop on Windows and macOS maps ownership for bind mounts, so neither
step is usually needed there.

A cache volume can outlive a change of the pinned firmware. The build removes
a native wall left from an earlier pin when the current one cannot build it, so
a run never uses a binary that does not match its recorded build identity.
