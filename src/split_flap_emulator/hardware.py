"""Validate hardware YAML and lower its ordered rows into the core JSON schema."""

from __future__ import annotations

import re
from dataclasses import dataclass
from pathlib import Path

import yaml

from split_flap_emulator.yamlio import UniqueKeyLoader

MAX_ROWS = 256
MAX_MODULES = 4096
MECHANICS = {"counts_per_revolution", "hall_offset_degrees", "backlash_degrees"}
MODULE_FIELDS = MECHANICS | {"size", "flaps", "direction"}


class HardwareError(ValueError):
    """A hardware document is invalid or asks for an unsupported feature."""


@dataclass(frozen=True)
class Wall:
    core: dict
    seed: int


def _mapping(value, path: str, fields: set[str]) -> dict:
    if not isinstance(value, dict):
        raise HardwareError(f"{path}: expected a mapping")
    if extra := value.keys() - fields:
        raise HardwareError(f"{path}: unknown field {min(extra)!r}")
    return value


def _count(value, path: str, low: int, high: int) -> int:
    if type(value) is not int or not low <= value <= high:
        raise HardwareError(f"{path}: expected an integer in [{low}, {high}]")
    return value


def _list(value, path: str) -> list:
    if not isinstance(value, list) or not value:
        raise HardwareError(f"{path}: expected a nonempty list")
    return value


def _fields(data: dict, path: str) -> None:
    for key in sorted(MECHANICS & data.keys()):
        value = data[key]
        if type(value) not in (int, float) or not -float("inf") < value < float("inf"):
            raise HardwareError(f"{path}.{key}: expected a finite number")
        if key == "counts_per_revolution" and not 1 <= value <= 2**31 - 1:
            raise HardwareError(f"{path}.{key}: expected 1 to {2**31 - 1}")
        if key == "backlash_degrees" and value < 0:
            raise HardwareError(f"{path}.{key}: expected a nonnegative number")
    if "size" in data and data["size"] not in ("33mm", "200mm"):
        raise HardwareError(f"{path}.size: expected 33mm or 200mm")
    if "flaps" in data:
        _count(data["flaps"], f"{path}.flaps", 1, 1024)
    if "direction" in data and (
        type(data["direction"]) is not int or data["direction"] not in (-1, 1)
    ):
        raise HardwareError(f"{path}.direction: expected -1 or 1")


def _resolve(document) -> Wall:
    root = _mapping(document, "hardware", {"schema", "seed", "defaults", "rows"})
    _count(root.get("schema"), "schema", 1, 1)
    seed = _count(root.get("seed", 1), "seed", 0, 2**32 - 1)
    defaults = _mapping(root.get("defaults", {}), "defaults", MODULE_FIELDS)
    _fields(defaults, "defaults")
    modules: list[dict] = []
    row_count = 0
    uids: set[str] = set()
    for i, raw_row in enumerate(_list(root.get("rows"), "rows"), 1):
        path = f"rows[{i}]"
        row = _mapping(raw_row, path, {"modules", "repeat"})
        row_repeat = _count(row.get("repeat", 1), f"{path}.repeat", 1, MAX_ROWS - row_count)
        entries: list[dict] = []
        for j, raw_module in enumerate(_list(row.get("modules"), f"{path}.modules"), 1):
            module_path = f"{path}.modules[{j}]"
            module = _mapping(raw_module, module_path, MODULE_FIELDS | {"uid", "repeat"})
            repeat = _count(module.get("repeat", 1), f"{module_path}.repeat", 1, MAX_MODULES)
            resolved = defaults | {key: value for key, value in module.items() if key != "repeat"}
            if missing := MECHANICS - resolved.keys():
                raise HardwareError(f"{module_path}.{min(missing)}: required")
            _fields(module, module_path)
            if "uid" in resolved:
                uid = resolved["uid"]
                if not isinstance(uid, str) or re.fullmatch(r"[0-9a-fA-F]{24}", uid) is None:
                    raise HardwareError(f"{module_path}.uid: expected 24 hexadecimal characters")
                uid = uid.lower()
                if uid in uids or repeat > 1 or row_repeat > 1:
                    raise HardwareError(f"{module_path}.uid: must identify exactly one module")
                uids.add(uid)
                resolved["uid"] = uid
            if len(modules) + row_repeat * (len(entries) + repeat) > MAX_MODULES:
                raise HardwareError(f"{module_path}: wall exceeds {MAX_MODULES} modules")
            entries.extend([resolved] * repeat)
        for index in range(row_count, row_count + row_repeat):
            modules.extend(entry | {"row": index} for entry in entries)
        row_count += row_repeat
    return Wall({"schema": 1, "rows": row_count, "modules": modules}, seed)


def load(path: Path) -> Wall:
    """Load YAML and include the file and field path in validation errors."""
    try:
        return _resolve(yaml.load(path.read_text(encoding="utf-8"), Loader=UniqueKeyLoader))
    except (OSError, UnicodeError, yaml.YAMLError, HardwareError) as exc:
        raise HardwareError(f"{path}: {exc}") from exc
