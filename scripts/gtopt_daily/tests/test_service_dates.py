# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Earlier service dates of PLP batteries and generators."""

from __future__ import annotations

from datetime import date, datetime
from pathlib import Path
from types import SimpleNamespace

import numpy as np
import pandas as pd
import pytest

from gtopt_daily.service_dates import (
    ServiceDate,
    apply_service_dates,
    load_service_dates,
    week_power,
    week_service_dates,
)

# stage 1 = the week, then every month from June 2026 to December 2028
STAGES = [SimpleNamespace(start=datetime(2026, 5, 25))] + [
    SimpleNamespace(start=datetime(2026 + m // 12, m % 12 + 1, 1)) for m in range(5, 36)
]
# two blocks per stage: night (0-11 h) and day (12-23 h)
HOURS = {
    2 * s + b + 1: np.arange(12) + 12 * b for s in range(len(STAGES)) for b in range(2)
}
SYSTEM = {
    "battery_array": [{"uid": 1, "name": "BAT_X"}, {"uid": 2, "name": "BAT_ON"}],
    "generator_array": [{"uid": 7, "name": "X_FV"}],
}


def _stage(year: int, month: int) -> int:
    return next(
        i + 1
        for i, s in enumerate(STAGES)
        if i > 0 and (s.start.year, s.start.month) == (year, month)
    )


def _write(tmp: Path, sub: str, fld: str, uid: int, values) -> None:
    rows = [
        {"stage": s, "block": 2 * (s - 1) + b + 1, "uid": uid, "value": values(s, b)}
        for s in range(1, len(STAGES) + 1)
        for b in range(2)
    ]
    (tmp / sub).mkdir(exist_ok=True)
    pd.DataFrame(rows).to_parquet(tmp / sub / f"{fld}.plp.parquet")


def _read(tmp: Path, sub: str, fld: str) -> pd.Series:
    df = pd.read_parquet(tmp / sub / f"{fld}.plp.parquet")
    return df.set_index(["stage", "block"])["value"]


def _apply(tmp: Path, *rows: ServiceDate) -> dict:
    return apply_service_dates(rows, SYSTEM, tmp, STAGES, HOURS, 1)


def test_battery_gets_full_power_from_the_date(tmp_path: Path) -> None:
    ramp, full = _stage(2027, 9), _stage(2027, 10)
    _write(
        tmp_path,
        "Battery",
        "pmax_discharge",
        1,
        lambda s, _b: 0.0 if s < ramp else (30.0 if s == ramp else 340.0),
    )
    rep = _apply(tmp_path, ServiceDate("battery", "BAT_X", date(2026, 7, 1), "min"))
    got = _read(tmp_path, "Battery", "pmax_discharge").groupby("stage").max()
    jul = _stage(2026, 7)
    assert got.loc[: jul - 1].eq(0.0).all()
    assert got.loc[jul:].eq(340.0).all()  # the partial month too
    rec = rep["battery:BAT_X"]
    assert rec["pmax_discharge"] == list(range(jul, full))
    assert rec["source"] == "min" and "pmax_charge" not in rec


def test_date_never_delays_nor_touches_the_week(tmp_path: Path) -> None:
    aug = _stage(2026, 8)
    _write(
        tmp_path,
        "Battery",
        "pmax_discharge",
        1,
        lambda s, _b: 50.0 if s >= aug else 0.0,
    )
    before = _read(tmp_path, "Battery", "pmax_discharge")
    _apply(tmp_path, ServiceDate("battery", "BAT_X", date(2027, 5, 1), ""))
    after = _read(tmp_path, "Battery", "pmax_discharge")
    assert after.tolist() == before.tolist()
    _apply(tmp_path, ServiceDate("battery", "BAT_X", date(2026, 1, 1), ""))
    got = _read(tmp_path, "Battery", "pmax_discharge").groupby("stage").max()
    assert got[1] == 0.0 and got[2] == 50.0
    # an element without rows is a constant: nothing to fill
    assert not _apply(tmp_path, ServiceDate("battery", "BAT_ON", date(2026, 1, 1), ""))


def test_generator_copies_the_same_month_of_a_full_year(tmp_path: Path) -> None:
    first = _stage(2027, 3)
    _write(
        tmp_path,
        "Generator",
        "pmax",
        7,
        # no sun at night; the day value names the calendar month
        lambda s, b: float(STAGES[s - 1].start.month * b) if s >= first else 0.0,
    )
    _apply(tmp_path, ServiceDate("generator", "X_FV", date(2026, 7, 1), ""))
    got = _read(tmp_path, "Generator", "pmax").unstack("block").to_numpy()
    for year, month in ((2026, 7), (2026, 12), (2027, 2), (2027, 3)):
        s = _stage(year, month)
        assert _read(tmp_path, "Generator", "pmax").loc[s].tolist() == [0.0, month]
    assert np.nansum(got[: _stage(2026, 7) - 1]) == 0.0


def test_generator_stage_file_and_nearest_month(tmp_path: Path) -> None:
    (tmp_path / "Generator").mkdir()
    n = len(STAGES)
    path = tmp_path / "Generator" / "pmax.plp.parquet"
    base = pd.DataFrame({"stage": range(1, n + 1), "uid": 7, "value": 0.0})
    late = base.copy()
    late.loc[late.stage >= _stage(2027, 6), "value"] = 9.0
    late.to_parquet(path)
    row = ServiceDate("generator", "X_FV", date(2026, 7, 1), "")
    _apply(tmp_path, row)
    assert pd.read_parquet(path).value.tolist().count(9.0) == n - _stage(2026, 7) + 1
    late = base.copy()
    late.loc[late.stage >= _stage(2028, 10), "value"] = 9.0
    late.to_parquet(path)
    _apply(tmp_path, row)  # no later July: the nearest month
    assert pd.read_parquet(path).value.tolist().count(9.0) == n - _stage(2026, 7) + 1
    base.to_parquet(path)
    assert not _apply(tmp_path, row)  # no power in any stage: nothing to copy


def test_running_renewables_are_not_switched_off(tmp_path: Path) -> None:
    """A wind farm of the week with a late PLP date keeps running (2026-05-25)."""
    pcp = {
        "generator_array": [
            {"name": "X_FV", "type": "renewable:solar", "pmax": [[0.0, 5.0]]},
            {"name": "OFF_EO", "type": "renewable:wind", "pmax": 0.0},
            {"name": "CC_GN_A", "type": "thermal:gas", "pmax": 300.0},
            {"name": "PCP_ONLY_EO", "type": "renewable:wind", "pmax": 3.0},
        ]
    }
    plp = {
        "generator_array": [
            {"uid": i, "name": n}
            for i, n in ((7, "X_FV"), (8, "OFF_EO"), (9, "CC_GN_A"))
        ]
    }
    rows = week_service_dates(pcp, plp, None, date(2026, 5, 25))
    assert [r.name for r in rows] == ["X_FV"]
    first = _stage(2026, 9)
    _write(tmp_path, "Generator", "pmax", 7, lambda s, _b: 5.0 if s >= first else 0.0)
    rep = apply_service_dates(rows, plp, tmp_path, STAGES, HOURS, 1)
    got = _read(tmp_path, "Generator", "pmax").groupby("stage").max()
    assert got[1] == 0.0 and got.loc[2:].eq(5.0).all()
    assert rep["generator:X_FV"]["pmax"] == list(range(2, first + 1))


def test_unit_the_plp_leaves_out(tmp_path: Path) -> None:
    """Taltal 1 on diesel: 121 MW in the PCP week, 0 MW in the whole PLP."""
    pcp = {
        "generator_array": [
            {"name": "X_FV", "pmax": [[[0.0, 121.0], [30, 60]]]},
            {"name": "SCHED", "pmax": "pmax"},
        ]
    }
    mw = week_power(pcp)
    assert mw == {"X_FV": 121.0, "SCHED": 0.0}
    # Teno Gas: a trace of power in one month is not a service date
    _write(tmp_path, "Generator", "pmax", 7, lambda s, _b: 0.07 if s == 9 else 0.0)
    row = ServiceDate("generator", "X_FV", date(2026, 7, 1), "owner")
    rep = apply_service_dates([row], SYSTEM, tmp_path, STAGES, HOURS, 1, mw)
    got = _read(tmp_path, "Generator", "pmax").groupby("stage").agg(["min", "max"])
    first = _stage(2026, 7)
    assert got.loc[: first - 1].to_numpy().max() == 0.0
    assert got.loc[first:].to_numpy().min() == 121.0
    assert rep["generator:X_FV"]["pmax"] == list(range(first, len(STAGES) + 1))


def test_unknown_name(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="no PLP battery named NOPE"):
        _apply(tmp_path, ServiceDate("battery", "NOPE", date(2026, 7, 1), ""))


@pytest.mark.parametrize(
    ("text", "msg"),
    [
        ("class,name,date\n", "missing columns"),
        ("class,name,date,source\nline,L,2026-07-01,x\n", "not in"),
        ("class,name,date,source\nbattery,B,jul-26,x\n", "jul-26"),
        (
            "class,name,date,source\nbattery,B,2026-07-01,x\nbattery,B,2026-08-01,x\n",
            "repeated",
        ),
    ],
)
def test_bad_table(tmp_path: Path, text: str, msg: str) -> None:
    f = tmp_path / "t.csv"
    f.write_text(text, encoding="utf-8")
    with pytest.raises(ValueError, match=msg):
        load_service_dates(f)


def test_load_table(tmp_path: Path) -> None:
    f = tmp_path / "t.csv"
    f.write_text(
        "class,name,date,source\ngenerator, X_FV ,2026-07-01,rep\n", encoding="utf-8"
    )
    assert load_service_dates(f) == [
        ServiceDate("generator", "X_FV", date(2026, 7, 1), "rep")
    ]
