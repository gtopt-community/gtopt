# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Schedules, input tables and loss modes resolved as gtopt does."""

from __future__ import annotations

from pathlib import Path

import numpy as np
import pandas as pd
import pytest

from gtopt_check_output import _checks
from gtopt_check_output._resolve import (
    CaseFields,
    fields_of,
    is_schedule,
    line_loss_mode,
    number,
)

_SIM = {
    "scenario_array": [{"uid": 1}, {"uid": 7}],
    "stage_array": [
        {"uid": 1, "first_block": 0, "count_block": 2},
        {"uid": 2, "first_block": 2, "count_block": 1},
    ],
    "block_array": [{"uid": 1}, {"uid": 2}, {"uid": 3}],
}


def _rows(*cells: tuple[int, int, int, int]) -> pd.DataFrame:
    return pd.DataFrame(cells, columns=["scenario", "stage", "block", "uid"])


def _plan(**options) -> dict:
    return {"options": options, "simulation": _SIM, "system": {}}


ROWS = _rows((1, 1, 1, 5), (1, 1, 2, 5), (7, 2, 3, 5))


@pytest.mark.parametrize(
    ("value", "expected"),
    [
        (4, [4, 4, 4]),
        ([10, 20], [10, 10, 20]),
        ([[1, 2], [3]], [1, 2, 3]),
        ([[[1, 2], [3]], [[4, 5], [6]]], [1, 2, 6]),
        (None, [np.nan] * 3),
        ([], [np.nan] * 3),
        ([10], [10, 10, np.nan]),
        (True, [np.nan] * 3),
    ],
)
def test_inline_forms(value, expected) -> None:
    got = CaseFields(_plan()).at("Line", {5: value}, ROWS)
    np.testing.assert_array_equal(got, expected)


@pytest.mark.parametrize("suffix", ["parquet", "csv"])
def test_table_forms(tmp_path: Path, suffix: str) -> None:
    (tmp_path / "in/Generator").mkdir(parents=True)
    (tmp_path / "in/Fuel").mkdir()

    def write(name: str, frame: pd.DataFrame) -> None:
        path = tmp_path / "in" / f"{name}.{suffix}"
        if suffix == "csv":
            frame.to_csv(path, index=False)
        else:
            frame.to_parquet(path, index=False)

    write("Generator/gcost", pd.DataFrame({"stage": [1, 2], "uid:5": [30.0, 40.0]}))
    write(
        "Fuel/price",
        pd.DataFrame({"block": [1, 1], "uid": [6, 6], "value": [1.0, 2.0]}),
    )
    fields = CaseFields(_plan(input_directory="in", input_format=suffix), [tmp_path])
    rows = pd.concat([ROWS, _rows((1, 1, 1, 6), (1, 1, 2, 6), (1, 1, 1, 8))])
    got = fields.at("Generator", {5: "gcost", 6: "Fuel@price", 8: "nowhere"}, rows)
    np.testing.assert_array_equal(got, [30, 30, 40, 2.0, np.nan, np.nan])
    assert fields.missing == {"Generator/nowhere"}
    assert fields.largest("Generator", 5, "gcost") == 40.0
    assert fields.largest("Generator", 5, "nowhere") is None


def test_unreadable_table_is_missing(tmp_path: Path) -> None:
    (tmp_path / "Line").mkdir()
    (tmp_path / "Line/tmax.parquet").write_bytes(b"not parquet")
    fields = CaseFields(_plan(input_directory=str(tmp_path)), [])
    assert np.isnan(fields.at("Line", {5: "tmax"}, ROWS)).all()
    assert fields.missing == {"Line/tmax"}


def test_largest_and_numbers() -> None:
    fields = CaseFields(_plan())
    assert fields.largest("Reservoir", 1, 5) == 5.0
    assert fields.largest("Reservoir", 1, [[1, 9], [3]]) == 9.0
    assert fields.largest("Reservoir", 1, None) is None
    assert number(True) is None and number("x") is None and number(2) == 2.0
    assert is_schedule([1]) and is_schedule("f") and not is_schedule(1)


def test_without_time_arrays_uids_count_from_one() -> None:
    fields = CaseFields({})
    got = fields.at("Line", {5: [[7, 8]]}, _rows((1, 1, 2, 5)))
    assert got.tolist() == [8.0]


def test_missing_tables_are_reported(tmp_path: Path) -> None:
    plan = _plan()
    assert not _checks.check_inputs(plan, tmp_path)
    fields = fields_of(plan, tmp_path)
    assert fields.roots[0] == tmp_path
    fields.missing.add("Line/tmax")
    _checks_store = _checks.StreamStore(tmp_path, _checks.open_dataset_direct)
    _checks_store.fields = fields
    ctx = _checks._sealed.SealedContext(store=_checks_store)  # noqa: SLF001
    with _checks._sealed.using(ctx):  # noqa: SLF001
        found = _checks.check_inputs(plan, tmp_path)
    assert [f.severity for f in found] == ["INFO"]
    assert "Line/tmax" in found[0].message


@pytest.mark.parametrize(
    ("line", "mopts", "expected"),
    [
        ({}, {}, "adaptive"),
        ({}, {"line_losses_mode": "linear"}, "linear"),
        ({}, {"use_line_losses": False, "line_losses_mode": "linear"}, "none"),
        ({"line_losses_mode": "linear"}, {"use_line_losses": False}, "linear"),
        (
            {"line_losses_mode": "linear"},
            {"use_line_losses": False, "line_losses_override": True},
            "none",
        ),
        (
            {"use_line_losses": False},
            {"line_losses_mode": "piecewise", "line_losses_override": True},
            "piecewise",
        ),
        # nothing global to force
        ({"line_losses_mode": "linear"}, {"line_losses_override": True}, "linear"),
        ({"line_losses_mode": "linear"}, {"lossless": True}, "none"),
        ({"use_line_losses": False, "line_losses_mode": "linear"}, {}, "none"),
        ({"use_line_losses": True}, {"use_line_losses": False}, "adaptive"),
        ({"use_line_losses": True}, {"line_losses_mode": "linear"}, "linear"),
    ],
)
def test_loss_mode_precedence(line, mopts, expected) -> None:
    assert line_loss_mode(line, mopts) == expected
