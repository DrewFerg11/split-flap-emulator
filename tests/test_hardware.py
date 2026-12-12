import json
from pathlib import Path

import pytest

from split_flap_emulator.hardware import HardwareError, load

ROOT = Path(__file__).resolve().parents[1]


def test_three_module_sample_matches_core_configuration():
    wall = load(ROOT / "hardware" / "three-modules.yaml")
    expected = json.loads((ROOT / "qemu" / "tests" / "hardware-3.json").read_text())
    for module in expected["modules"]:
        module["size"] = "33mm"
    assert wall.core == expected
    assert wall.seed == 1


def test_table_rows_expand_in_hardware_order():
    wall = load(ROOT / "hardware" / "table-21x3.yaml").core
    assert wall["rows"] == 21
    assert [m["row"] for m in wall["modules"]] == [i for i in range(21) for _ in range(3)]


def test_mixed_sizes_preserve_overrides():
    modules = load(ROOT / "hardware" / "mixed-sizes.yaml").core["modules"]
    assert [m["size"] for m in modules] == ["33mm", "200mm", "200mm"]
    assert modules[1]["direction"] == -1


@pytest.mark.parametrize(
    ("body", "error"),
    [
        ("- modules: []", "rows[1].modules"),
        ("- repeat: 257\n  modules: [{}]", "rows[1].repeat"),
        ("- repeat: 256\n  modules: [{repeat: 17}]", "exceeds 4096 modules"),
        ("- modules: [{direction: true}]", "rows[1].modules[1].direction"),
        ("- modules: [{backlash_degrees: .nan}]", "rows[1].modules[1].backlash_degrees"),
        ("- modules: [{uid: aabbccddeeffaabbccddeeff, repeat: 2}]", "identify exactly one module"),
        ("- modules: [{flaps: 1, flaps: 2}]", "duplicate key 'flaps'"),
        ("- modules: [{faults: []}]", "unknown field 'faults'"),
    ],
)
def test_invalid_hardware_names_file_and_field(tmp_path, body, error):
    path = tmp_path / "invalid.yaml"
    path.write_text(
        "schema: 1\ndefaults: {counts_per_revolution: 10856, backlash_degrees: 0, "
        f"hall_offset_degrees: 0}}\nrows:\n{body}\n",
        encoding="utf-8",
    )
    with pytest.raises(HardwareError) as raised:
        load(path)
    assert str(path) in str(raised.value)
    assert error in str(raised.value)
