# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Dated Data Files are read by date relative to the horizon start.

Synthetic fixtures only.  The bug this guards: ``Nod_Load.csv`` of a CEN
PCP week opens two days BEFORE the horizon, and the readers numbered
days by their order of appearance, so day 1 of the conversion got the
load of the first day in the file (two days early) and the last two
horizon days were never read.
"""

from __future__ import annotations

from datetime import date
from pathlib import Path
from types import SimpleNamespace

import pytest

from plexos2gtopt.parsers import _cf_maxresp_series
from plexos2gtopt.plexos_csv import (
    HorizonCoverageError,
    bundle_start,
    read_long,
    read_wide,
)

START = date(2026, 3, 9)  # synthetic Monday


def _write(path: Path, text: str) -> Path:
    path.write_text(text, encoding="utf-8")
    return path


def _wide_load(tmp_path: Path, first_day: int, n_days: int) -> Path:
    """Two periods per day; value = day-of-month * 10 + period."""
    lines = ["YEAR,MONTH,DAY,PERIOD,BusA"]
    for d in range(first_day, first_day + n_days):
        for p in (1, 2):
            lines.append(f"2026,3,{d},{p},{d * 10 + p}")
    return _write(tmp_path / "Nod_Load.csv", "\n".join(lines) + "\n")


def test_wide_file_opening_before_horizon_is_not_shifted(tmp_path: Path) -> None:
    path = _wide_load(tmp_path, first_day=7, n_days=9)  # 7..15, horizon 9..15
    out = read_wide(path, periods=2, n_days=7, start=START)
    assert out["BusA"][:2] == [91.0, 92.0]  # day 1 = the 9th, not the 7th
    assert out["BusA"][-2:] == [151.0, 152.0]  # last two days are read
    # Legacy (no start): first date in the file = day 0 (the old bug).
    legacy = read_wide(path, periods=2, n_days=7)
    assert legacy["BusA"][:2] == [71.0, 72.0]


def test_wide_file_skipping_horizon_days_carries_forward(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    path = _wide_load(tmp_path, first_day=7, n_days=6)  # 7..12, horizon 9..15
    out = read_wide(path, periods=2, n_days=7, start=START)
    # 9..12 from the file, 13..15 carry the 12th (PLEXOS Data File rule)
    assert (
        out["BusA"]
        == [91.0, 92.0, 101.0, 102.0, 111.0, 112.0]
        + [
            121.0,
            122.0,
        ]
        * 4
    )
    assert "skips 3 horizon day(s)" in caplog.text


def test_wide_missing_first_day_takes_the_pre_horizon_day(tmp_path: Path) -> None:
    body = "YEAR,MONTH,DAY,PERIOD,A\n2026,3,8,1,5\n2026,3,8,2,6\n2026,3,10,1,7\n"
    path = _write(tmp_path / "w.csv", body)
    assert read_wide(path, periods=2, n_days=2, start=START) == {
        "A": [5.0, 6.0, 7.0, 0.0]
    }


def test_wide_file_starting_after_horizon_raises(tmp_path: Path) -> None:
    path = _wide_load(tmp_path, first_day=10, n_days=6)
    with pytest.raises(HorizonCoverageError, match="starts after"):
        read_wide(path, periods=2, n_days=6, start=START)


def test_wide_pre_horizon_snapshot_seeds_day0(tmp_path: Path) -> None:
    path = _write(
        tmp_path / "w.csv",
        "YEAR,MONTH,DAY,PERIOD,A\n2026,3,8,1,5\n2026,3,8,2,6\n",
    )
    assert read_wide(path, periods=2, n_days=2, start=START) == {
        "A": [5.0, 6.0, 0.0, 0.0]
    }


def test_wide_bad_date_rows_skipped(tmp_path: Path) -> None:
    path = _write(
        tmp_path / "w.csv",
        "YEAR,MONTH,DAY,PERIOD,A\n2026,3,9,1,5\n2026,x,9,2,6\n",
    )
    assert read_wide(path, periods=2, start=START) == {"A": [5.0, 0.0]}


def _long(tmp_path: Path, body: str, name: str = "g.csv") -> Path:
    return _write(tmp_path / name, "NAME,YEAR,MONTH,DAY,PERIOD,BAND,VALUE\n" + body)


def test_long_file_aligned_by_date(tmp_path: Path) -> None:
    body = "".join(f"G,2026,3,{d},1,1,{d}\n" for d in range(7, 12))
    out = read_long(_long(tmp_path, body), periods=1, n_days=3, start=START)
    assert out == {"G": [9.0, 10.0, 11.0]}


def test_long_snapshot_dated_before_horizon(tmp_path: Path) -> None:
    # Gen_StartCost.csv / Fuel_Price.csv style: one row the day before.
    path = _long(tmp_path, "G,2026,3,8,1,1,42\n")
    out = read_long(path, periods=2, n_days=2, start=START)
    assert out == {"G": [42.0, 0.0, 0.0, 0.0]}
    carried = read_long(path, periods=2, n_days=2, start=START, fill_forward=True)
    assert carried == {"G": [42.0] * 4}


def test_long_fill_forward_seeded_by_pre_horizon_row(tmp_path: Path) -> None:
    # Change-point series: the value in force at the horizon start comes
    # from the latest row before it (PLEXOS carry-forward).
    path = _long(
        tmp_path,
        "L,2026,3,8,1,1,100\nL,2026,3,8,2,1,120\nL,2026,3,9,2,1,90\n",
    )
    out = read_long(path, periods=2, n_days=2, start=START, fill_forward=True)
    assert out == {"L": [120.0, 90.0, 90.0, 90.0]}
    # Same series without fill-forward: the missing 10th carries the 9th.
    assert read_long(path, periods=2, n_days=2, start=START) == {
        "L": [0.0, 90.0, 0.0, 90.0]
    }


def test_long_fill_forward_starting_after_horizon_raises(tmp_path: Path) -> None:
    path = _long(tmp_path, "L,2026,3,10,1,1,1\nL,2026,3,11,1,1,2\n")
    with pytest.raises(HorizonCoverageError, match="starts after"):
        read_long(path, periods=1, n_days=3, start=START, fill_forward=True)


def test_long_single_date_after_start_warns(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    path = _long(tmp_path, "G,2026,3,10,1,1,7\n")
    out = read_long(path, periods=1, n_days=3, start=START)
    assert out == {"G": [0.0, 7.0, 0.0]}
    assert "single-date file" in caplog.text


def test_long_unparseable_date_skipped(tmp_path: Path) -> None:
    path = _long(tmp_path, "G,2026,3,9,1,1,3\nG,2026,13,9,1,1,4\n")
    assert read_long(path, periods=1, start=START) == {"G": [3.0]}


def test_long_series_ending_before_horizon(tmp_path: Path) -> None:
    path = _long(
        tmp_path,
        "G,2026,3,6,1,1,9\nG,2026,3,8,1,1,1\nG,2026,3,8,2,1,2\nG,2026,3,7,1,1,5\n",
    )
    # A series that ends before the horizon: its latest day holds ...
    assert read_long(path, periods=2, start=START) == {"G": [1.0, 2.0]}
    # ... and with carry-forward its latest row holds.
    out = read_long(path, periods=2, n_days=2, start=START, fill_forward=True)
    assert out == {"G": [2.0] * 4}


def test_bundle_start() -> None:
    assert bundle_start(SimpleNamespace(horizon_start=START)) == START
    assert bundle_start(SimpleNamespace()) is None
    assert bundle_start(SimpleNamespace(horizon_start="2026-03-09")) is None


def test_cfdata_series_aligned_by_date(tmp_path: Path) -> None:
    sub = tmp_path / "CFdata" / "CPF"
    sub.mkdir(parents=True)
    lines = ["YEAR,MONTH,DAY,PERIOD,BAND,VALUE"]
    for d in (8, 9):
        for p in range(1, 25):
            lines.append(f"2026,3,{d},{p},1,{d}")
    (sub / "CPF_G1_MRU.csv").write_text("\n".join(lines) + "\n", encoding="utf-8")
    bundle = SimpleNamespace(root=tmp_path, n_days=1, horizon_start=START)
    assert _cf_maxresp_series(bundle, "G1", "CPF", "CPF", "MRU") == [9.0] * 24
    legacy = SimpleNamespace(root=tmp_path, n_days=1)
    assert _cf_maxresp_series(legacy, "G1", "CPF", "CPF", "MRU")[0] == 8.0


def test_extract_case_aligns_nod_load_on_horizon_start(tmp_path: Path) -> None:
    """End to end: the Horizon ``Date From`` (2026-11-07) drives the read.

    ``Nod_Load.csv`` opens on 2026-11-05 (two days early, as the CEN PCP
    2026-05-25 bundle does); day 1 must carry the 11-07 load and the
    last horizon day must be read.
    """
    from plexos2gtopt.parsers import (  # pylint: disable=import-outside-toplevel
        extract_case,
    )
    from plexos2gtopt.plexos_loader import (  # pylint: disable=import-outside-toplevel
        locate_bundle,
    )
    from plexos2gtopt.tests import (  # pylint: disable=import-outside-toplevel
        horizon_fixture as fx,
    )

    root = fx.write_bundle(tmp_path / "bundle")
    lines = ["YEAR,MONTH,DAY,PERIOD,BUS1"]
    lines += [f"2026,11,{d},{h},{d * 10}" for d in range(5, 14) for h in range(1, 25)]
    (root / "Nod_Load.csv").write_text("\n".join(lines) + "\n", encoding="utf-8")
    with locate_bundle(root) as bundle:
        bundle.n_days = 7
        case = extract_case(bundle)
        assert bundle.horizon_start == date(2026, 11, 7)
    (demand,) = [d for d in case.demands if d.bus_name == "BUS1"]
    assert demand.lmax_profile[0] == 70.0
    assert demand.lmax_profile[-1] == 130.0
