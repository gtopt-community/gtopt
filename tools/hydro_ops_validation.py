#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Validate hydro chains, travel times and regulation ponds with metered data.

Data: the CEN energy-balance 15-minute meter files (public, Plabacom
https://plabacom.coordinador.cl -> "03 Bases de Datos_<YYMM>_BD01.zip" ->
"02 Medidas por tipo/Medidas_Valorizadas_15min_{Norte,Sur}.zip"; April 2025
and older months: "Medidas_<YYMM>_15min.csv" in the same zip).  Each row is
the energy [kWh] of one meter (``clave``) in one quarter hour.

Three tests, all on hourly turbined flow Q = P / pf [m3/s] (P in MW,
pf = production factor [MW/(m3/s)]):

* **chain** -- daily mean flow of the downstream plant vs the upstream one
  (Q_down >= Q_up on most days supports a series link; the ratio is the
  share of the downstream flow that comes from the upstream plant).
* **tau** -- lag [h] at the maximum cross-correlation of the hour-to-hour
  CHANGES of the two flow series (differencing removes the seasonal trend,
  so the peak is the propagation of a release change).  Only meaningful
  when the upstream plant shapes its output within the day.
* **pond** -- for every day, the range of the cumulative deviation of the
  turbined flow from the daily mean, times 3600 s: the volume [m3] a pond
  must have absorbed if the inflow was constant that day.  Its high
  quantile over the days is an empirical LOWER bound of the usable pond
  volume; a flat profile (bound ~ 0) is evidence of no regulation.

Usage:
  hydro_ops_validation.py extract --keys G_PEUCHEN,G_MAMPIL --out x.csv ZIP...
  hydro_ops_validation.py analyze x.csv --pair G_PEUCHEN:2.228,G_MAMPIL:1.089
  hydro_ops_validation.py analyze x.csv --pond G_HE_MACHICURA:0.339:280
"""

from __future__ import annotations

import argparse
import csv
import io
import sys
import zipfile
from collections.abc import Iterable, Iterator
from datetime import datetime, timedelta
from pathlib import Path

import numpy as np
import pandas as pd

QUARTERS_PER_HOUR = 4
KWH_PER_MWH = 1000.0
SECONDS_PER_HOUR = 3600.0


# --------------------------------------------------------------------------
# extraction
# --------------------------------------------------------------------------
def _month_start(name: str) -> datetime | None:
    """First instant of the month encoded as YYMM in an old-format file name."""
    for token in Path(name).stem.split("_"):
        if len(token) == 4 and token.isdigit():
            return datetime(2000 + int(token[:2]), int(token[2:]), 1)
    return None


def iter_meter_rows(
    stream: Iterable[str], keys: set[str], month_start: datetime | None = None
) -> Iterator[tuple[str, str, datetime, float]]:
    """Yield (clave, descripcion, timestamp, kWh) for the selected meters.

    Two layouts are understood: the Plabacom ``;``-separated
    ``Medidas_Valorizadas_15min_*.csv`` (columns clave, Fecha_Medicion,
    descripcion, medida_1) and the older ``,``-separated
    ``Medidas_<YYMM>_15min.csv`` (Cuarto de Hora, clave, MedidaHoraria2),
    whose quarter index counts from ``month_start``.
    """
    it = iter(stream)
    header_line = next(it, "")
    delim = ";" if header_line.count(";") > header_line.count(",") else ","
    header = next(csv.reader([header_line], delimiter=delim), [])
    col = {name.strip(): i for i, name in enumerate(header)}
    reader = csv.reader(it, delimiter=delim)
    if "Fecha_Medicion" in col:
        i_key, i_ts = col["clave"], col["Fecha_Medicion"]
        i_desc, i_val = col["descripcion"], col["medida_1"]
        for row in reader:
            if len(row) > i_val and row[i_key] in keys:
                ts = datetime.fromisoformat(row[i_ts])
                yield row[i_key], row[i_desc], ts, float(row[i_val] or 0.0)
        return
    if month_start is None:
        raise ValueError("old layout needs month_start (YYMM in file name)")
    i_key, i_q, i_val = col["clave"], col["Cuarto de Hora"], col["MedidaHoraria2"]
    for row in reader:
        if len(row) > i_val and row[i_key] in keys:
            ts = month_start + timedelta(minutes=15 * (int(row[i_q]) - 1))
            yield row[i_key], "", ts, float(row[i_val] or 0.0)


def extract(paths: list[Path], keys: set[str]) -> pd.DataFrame:
    """Read the selected meters from zips (every *.csv member) or csv files."""
    rows: list[tuple[str, str, datetime, float]] = []
    for path in paths:
        if path.suffix.lower() == ".zip":
            with zipfile.ZipFile(path) as zf:
                for member in zf.namelist():
                    if not member.lower().endswith(".csv"):
                        continue
                    with zf.open(member) as raw:
                        ztext = io.TextIOWrapper(raw, encoding="latin-1")
                        rows.extend(iter_meter_rows(ztext, keys, _month_start(member)))
        else:
            with path.open(encoding="latin-1") as ftext:
                rows.extend(iter_meter_rows(ftext, keys, _month_start(path.name)))
    frame = pd.DataFrame(rows, columns=["clave", "descripcion", "ts", "kwh"])
    return frame.drop_duplicates(["clave", "descripcion", "ts"])


# --------------------------------------------------------------------------
# analysis
# --------------------------------------------------------------------------
def hourly_mw(frame: pd.DataFrame, key: str) -> pd.Series:
    """Hourly mean power [MW] of one meter (sum of its descripcion rows).

    ``key`` may join several meters with ``+`` (e.g. the two units of a
    plant metered apart).  The quarter-hour stamp is the START of the
    interval; the hourly value is the mean of the four quarters, i.e.
    kWh/quarter * 4 / 1000 averaged.
    """
    sub = frame[frame["clave"].isin(key.split("+"))]
    per_quarter = sub.groupby("ts")["kwh"].sum().sort_index()
    mw = per_quarter * QUARTERS_PER_HOUR / KWH_PER_MWH
    return mw.clip(lower=0.0).resample("1h").mean()


def lagged_correlation(
    up: pd.Series, down: pd.Series, max_lag_h: int = 12
) -> pd.DataFrame:
    """Correlation of the hour-to-hour changes of ``up`` (shifted) and ``down``.

    Positive lag = the downstream series follows the upstream one by that
    many hours.
    """
    both = pd.concat([up.rename("up"), down.rename("down")], axis=1).dropna()
    d_up, d_down = both["up"].diff(), both["down"].diff()
    out = []
    for lag in range(-max_lag_h, max_lag_h + 1):
        corr = d_up.shift(lag).corr(d_down)
        out.append((lag, float(corr) if np.isfinite(corr) else np.nan))
    return pd.DataFrame(out, columns=["lag_h", "corr"])


def best_lag(table: pd.DataFrame) -> tuple[int, float]:
    """Lag [h] and correlation of the maximum of a lagged-correlation table."""
    if table["corr"].isna().all():
        return 0, float("nan")
    row = table.loc[table["corr"].idxmax()]
    return int(row["lag_h"]), float(row["corr"])


def daily_pond_volume(q_hourly: pd.Series, period: str = "D") -> pd.Series:
    """Per-period range of the cumulative deviation from the period mean [m3].

    ``period`` is ``"D"`` (calendar day, 24 values) or ``"W"`` (Monday to
    Sunday, 168 values); only complete periods are used.  The weekly value
    adds the weekday/weekend shift to the daily cycle.
    """
    need = 24 if period == "D" else 168
    keys = (
        q_hourly.index.date
        if period == "D"
        else q_hourly.index.to_period("W").start_time.date
    )

    def one_day(day: pd.Series) -> float:
        if day.notna().sum() < need:
            return np.nan
        dev = (day - day.mean()).cumsum() * SECONDS_PER_HOUR
        # the cumulative sum starts at 0 before the first hour
        dev = np.concatenate([[0.0], dev.to_numpy()])
        return float(dev.max() - dev.min())

    return q_hourly.groupby(keys).apply(one_day).dropna()


def imbalance_volume(q_in: pd.Series, q_out: pd.Series, period: str = "D") -> pd.Series:
    """Per-day storage swing [m3] between an inflow and an outflow series.

    The daily mean of ``q_in - q_out`` is removed first, so a constant
    offtake or lateral inflow (irrigation canal, tributary) between the two
    plants does not count; what is left is the volume the intermediate pond
    had to absorb within the day -- a lower bound of its usable volume.
    """
    both = pd.concat([q_in.rename("i"), q_out.rename("o")], axis=1).dropna()
    return daily_pond_volume(both["i"] - both["o"], period)


def shaping_index(q_hourly: pd.Series) -> pd.Series:
    """Per-day (max - min) / mean of the hourly flow [-]; NaN on idle days."""
    grp = q_hourly.groupby(q_hourly.index.date)
    mean = grp.mean()
    idx = (grp.max() - grp.min()) / mean.where(mean > 0)
    return idx.dropna()


def chain_ratio(q_up: pd.Series, q_down: pd.Series) -> pd.DataFrame:
    """Daily means of both flows [m3/s] and the ratio up / down [-]."""
    up = q_up.groupby(q_up.index.date).mean()
    down = q_down.groupby(q_down.index.date).mean()
    out = pd.concat([up.rename("q_up"), down.rename("q_down")], axis=1).dropna()
    out["ratio"] = out["q_up"] / out["q_down"].where(out["q_down"] > 0)
    return out


def _parse_spec(spec: str) -> tuple[str, float, float | None]:
    parts = spec.split(":")
    key, pf = parts[0], float(parts[1])
    qmax = float(parts[2]) if len(parts) > 2 else None
    return key, pf, qmax


def analyze_pair(frame: pd.DataFrame, up_spec: str, down_spec: str) -> dict:
    """Chain + tau metrics of one upstream/downstream pair."""
    k_up, pf_up, _ = _parse_spec(up_spec)
    k_dn, pf_dn, _ = _parse_spec(down_spec)
    q_up = hourly_mw(frame, k_up) / pf_up
    q_dn = hourly_mw(frame, k_dn) / pf_dn
    lag, corr = best_lag(lagged_correlation(q_up, q_dn))
    daily = chain_ratio(q_up, q_dn)
    swing = imbalance_volume(q_up.shift(max(lag, 0)), q_dn)
    week = imbalance_volume(q_up.shift(max(lag, 0)), q_dn, "W")
    return {
        "up": k_up,
        "down": k_dn,
        "days": len(daily),
        "q_up_mean_m3s": round(float(daily["q_up"].mean()), 2),
        "q_down_mean_m3s": round(float(daily["q_down"].mean()), 2),
        "share_days_down_ge_up": round(
            float((daily["q_down"] >= 0.95 * daily["q_up"]).mean()), 3
        ),
        "ratio_median": round(float(daily["ratio"].median()), 3),
        "best_lag_h": lag,
        "best_corr": round(corr, 3),
        "corr_lag0": round(
            float(lagged_correlation(q_up, q_dn, 0)["corr"].iloc[0]),
            3,
        ),
        "shaping_up_median": round(float(shaping_index(q_up).median()), 3),
        "shaping_down_median": round(float(shaping_index(q_dn).median()), 3),
        "swing_between_p90_hm3": round(float(swing.quantile(0.9)) / 1e6, 4),
        "swing_between_week_max_hm3": round(float(week.max()) / 1e6, 4)
        if len(week)
        else float("nan"),
    }


def analyze_pond(frame: pd.DataFrame, spec: str) -> dict:
    """Pond lower-bound metrics of one plant (``key:pf[:qmax]``)."""
    key, pf, qmax = _parse_spec(spec)
    q = hourly_mw(frame, key) / pf
    vol = daily_pond_volume(q)
    week = daily_pond_volume(q, "W")
    res = {
        "plant": key,
        "days": len(vol),
        "q_mean_m3s": round(float(q.mean()), 2),
        "shaping_median": round(float(shaping_index(q).median()), 3),
        "v_median_hm3": round(float(vol.median()) / 1e6, 4),
        "v_p90_hm3": round(float(vol.quantile(0.9)) / 1e6, 4),
        "v_max_hm3": round(float(vol.max()) / 1e6, 4),
        "v_week_max_hm3": round(float(week.max()) / 1e6, 4)
        if len(week)
        else float("nan"),
    }
    if qmax:
        res["h_p90_at_qmax"] = round(
            float(vol.quantile(0.9)) / (qmax * SECONDS_PER_HOUR), 2
        )
    return res


# --------------------------------------------------------------------------
# protocol classification (validation_plan.md section 12)
# --------------------------------------------------------------------------
def lag_quarter_hour(
    up: pd.Series, down: pd.Series, max_lag_h: float = 36.0, min_days: int = 20
) -> tuple[float, float, float]:
    """Best lag [h], its correlation and the lag-0 correlation of the
    quarter-hour CHANGES of two 15-min flow series (NaN when too short)."""
    both = pd.concat([up.rename("u"), down.rename("d")], axis=1).dropna()
    if len(both) < QUARTERS_PER_HOUR * 24 * min_days:
        return np.nan, np.nan, np.nan
    du, dd = both["u"].diff(), both["d"].diff()
    lags = range(-2 * QUARTERS_PER_HOUR, int(max_lag_h * QUARTERS_PER_HOUR) + 1)
    table = pd.DataFrame(
        [(lag / QUARTERS_PER_HOUR, du.shift(lag).corr(dd)) for lag in lags],
        columns=["lag_h", "corr"],
    ).dropna()
    if table.empty:
        return np.nan, np.nan, np.nan
    best = table.loc[table["corr"].idxmax()]
    zero = table.loc[table["lag_h"] == 0, "corr"]
    return (
        float(best["lag_h"]),
        float(best["corr"]),
        float(zero.iloc[0]) if len(zero) else np.nan,
    )


def classify_chain(
    q_up_mean: float,
    q_down_mean: float,
    share_capped: float,
    pf_known: bool = True,
) -> str:
    """Chain verdict from daily means [m3/s] and the share of days with
    Q_down >= 0.9 min(Q_up, Qmax_down)."""
    if q_down_mean < 0.05 * max(q_up_mean, 1e-9):
        return "contradicted: downstream idle"
    if not pf_known:
        return "volume not assessed (pf unknown)"
    if q_up_mean < 0.2 * q_down_mean:
        return "consistent, not discriminating (up << down)"
    if share_capped >= 0.9:
        return "consistent"
    if share_capped >= 0.5:
        return "partial (bypass, diversion or pf error)"
    return "contradicted: down below min(up, Qmax) most days"


def classify_tau(
    season_lags: list[tuple[float, float]],
    tau_low: float,
    tau_high: float,
    shaping_up: float,
    corr: float,
) -> tuple[str, float]:
    """tau verdict from per-season (lag [h], corr) pairs; returns the verdict
    and the measured tau [h] (median of the seasons with corr >= 0.2)."""
    good = [lag for lag, c in season_lags if not np.isnan(c) and c >= 0.2]
    measured = float(np.median(good)) if good else np.nan
    if shaping_up < 0.5 or np.isnan(corr) or corr < 0.2:
        return "not identifiable", measured
    inside = sum(tau_low - 0.25 <= lag <= tau_high + 0.25 for lag in good)
    if inside >= 2:
        return "confirmed", measured
    if len(good) >= 2 and float(np.std(good)) <= 0.5:
        return "contradicted", measured
    return "inconclusive", measured


def classify_pond(
    v_lb: float,
    documented: float | None,
    shaping_lowflow: float,
    assumed: bool = False,
) -> str:
    """Pond verdict from the lower bound V_lb [hm3] and the documented
    volume [hm3] (None when the table has none)."""
    if not np.isnan(shaping_lowflow) and shaping_lowflow < 0.2 and v_lb < 0.05:
        return "b1"
    if assumed:
        return "replace assumed by V_lb"
    if documented is None:
        return "pond evidence" if v_lb >= 0.05 else "no pond"
    if v_lb > 1.2 * documented:
        return "raise"
    return "keep"


def _cmd_extract(args: argparse.Namespace) -> int:
    keys = {k.strip() for k in args.keys.split(",") if k.strip()}
    frame = extract([Path(p) for p in args.paths], keys)
    frame.to_csv(args.out, index=False)
    print(f"{len(frame)} rows, {frame['clave'].nunique()} meters -> {args.out}")
    return 0


def _cmd_analyze(args: argparse.Namespace) -> int:
    frame = pd.read_csv(args.csv, parse_dates=["ts"])
    if args.start or args.end:
        mask = pd.Series(True, index=frame.index)
        if args.start:
            mask &= frame["ts"] >= pd.Timestamp(args.start)
        if args.end:
            mask &= frame["ts"] < pd.Timestamp(args.end)
        frame = frame[mask]
    rows: list[dict] = []
    for pair in args.pair or []:
        up, down = pair.split(",")
        rows.append(analyze_pair(frame, up, down))
    for pond in args.pond or []:
        rows.append(analyze_pond(frame, pond))
    writer = csv.DictWriter(sys.stdout, fieldnames=sorted({k for r in rows for k in r}))
    writer.writeheader()
    writer.writerows(rows)
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    ex = sub.add_parser("extract", help="select meters from CEN 15-min files")
    ex.add_argument("--keys", required=True, help="comma-separated claves")
    ex.add_argument("--out", required=True, type=Path)
    ex.add_argument("paths", nargs="+")
    ex.set_defaults(func=_cmd_extract)
    an = sub.add_parser("analyze", help="chain / tau / pond metrics")
    an.add_argument("csv", type=Path)
    an.add_argument("--pair", action="append", help="UP:pf,DOWN:pf")
    an.add_argument("--pond", action="append", help="KEY:pf[:qmax]")
    an.add_argument("--start")
    an.add_argument("--end")
    an.set_defaults(func=_cmd_analyze)
    args = ap.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
