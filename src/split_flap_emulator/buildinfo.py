"""Build identity: the schema, digests and validation shared by every build.

A build's identity answers "exactly what is this?" without trust in the
surrounding process: the emulator build, the firmware source it was built
against (see the P1.3 fetch script), the build inputs, and content digests of
the source trees involved. The JSON file and the generated C header carry the
same data, so a native binary (which embeds the header) and a run report can
be compared for identity.

The identity is content-based on purpose: no timestamps, so identical inputs
produce byte-identical artifacts and tests can assert equality.
"""

from __future__ import annotations

import hashlib
import json
from importlib import metadata
from pathlib import Path

PACKAGE = "split_flap_emulator"
FALLBACK_VERSION = "0.0.0"

SCHEMA_VERSION = 1

#: Path of the build identity file, as later phases write and read it.
DEFAULT_BUILD_INFO_PATH = Path("build") / "build-info.json"

#: Values the fetch script reports for how the firmware source was resolved.
FIRMWARE_SOURCES = ("fresh", "cache", "local")

_EMULATOR_NAME = PACKAGE
_HEX_DIGITS = set("0123456789abcdef")


class BuildInfoError(Exception):
    """The identity file is unusable or its data fails validation."""


class DerivationError(BuildInfoError):
    """A fresh identity could not be derived from the environment.

    Distinct from ``BuildInfoError`` so tools can tell an unusable artifact
    (exit 2) from an environment that cannot reproduce identity (exit 3).
    """


def version() -> str:
    """Return the installed emulator version, with a fallback for archives."""
    try:
        return metadata.version(PACKAGE)
    except metadata.PackageNotFoundError:  # pragma: no cover - uninstalled use
        return FALLBACK_VERSION


def digest_tree(root: Path) -> str:
    """Content digest over every regular file below ``root``.

    Deterministic and independent of operating system specifics: records are
    visited in plain string order of their posix-style relative path (not the
    order of ``Path`` objects, which is case-insensitive on Windows), and each
    record feeds the relative path, a NUL separator, the decimal byte length of
    the content, a second NUL, and the file bytes. The length makes every
    record self-delimiting: without it a file whose bytes happen to spell out
    a sibling's name and content would digest like the two-file tree it
    imitates. An empty or missing directory digests like the empty input, so
    an empty source tree has a stable digest too.
    """
    digest = hashlib.sha256()
    records: list[tuple[str, bytes]] = []
    if root.exists():
        for entry in sorted(root.rglob("*")):
            if entry.is_file():
                relative = entry.relative_to(root).as_posix()
                records.append((relative, entry.read_bytes()))
    records.sort(key=lambda record: record[0])
    for relative, content in records:
        digest.update(relative.encode("utf-8"))
        digest.update(b"\0")
        digest.update(str(len(content)).encode("ascii"))
        digest.update(b"\0")
        digest.update(content)
    return digest.hexdigest()


def _is_full_sha256(value: object) -> bool:
    return isinstance(value, str) and len(value) == 64 and set(value) <= _HEX_DIGITS


def _is_full_git_sha(value: object) -> bool:
    return isinstance(value, str) and len(value) == 40 and set(value) <= _HEX_DIGITS


def _source_origin(source: object) -> str:
    """Collapse fresh and cached fetches: both are "the pinned commit, fetched"."""
    return "local" if source == "local" else "fetched"


def load(path: Path) -> dict:
    """Read and structurally validate a build identity file."""
    try:
        info = json.loads(path.read_text(encoding="utf-8"))
    except FileNotFoundError as exc:
        raise BuildInfoError(f"build identity file not found: {path}") from exc
    except UnicodeDecodeError as exc:
        raise BuildInfoError(f"build identity file is not valid UTF-8 text: {exc}") from exc
    except json.JSONDecodeError as exc:
        raise BuildInfoError(f"build identity file is not valid JSON: {exc}") from exc
    validate_structure(info)
    return info


def validate_firmware(firmware: object) -> None:
    """Check one firmware record (as the fetch script prints it) for validity."""
    if not isinstance(firmware, dict):
        raise BuildInfoError("identity has no 'firmware' object")
    if firmware.get("source") not in FIRMWARE_SOURCES:
        raise BuildInfoError(
            f"identity has no usable 'firmware.source' (one of {', '.join(FIRMWARE_SOURCES)})"
        )
    for key in ("repository", "ref"):
        value = firmware.get(key)
        if not isinstance(value, str) or not value:
            # A local source whose checkout has no origin reports no
            # repository: unknown provenance is allowed and travels as null.
            if key == "repository" and value is None and firmware.get("source") == "local":
                continue
            raise BuildInfoError(f"identity has no usable 'firmware.{key}'")
    if not _is_full_git_sha(firmware.get("commit")):
        raise BuildInfoError("identity has no usable 'firmware.commit' (40-hex)")
    if not isinstance(firmware.get("dirty"), bool):
        raise BuildInfoError("identity has no usable 'firmware.dirty'")


def validate_structure(info: dict) -> None:
    """Check that required fields exist and hold plausible values.

    Structural only: no environment is contacted, so validation works on a
    build artifact alone. ``validate_against`` adds the comparison to a
    freshly derived identity.
    """
    if not isinstance(info, dict):
        raise BuildInfoError("build identity is not a JSON object")
    if info.get("schema") != SCHEMA_VERSION:
        raise BuildInfoError(
            f"unsupported build identity schema {info.get('schema')!r}; this "
            f"build tooling implements schema {SCHEMA_VERSION}"
        )

    emulator = info.get("emulator")
    if not isinstance(emulator, dict) or not isinstance(emulator.get("version"), str):
        raise BuildInfoError("identity has no usable 'emulator.version'")
    if not isinstance(emulator.get("name"), str) or not emulator["name"]:
        raise BuildInfoError("identity has no usable 'emulator.name'")

    validate_firmware(info.get("firmware"))

    build = info.get("build")
    if not isinstance(build, dict):
        raise BuildInfoError("identity has no 'build' object")
    if not isinstance(build.get("defines"), dict):
        raise BuildInfoError("identity has no usable 'build.defines'")
    if not isinstance(build.get("compiler"), str) or not build["compiler"]:
        raise BuildInfoError("identity has no usable 'build.compiler'")

    digests = info.get("digests")
    if not isinstance(digests, dict):
        raise BuildInfoError("identity has no 'digests' object")
    for key in ("shims", "core"):
        if not _is_full_sha256(digests.get(key)):
            raise BuildInfoError(f"identity has no usable 'digests.{key}' (64-hex)")


def diff(actual: dict, recorded: dict) -> list[str]:
    """Compare two structurally valid identities; return human-readable deltas.

    The emulator version is compared exactly (a mismatch usually means the
    identity was made by a different build of the package); firmware fields
    and digests carry every difference. ``firmware.source`` is compared only
    as "local checkout" against "fetched at the pin": a fresh fetch and a warm
    cache resolve the same commit, so which of the two ran is not identity.

    ``build.defines`` and ``build.compiler`` come from the build invocation,
    not the environment, so the derived side can only supply them when the
    caller passes them in. They are compared when ``actual`` carries them and
    skipped otherwise.
    """
    differences: list[str] = []

    for key in ("name", "version"):
        actual_value = actual.get("emulator", {}).get(key)
        recorded_value = recorded.get("emulator", {}).get(key)
        if actual_value != recorded_value:
            differences.append(
                f"emulator.{key}: recorded {recorded_value!r} != derived {actual_value!r}"
            )

    recorded_firmware = recorded.get("firmware", {})
    actual_firmware = actual.get("firmware", {})
    for key in ("repository", "ref", "commit", "dirty"):
        recorded_value = recorded_firmware.get(key)
        actual_value = actual_firmware.get(key)
        if recorded_value != actual_value:
            differences.append(
                f"firmware.{key}: recorded {recorded_value!r} != derived {actual_value!r}"
            )

    recorded_origin = _source_origin(recorded_firmware.get("source"))
    actual_origin = _source_origin(actual_firmware.get("source"))
    if recorded_origin != actual_origin:
        differences.append(
            f"firmware.source: recorded {recorded_firmware.get('source')!r} "
            f"!= derived {actual_firmware.get('source')!r}"
        )

    actual_build = actual.get("build", {})
    recorded_build = recorded.get("build", {})
    for key in ("defines", "compiler"):
        if key not in actual_build:
            continue
        if recorded_build.get(key) != actual_build[key]:
            differences.append(
                f"build.{key}: recorded {recorded_build.get(key)!r} "
                f"!= derived {actual_build[key]!r}"
            )

    recorded_digests = recorded.get("digests", {})
    actual_digests = actual.get("digests", {})
    for key in ("shims", "core"):
        recorded_value = recorded_digests.get(key)
        actual_value = actual_digests.get(key)
        if recorded_value != actual_value:
            differences.append(
                f"digests.{key}: recorded {recorded_value!r} != derived {actual_value!r}"
            )

    return differences


def build_identity(
    *,
    fetch: dict,
    defines: dict[str, str],
    compiler: str,
    shims_root: Path,
    core_root: Path,
) -> dict:
    """Assemble the identity structure from its already-derived inputs.

    ``fetch`` is one JSON record as the P1.3 fetch script prints it. The
    defines dictionary is stored sorted by name so the output only depends on
    the set of definitions, not the command-line order.
    """
    info = {
        "schema": SCHEMA_VERSION,
        "emulator": {"name": _EMULATOR_NAME, "version": version()},
        "firmware": {
            "source": fetch.get("source"),
            "repository": fetch.get("repository"),
            "ref": fetch.get("ref"),
            "commit": fetch.get("commit"),
            "dirty": fetch.get("dirty"),
        },
        "build": {
            "defines": dict(sorted(defines.items())),
            "compiler": compiler,
        },
        "digests": {
            "algorithm": "sha256",
            "shims": digest_tree(shims_root),
            "core": digest_tree(core_root),
        },
    }
    # A bad fetch record fails here, not later at whoever loads the artifact.
    validate_structure(info)
    return info


def _c_string(value: object) -> str:
    """Render ``value`` as a C string literal.

    The header contract is printable ASCII only. Within that range JSON string
    escaping only ever escapes the double quote and the backslash, which is
    valid C, so the embedded text equals the recorded text. Anything else
    would need escapes C does not share with JSON, so it is rejected rather
    than silently diverging from build-info.json.
    """
    text = str(value)
    if not all(" " <= char <= "~" for char in text):
        raise BuildInfoError(
            f"value {text!r} cannot be embedded in the C header: only printable ASCII is allowed"
        )
    return json.dumps(text)


def to_c_header(info: dict) -> str:
    """Render the identity as a C header for native builds to embed.

    String fields must be printable ASCII (see ``_c_string``). A firmware
    repository that is unknown (a local checkout with no origin) embeds as an
    empty string with ``SFEMU_FIRMWARE_REPOSITORY_KNOWN`` set to 0, so native
    code can tell unknown provenance from a repository with any given name.
    """
    firmware = info["firmware"]
    build = info["build"]
    defines = build["defines"]
    digest_name = info.get("digests", {}).get("algorithm", "sha256")

    lines = [
        "/* Generated by the split-flap-emulator build identity tooling.",
        " * Embeds this build's identity into a native binary. Do not edit.",
        " */",
        "#pragma once",
        f"#define SFEMU_BUILD_SCHEMA_VERSION {info['schema']}",
        f"#define SFEMU_EMULATOR_NAME {_c_string(info['emulator']['name'])}",
        f"#define SFEMU_EMULATOR_VERSION {_c_string(info['emulator']['version'])}",
        f"#define SFEMU_FIRMWARE_SOURCE {_c_string(firmware['source'])}",
        f"#define SFEMU_FIRMWARE_REPOSITORY {_c_string(firmware.get('repository') or '')}",
        f"#define SFEMU_FIRMWARE_REPOSITORY_KNOWN {'1' if firmware.get('repository') else '0'}",
        f"#define SFEMU_FIRMWARE_REF {_c_string(firmware['ref'])}",
        f"#define SFEMU_FIRMWARE_COMMIT {_c_string(firmware['commit'])}",
        f"#define SFEMU_FIRMWARE_DIRTY {'1' if firmware.get('dirty') else '0'}",
        "#define SFEMU_BUILD_DEFINES "
        + _c_string(",".join(f"{key}={value}" for key, value in defines.items())),
        f"#define SFEMU_BUILD_COMPILER {_c_string(build['compiler'])}",
        f"#define SFEMU_DIGEST_ALGORITHM {_c_string(digest_name)}",
        f"#define SFEMU_DIGEST_SHIMS {_c_string(str(info['digests']['shims']))}",
        f"#define SFEMU_DIGEST_CORE {_c_string(str(info['digests']['core']))}",
    ]
    return "\n".join(lines) + "\n"


def canonical_defines(pairs: list[str]) -> dict[str, str]:
    """Parse ``NAME=VALUE`` strings into the sorted definitions mapping."""
    defines: dict[str, str] = {}
    for pair in pairs:
        name, separator, value = pair.partition("=")
        if not separator or not name:
            raise BuildInfoError(f"build define must be NAME=VALUE, got {pair!r}")
        defines[name] = value
    return dict(sorted(defines.items()))
