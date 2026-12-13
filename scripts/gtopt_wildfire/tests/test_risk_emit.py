# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Span / line risk, GeoJSON and the LineCommitment schedule."""

import csv
import json
import math
from datetime import date
from pathlib import Path

import pandas as pd
import pytest

from dlr2gtopt._emit import uniform_blocks
from gtopt_wildfire import _emit as em
from gtopt_wildfire import _risk as rk
from gtopt_wildfire._danger import DangerCell
from gtopt_wildfire._route import SpanGeom
from gtopt_wildfire._structural import SpanClass

DAYS = [date(2026, 12, 4), date(2026, 12, 5)]
S1 = SpanGeom("A", 1, -33.0, -71.0, -33.0, -71.01)  # ~0.93 km
S2 = SpanGeom("A", 2, -33.0, -71.01, -33.0, -71.02)
S3 = SpanGeom("B", 1, -34.0, -71.0, -34.0, -71.01)


def _cell(g: float) -> DangerCell:
    return DangerCell("gwis", "fwi", 30.0, "very_high", g)


def _risks() -> list[rk.SpanRisk]:
    classes = {
        ("A", 1): SpanClass("A", 1, S1.length_m, 4, 8.0, 0.0),
        ("A", 2): SpanClass("A", 2, S2.length_m, 1, 1.0, 0.0),
        ("B", 1): SpanClass("B", 1, S3.length_m, 3, 4.0, 0.0),
    }
    danger = {
        ("A", 1): [_cell(1.0), _cell(2.0)],
        ("A", 2): [_cell(1.0), None],
        ("B", 1): [None, None],
    }
    return rk.span_risks([S1, S2, S3], classes, danger)


def test_span_and_line_risk() -> None:
    r = _risks()
    km = S1.length_m / 1000.0
    assert r[0].risk == pytest.approx([8.0 * km, 16.0 * km])
    assert math.isnan(r[1].risk[1])
    s = rk.line_risk(r, 2, "sum")
    assert s["A"][0] == pytest.approx(8.0 * km + 1.0 * S2.length_m / 1000.0)
    assert s["A"][1] == pytest.approx(16.0 * km)
    assert all(math.isnan(v) for v in s["B"])
    assert rk.line_risk(r, 2, "max")["A"][0] == pytest.approx(8.0 * km)
    mean = rk.line_risk(r, 2, "mean")["A"][0]
    assert mean == pytest.approx(s["A"][0] / 2)
    with pytest.raises(ValueError, match="line aggregation"):
        rk.line_risk(r, 2, "median")


def test_geojson() -> None:
    gj = rk.geojson(_risks(), DAYS, 1, {"x": 1})
    assert gj["metadata"] == {"map_date": "2026-12-05", "x": 1}
    p = gj["features"][0]["properties"]
    assert p["class"] == 4 and p["danger"] == "very_high" and p["risk"] > 0
    assert gj["features"][1]["properties"]["danger"] is None
    assert gj["features"][1]["properties"]["risk"] is None
    assert list(p["risk_by_date"]) == ["2026-12-04", "2026-12-05"]
    assert gj["features"][0]["geometry"]["coordinates"][0] == [-71.0, -33.0]
    assert rk.geojson([], [], 0)["metadata"]["map_date"] is None


def test_fill_missing(caplog: pytest.LogCaptureFixture) -> None:
    nan = math.nan
    assert em.fill_missing([1.0, 2.0], "error", "L") == [1.0, 2.0]
    assert em.fill_missing([nan, 2.0, nan, 3.0, nan], "hold", "L") == [
        2.0,
        2.0,
        2.0,
        3.0,
        3.0,
    ]
    assert em.fill_missing([nan, 2.0], "zero", "L") == [0.0, 2.0]
    assert em.fill_missing([nan, nan], "hold", "L") == [0.0, 0.0]
    assert "no danger data on any day" in caplog.text
    with pytest.raises(ValueError, match="no danger data"):
        em.fill_missing([nan], "error", "L")
    with pytest.raises(ValueError, match="missing policy"):
        em.fill_missing([1.0], "guess", "L")


def test_status_cost_matrix() -> None:
    commits = [em.Commitment(1, "A_psps", "A"), em.Commitment(2, "B_psps", "B")]
    lines = {"A": [1.0, 2.0], "B": [math.nan, 4.0]}
    blocks = uniform_blocks(48, 6)
    m = em.status_cost_matrix(lines, commits, blocks, 100.0)
    assert m.shape == (8, 2)
    assert m[:4, 0].tolist() == [100.0] * 4 and m[4:, 0].tolist() == [200.0] * 4
    assert m[0, 1] == 400.0  # hold back-fills the first known day
    assert em.block_days(blocks) == [0, 0, 0, 0, 1, 1, 1, 1]
    with pytest.raises(ValueError, match="K must be"):
        em.status_cost_matrix(lines, commits, blocks, -1.0)
    with pytest.raises(ValueError, match="blocks span 3 days"):
        em.status_cost_matrix(lines, commits, uniform_blocks(72, 24), 1.0)
    assert em.status_cost_matrix({}, [], [], 1.0).shape == (0, 0)


@pytest.mark.parametrize("fmt", ["csv", "parquet"])
def test_emit_schedule_and_snippet(tmp_path: Path, fmt: str) -> None:
    commits = [em.Commitment(7, "A_psps", "A")]
    snip = em.emit(
        tmp_path,
        {"A": [1.0, 3.0]},
        commits,
        uniform_blocks(48, 24),
        k_price=10.0,
        prefix="wf",
        fmt=fmt,
        gtopt_line={"A": "l_quillota"},
    )
    row = snip["system"]["line_commitment_array"][0]
    assert row == {
        "uid": 7,
        "name": "A_psps",
        "line": "l_quillota",
        "status_cost": "wf_status_cost",
    }
    path = tmp_path / "LineCommitment" / f"wf_status_cost.{fmt}"
    df = pd.read_parquet(path) if fmt == "parquet" else pd.read_csv(path)
    assert list(df.columns) == ["scenario", "stage", "block", "uid", "value"]
    assert df["value"].tolist() == pytest.approx([10.0, 30.0])
    assert set(df["uid"]) == {7}
    assert json.loads((tmp_path / "wf_line_commitment.json").read_text()) == snip


def test_write_tables(tmp_path: Path) -> None:
    r = _risks()
    em.write_tables(tmp_path, r, rk.line_risk(r, 2), DAYS, "wf")
    with (tmp_path / "wf_span_risk.csv").open(newline="") as f:
        rows = list(csv.DictReader(f))
    assert len(rows) == 6
    assert rows[0]["danger"] == "very_high" and rows[3]["risk"] == ""
    with (tmp_path / "wf_line_risk.csv").open(newline="") as f:
        lines = list(csv.reader(f))
    assert lines[0] == ["line", "2026-12-04", "2026-12-05"]
    assert lines[2] == ["B", "", ""]
