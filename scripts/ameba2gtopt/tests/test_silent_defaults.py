# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Empty / unparseable cells never change the model silently.

An empty boolean cell is the column's default (``connected`` true,
``ess_intrastage_balance`` true), an unparseable one warns; a thermal
unit with an unknown fuel or an empty fuel price, a candidate that cannot
be built in the selected years and a battery with zero availability all
warn instead of being priced at 0 / dropped / dividing by zero.
"""

from __future__ import annotations

import shutil
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pytest

from ameba2gtopt.convert import ConvertOptions, ConvertResult, _flag, _num, convert
from ameba2gtopt.reader import read_package

from .conftest import PREFIX


def _copy(package_dir: Path, tmp_path: Path) -> Path:
    dst = tmp_path / "Input"
    shutil.copytree(package_dir, dst)
    return dst


def _cell(root: Path, cls: str, name: str, column: str, value: object) -> None:
    """Set one cell (row *name*) of the *cls* table, others untouched."""
    path = root / f"{PREFIX}_{cls}.csv"
    frame = pd.read_csv(path, keep_default_na=False, dtype=str)
    frame.loc[frame["name"] == name, column] = value
    assert (frame["name"] == name).any(), name
    frame.to_csv(path, index=False)


def _run(root: Path, **kw: Any) -> ConvertResult:
    kw.setdefault("years", None)
    kw.setdefault("months", [1])
    kw.setdefault("hours_per_block", 24)
    return convert(read_package(root), ConvertOptions(name="tiny", **kw))


def _names(result: ConvertResult, array: str) -> dict[str, dict[str, Any]]:
    return {e["name"]: e for e in result.planning["system"].get(array, [])}


@pytest.mark.parametrize(
    ("value", "default", "expected"),
    [
        (np.nan, True, True),
        (float("nan"), False, False),
        (None, True, True),
        ("", True, True),
        ("  ", False, False),
        ("nan", True, True),
        (pd.NA if hasattr(pd, "NA") else None, True, True),
        ("False", True, False),
        ("0", True, False),
        (0.0, True, False),
        ("TRUE", False, True),
        (1, False, True),
        (np.bool_(True), False, True),
    ],
)
def test_flag_values(value: object, default: bool, expected: bool) -> None:
    assert _flag(value, default) is expected


def test_flag_unparseable_warns_and_uses_default() -> None:
    seen: list[str] = []
    assert _flag("maybe", True, what="connected", warn=seen.append) is True
    assert seen == ["unparseable connected value 'maybe': using the default True"]


def test_empty_connected_keeps_the_element(package_dir: Path, tmp_path: Path) -> None:
    root = _copy(package_dir, tmp_path)
    _cell(root, "ThermalGenerator", "Coal�1", "connected", "")
    _cell(root, "ESS", "ESS_4h", "connected", "")
    res = _run(root)
    assert "Coal1" in _names(res, "generator_array")
    assert "ESS_4h" in _names(res, "battery_array")


def test_unparseable_connected_warns(
    package_dir: Path, tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    root = _copy(package_dir, tmp_path)
    _cell(root, "ThermalGenerator", "Coal�1", "connected", "perhaps")
    with caplog.at_level("WARNING", logger="ameba2gtopt"):
        res = _run(root)
    assert "Coal1" in _names(res, "generator_array")
    assert any("unparseable connected value 'perhaps'" in w for w in res.warnings)


def test_empty_intrastage_balance_keeps_daily_cycle(
    package_dir: Path, tmp_path: Path
) -> None:
    root = _copy(package_dir, tmp_path)
    _cell(root, "ESS", "ESS_4h", "ess_intrastage_balance", "")
    bat = _names(_run(root), "battery_array")["ESS_4h"]
    assert bat["daily_cycle"] is True


def test_unknown_fuel_warns(package_dir: Path, tmp_path: Path) -> None:
    root = _copy(package_dir, tmp_path)
    _cell(root, "ThermalGenerator", "Odd", "fuel_name", "Comb_Missing")
    res = _run(root)
    assert any(
        "Odd: fuel_name 'Comb_Missing' is not in the Fuel table" in w
        for w in res.warnings
    )


def test_empty_fuel_price_warns(package_dir: Path, tmp_path: Path) -> None:
    root = _copy(package_dir, tmp_path)
    _cell(root, "Fuel", "Comb_X", "fuel_price", "")
    res = _run(root)
    assert any("Odd: fuel 'Comb_X' has no fuel_price" in w for w in res.warnings), (
        res.warnings
    )


def test_priced_fuels_do_not_warn(package_dir: Path) -> None:
    res = _run(package_dir)
    assert not any("fuel" in w for w in res.warnings), res.warnings


def test_unbuildable_candidate_warns(package_dir: Path) -> None:
    """TooLate (first build 2030) cannot be built in 2020-2025."""
    res = _run(package_dir)
    assert "TooLate" not in _names(res, "generator_array")
    assert any(
        "candidate TooLate cannot be built in the selected years" in w
        for w in res.warnings
    )


@pytest.mark.parametrize("name", ["ESS_4h", "ESS_old"])
def test_zero_availability_battery_dropped_with_warning(
    package_dir: Path, tmp_path: Path, name: str
) -> None:
    root = _copy(package_dir, tmp_path)
    _cell(root, "ESS", name, "unavailability", "1")
    res = _run(root)  # used to raise ZeroDivisionError for the candidate
    assert name not in _names(res, "battery_array")
    assert any(f"{name}: availability" in w for w in res.warnings)


@pytest.mark.parametrize(
    ("value", "expected"),
    [
        ("", 7.0),
        (np.nan, 7.0),
        (None, 7.0),
        ("abc", 7.0),
        ("2.5", 2.5),
        (0, 0.0),
        ("0", 0.0),
    ],
)
def test_num_empty_cells_take_the_default(value: object, expected: float) -> None:
    """An empty numeric cell is the column default, a real 0 stays 0."""
    assert _num(value, 7.0) == expected


def test_empty_numeric_cell_uses_default(package_dir: Path, tmp_path: Path) -> None:
    """Empty efficiency -> 1.0 (the default), not 0 (a dead battery)."""
    root = _copy(package_dir, tmp_path)
    _cell(root, "ESS", "ESS_old", "ess_effc", "")
    bat = _names(_run(root), "battery_array")["ESS_old"]
    assert bat["input_efficiency"] == 1.0
