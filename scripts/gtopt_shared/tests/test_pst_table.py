# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of :mod:`gtopt_shared.pst_table` (``--controllable-pst`` / ``--pst``)."""

import argparse
import logging
from pathlib import Path

import pytest

from gtopt_shared.pst_table import (
    BUILTIN_PST_TABLE,
    PstRange,
    apply_pst_to_lines,
    build_pst_table,
    load_pst_table,
    parse_pst_spec,
    pst_spec_type,
)

CNAVIA = "CNavia220->CNavia220_Aux_D"


def test_builtin_cerro_navia() -> None:
    """The bundled table: Cerro Navia PST, +/-18.5 deg (Infotecnica 92392)."""
    assert load_pst_table(BUILTIN_PST_TABLE)[CNAVIA] == PstRange(-18.5, 18.5)


@pytest.mark.parametrize(
    ("spec", "name", "rng"),
    [
        ("L1:-5:5", "L1", PstRange(-5.0, 5.0)),
        ("L1: -2.5 : 3", "L1", PstRange(-2.5, 3.0)),
        ("A:B:-1:1", "A:B", PstRange(-1.0, 1.0)),  # name with ':'
        (f"{CNAVIA}:0:0", CNAVIA, PstRange(0.0, 0.0)),
    ],
)
def test_parse_pst_spec(spec: str, name: str, rng: PstRange) -> None:
    assert parse_pst_spec(spec) == (name, rng)


@pytest.mark.parametrize(
    ("spec", "match"),
    [
        ("L1:5", "NAME:MIN_DEG:MAX_DEG"),
        (":1:2", "NAME:MIN_DEG:MAX_DEG"),
        ("L1:x:2", "L1"),
        ("L1:3:-3", "min_deg <="),
        ("L1:nan:1", "finite"),
        ("L1:-inf:1", "finite"),
    ],
)
def test_parse_pst_spec_errors(spec: str, match: str) -> None:
    with pytest.raises(ValueError, match=match):
        parse_pst_spec(spec)
    with pytest.raises(argparse.ArgumentTypeError):
        pst_spec_type(spec)


def test_pst_spec_type_returns_text() -> None:
    assert pst_spec_type("L1:-1:1") == "L1:-1:1"


def test_build_pst_table(tmp_path: Path) -> None:
    assert not build_pst_table(None, None)
    assert not build_pst_table("off", [])
    assert build_pst_table("off", ["L1:-1:2"]) == {"L1": PstRange(-1.0, 2.0)}
    builtin = build_pst_table("on", None)
    assert builtin[CNAVIA] == PstRange(-18.5, 18.5)
    csv_path = tmp_path / "pst.csv"
    csv_path.write_text(
        "name,phase_shift_min_deg,phase_shift_max_deg,reactance\nL1,-3,3,5.4\n",
        encoding="utf-8",
    )
    # --pst replaces the range of a table row and keeps its reactance.
    table = build_pst_table(str(csv_path), ["L1:-1:1", "L2:0:4"])
    assert table == {"L1": PstRange(-1.0, 1.0, 5.4), "L2": PstRange(0.0, 4.0)}


def test_apply_pst_to_lines(caplog: pytest.LogCaptureFixture) -> None:
    lines = [
        {"name": "L1", "reactance": 0.1, "phase_shift_deg": 3.0},
        {"name": "DC", "bus_a": 1, "bus_b": 2},
        {"name": "L3", "reactance": 0.2},
    ]
    table = {
        "L1": PstRange(-5.0, 5.0),
        "DC": PstRange(-1.0, 1.0),
        "L3": PstRange(-2.0, 2.0, 0.05),
        "Missing": PstRange(-1.0, 1.0),
    }
    with caplog.at_level(logging.INFO):
        applied = apply_pst_to_lines(lines, table)
    assert applied == ["L1", "L3"]
    assert lines[0] == {
        "name": "L1",
        "reactance": 0.1,
        "type": "transformer",
        "phase_shift_mode": "controllable",
        "phase_shift_min_deg": -5.0,
        "phase_shift_max_deg": 5.0,
    }
    assert "phase_shift_mode" not in lines[1]
    assert lines[2]["reactance"] == 0.05
    assert "no reactance" in caplog.text
    assert "Missing" in caplog.text


def test_apply_pst_empty_table_is_noop() -> None:
    lines = [{"name": "L1", "reactance": 0.1}]
    assert not apply_pst_to_lines(lines, {})
    assert lines == [{"name": "L1", "reactance": 0.1}]
