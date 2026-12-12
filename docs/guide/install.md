# Install

The Python package provides the `sfemu` command. From a clone of the
repository:

```sh
pip install -e .
sfemu --version
```

Python 3.11 or newer is required. The C core, the module executable, the
native controller and the QEMU library build on Linux only. On Windows and
macOS use the [development container](../development.md), which carries
the whole toolchain, so every host builds the same way.

What a run needs depends on the [mode](modes.md):

- **Native:** the `sfemu-native-wall` and `sfemu-module` executables
  (`SFEMU_NATIVE_WALL`, `SFEMU_MODULE`), built from the pinned firmware source.
- **QEMU:** the pinned QEMU library and launcher, a controller flash image and
  the module executable. The [QEMU guide](../../qemu/README.md) lists each
  variable and the build commands.

Both modes need a build identity file that records which emulator and firmware
sources were used; `tools/build_info.py` writes it. The firmware itself is
fetched at the commit named in `firmware.json`; it is never part of this
repository.

A [container image](../container.md) packages the tool and toolchain and builds the
firmware at run time.
