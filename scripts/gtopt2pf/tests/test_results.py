# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the operating-point reader (gtopt output directory)."""

from pathlib import Path

import pandas as pd
import pytest

from gtopt2pf.results import read_operating_point

CASES = Path(__file__).resolve().parents[3] / "cases"


def _stream(out: Path, stem: str, rows: list[tuple[int, int, int, int, float]]):
    path = out / f"{stem}.csv"
    path.parent.mkdir(parents=True, exist_ok=True)
    pd.DataFrame(rows, columns=["scenario", "stage", "block", "uid", "value"]).to_csv(
        path, index=False
    )


def test_ieee14_solution():
    point = read_operating_point(CASES / "ieee_14b" / "output", 1, 1, 1)
    assert point.generation == {
        1: pytest.approx(222.55243),
        2: pytest.approx(18.947575),
    }
    assert point.load[1] == pytest.approx(22.5)
    assert len(point.load) == 11
    assert not point.line_flow
    assert "block 1" in point.label


def test_flow_and_fallback(tmp_path):
    out = tmp_path / "out"
    _stream(out, "Generator/generation_sol", [(1, 1, 2, 1, 50.0), (1, 1, 1, 1, 9.0)])
    _stream(out, "Line/flowp_sol", [(1, 1, 2, 1, 30.0), (1, 1, 2, 2, 5.0)])
    _stream(out, "Line/flown_sol", [(1, 1, 2, 1, 10.0), (1, 1, 2, 3, 4.0)])
    point = read_operating_point(out, 1, 1, 2)
    assert point.generation == {1: 50.0}
    assert not point.load
    assert point.line_flow == {1: 20.0, 2: 5.0, 3: -4.0}
    _stream(out, "Line/flow_sol", [(1, 1, 2, 1, -7.0)])
    assert read_operating_point(out, 1, 1, 2).line_flow == {1: -7.0}


def test_errors(tmp_path):
    with pytest.raises(FileNotFoundError):
        read_operating_point(tmp_path / "missing", 1, 1, 1)
    _stream(tmp_path, "Generator/generation_sol", [(1, 1, 1, 1, 5.0)])
    with pytest.raises(ValueError, match="no Generator/generation_sol rows"):
        read_operating_point(tmp_path, 1, 1, 9)
