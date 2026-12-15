# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests for tools/hydro_ops_validation.py (synthetic data only)."""

from __future__ import annotations

import csv
import io
import sys
import zipfile
from datetime import datetime
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import hydro_ops_validation as hov  # pylint: disable=wrong-import-position


def _quarter_frame(key: str, mw: np.ndarray, start: str = "2025-08-01") -> pd.DataFrame:
    """15-min kWh rows of a meter whose hourly power is ``mw`` [MW]."""
    hours = pd.date_range(start, periods=len(mw), freq="1h")
    rows = []
    for ts, p in zip(hours, mw):
        for q in range(4):
            rows.append((key, "", ts + pd.Timedelta(minutes=15 * q), p * 1000 / 4))
    return pd.DataFrame(rows, columns=["clave", "descripcion", "ts", "kwh"])


def _peaking_profile(days: int, rng: np.random.Generator) -> np.ndarray:
    """Hourly MW: base 20 MW + a 4-h evening peak of random height."""
    out = []
    for _ in range(days):
        day = np.full(24, 20.0)
        day[18:22] += rng.uniform(20, 60)
        out.append(day)
    return np.concatenate(out)


def test_hourly_mw_converts_quarter_kwh() -> None:
    frame = _quarter_frame("A", np.array([10.0, 20.0]))
    mw = hov.hourly_mw(frame, "A")
    assert mw.tolist() == pytest.approx([10.0, 20.0])


def test_best_lag_recovers_shift() -> None:
    rng = np.random.default_rng(1)
    up = _peaking_profile(30, rng)
    down = np.roll(up, 2) + 5.0  # 2 h later, plus a lateral inflow
    frame = pd.concat([_quarter_frame("UP", up), _quarter_frame("DN", down)])
    res = hov.analyze_pair(frame, "UP:1.0", "DN:1.0")
    assert res["best_lag_h"] == 2
    assert res["best_corr"] > 0.95
    assert res["share_days_down_ge_up"] == pytest.approx(1.0)
    assert res["ratio_median"] < 1.0


def test_pond_volume_flat_is_zero_and_square_wave_known() -> None:
    flat = pd.Series(10.0, index=pd.date_range("2025-01-01", periods=48, freq="1h"))
    assert hov.daily_pond_volume(flat).max() == pytest.approx(0.0)
    # 12 h at 20 m3/s, 12 h at 0: mean 10, cumulative deviation peaks at
    # 12 h * 10 m3/s * 3600 s = 432 000 m3
    day = np.r_[np.full(12, 20.0), np.zeros(12)]
    sq = pd.Series(day, index=pd.date_range("2025-01-01", periods=24, freq="1h"))
    assert hov.daily_pond_volume(sq).iloc[0] == pytest.approx(432_000.0)
    assert hov.shaping_index(sq).iloc[0] == pytest.approx(2.0)


def test_incomplete_day_is_skipped() -> None:
    s = pd.Series(1.0, index=pd.date_range("2025-01-01", periods=30, freq="1h"))
    assert len(hov.daily_pond_volume(s)) == 1


def test_analyze_pond_hours_at_qmax() -> None:
    day = np.r_[np.full(12, 20.0), np.zeros(12)]
    frame = _quarter_frame("P", np.tile(day, 3))  # pf 1 -> Q = MW
    res = hov.analyze_pond(frame, "P:1.0:20")
    assert res["v_p90_hm3"] == pytest.approx(0.432)
    assert res["h_p90_at_qmax"] == pytest.approx(6.0)


def _plabacom_csv(rows: list[list[str]]) -> str:
    buf = io.StringIO()
    w = csv.writer(buf, delimiter=";")
    w.writerow(["nombre_barra", "clave", "Fecha_Medicion", "descripcion", "medida_1"])
    w.writerows(rows)
    return buf.getvalue()


def test_extract_both_layouts(tmp_path: Path) -> None:
    new = _plabacom_csv(
        [
            ["B", "G_X", "2025-08-01 00:00:00", "G_CTRL_X", "250.0"],
            ["B", "G_Y", "2025-08-01 00:00:00", "G_CTRL_Y", "1.0"],
        ]
    )
    zpath = tmp_path / "Medidas_Valorizadas_15min_Sur.zip"
    with zipfile.ZipFile(zpath, "w") as zf:
        zf.writestr("Medidas_Valorizadas_15min_Sur.csv", new)
    old = tmp_path / "Medidas_2504_15min.csv"
    buf = io.StringIO()
    w = csv.writer(buf)
    w.writerow(["Cuarto de Hora", "clave", "MedidaHoraria2", "MedidaHoraria", "Otro"])
    w.writerow(["5", "G_X", "100.0", "100.0", "0"])
    old.write_text(buf.getvalue(), encoding="latin-1")
    frame = hov.extract([zpath, old], {"G_X"})
    assert set(frame["clave"]) == {"G_X"}
    assert sorted(frame["ts"]) == [datetime(2025, 4, 1, 1, 0), datetime(2025, 8, 1)]
    assert frame["kwh"].sum() == pytest.approx(350.0)


def test_old_layout_needs_month() -> None:
    text = io.StringIO("Cuarto de Hora,clave,MedidaHoraria2\n1,G_X,1\n")
    with pytest.raises(ValueError):
        list(hov.iter_meter_rows(text, {"G_X"}))


def test_hourly_mw_sums_joined_meters() -> None:
    frame = pd.concat(
        [_quarter_frame("U1", np.array([10.0])), _quarter_frame("U2", np.array([5.0]))]
    )
    assert hov.hourly_mw(frame, "U1+U2").tolist() == pytest.approx([15.0])


def test_imbalance_volume_ignores_constant_offtake() -> None:
    idx = pd.date_range("2025-01-01", periods=24, freq="1h")
    q_in = pd.Series(np.r_[np.full(12, 30.0), np.full(12, 10.0)], index=idx)
    q_out = pd.Series(15.0, index=idx)  # 20 m3/s mean in, 5 m3/s offtake
    vol = hov.imbalance_volume(q_in, q_out)
    assert vol.iloc[0] == pytest.approx(12 * 10.0 * 3600)


def test_weekly_swing_adds_weekend_shift() -> None:
    # Mon-Fri 12 m3/s, Sat-Sun 7 m3/s (mean 10.571...): daily swing 0,
    # weekly swing = 5 days * 24 h * (12 - mean) * 3600 s
    idx = pd.date_range("2025-08-04", periods=168, freq="1h")  # a Monday
    q = pd.Series(np.r_[np.full(120, 12.0), np.full(48, 7.0)], index=idx)
    assert hov.daily_pond_volume(q).max() == pytest.approx(0.0)
    mean = q.mean()
    week = hov.daily_pond_volume(q, "W")
    assert week.iloc[0] == pytest.approx(120 * (12.0 - mean) * 3600)


def test_best_lag_all_nan_is_safe() -> None:
    table = pd.DataFrame({"lag_h": [0, 1], "corr": [np.nan, np.nan]})
    lag, corr = hov.best_lag(table)
    assert lag == 0 and np.isnan(corr)


def test_lag_quarter_hour_finds_shift() -> None:
    """A 6-quarter shift is found as 1.5 h."""
    idx = pd.date_range("2025-08-01", periods=96 * 30, freq="15min")
    rng = np.random.default_rng(3)
    up = (
        pd.Series(rng.normal(10, 3, len(idx)), index=idx)
        .rolling(2, min_periods=1)
        .mean()
    )
    down = up.shift(6) + 1.0  # 1.5 h later
    lag, corr, corr0 = hov.lag_quarter_hour(up, down, max_lag_h=4)
    assert lag == pytest.approx(1.5)
    assert corr > 0.9 > corr0


def test_lag_quarter_hour_too_short() -> None:
    """Too short a series gives NaN."""
    idx = pd.date_range("2025-08-01", periods=96, freq="15min")
    s = pd.Series(1.0, index=idx)
    assert np.isnan(hov.lag_quarter_hour(s, s)[0])


def test_classify_chain_cases() -> None:
    """Every chain verdict branch."""
    assert hov.classify_chain(6.5, 0.0, 0.0).startswith("contradicted: downstream idle")
    assert hov.classify_chain(1.0, 1.0, 0.0, pf_known=False).startswith("volume not")
    assert hov.classify_chain(1.0, 50.0, 1.0).startswith("consistent, not")
    assert hov.classify_chain(9.0, 13.0, 0.97) == "consistent"
    assert hov.classify_chain(9.0, 13.0, 0.7).startswith("partial")
    assert hov.classify_chain(15.0, 4.0, 0.1).startswith("contradicted: down below")


def test_classify_tau_cases() -> None:
    """Every tau verdict branch."""
    lags = [(1.5, 0.28), (1.5, 0.22), (1.25, 0.21), (1.25, 0.27)]
    assert hov.classify_tau(lags, 1.34, 2.24, 3.7, 0.22) == ("confirmed", 1.375)
    zero = [(0.0, 0.3), (0.0, 0.25), (0.25, 0.3)]
    verdict, tau = hov.classify_tau(zero, 1.36, 3.13, 3.4, 0.25)
    assert verdict == "contradicted" and tau == 0.0
    assert hov.classify_tau(lags, 1.0, 2.0, 0.1, 0.5)[0] == "not identifiable"
    assert (
        hov.classify_tau([(0.0, 0.3), (5.0, 0.3)], 1.0, 2.0, 1.0, 0.3)[0]
        == "inconclusive"
    )


def test_classify_pond_cases() -> None:
    """Every pond verdict branch."""
    assert hov.classify_pond(0.01, 0.024, 0.1) == "b1"
    assert hov.classify_pond(0.98, None, 0.9, assumed=True) == "replace assumed by V_lb"
    assert hov.classify_pond(0.5, None, 0.9) == "pond evidence"
    assert hov.classify_pond(0.03, None, 0.9) == "no pond"
    assert hov.classify_pond(0.45, 0.34, 5.0) == "raise"
    assert hov.classify_pond(3.2, 13.0, 0.5) == "keep"
