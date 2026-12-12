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
| `run SCENARIO ...` | `build`, then `sfemu run ... --mode native` with the build identity. |
| anything else | Passed to `sfemu`, or run as a program (`bash`). |

Mount a volume on `/home/sfemu/.cache/sfemu` to keep the fetch and build
between runs. The base image is pinned by digest. QEMU mode is not part of
the image yet.
