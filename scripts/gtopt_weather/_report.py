# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Hold-out validation of the bias correction against Explorador Solar.

The QM tables are fitted on the overlap years minus ``holdout`` and
evaluated on ``holdout``: per location and calendar month, the mean GHI,
the PV capacity factor (the location's role model, or a utility
single-axis plant for non-PV roles) and the temperature extremes
(1st / 99th percentile, min, max) of raw ERA5, corrected ERA5 and the
Explorador Solar reference.  The Explorador series is the reference, not
the truth (its own error vs ground stations is in the docs).
"""

from __future__ import annotations

from collections.abc import Sequence
from dataclasses import replace
from datetime import datetime
from typing import Any

import numpy as np
import numpy.typing as npt

from gtopt_shared import weather_source as ws
from gtopt_weather import _build as bld
from gtopt_weather import _pv
from gtopt_weather._locations import Location

FloatArray = npt.NDArray[np.float64]
VARIANTS = ("era5_raw", "era5_bc", "explorador")


def _pv_opt(loc: Location) -> _pv.SimplePV:
    return _pv.role_options(loc.role if loc.is_pv else "pv_plant", loc.pv)


def holdout_report(  # pylint: disable=too-many-locals
    era5: ws.PointWeather,
    solar: ws.PointWeather,
    locations: Sequence[Location],
    cfg: bld.SourceConfig,
    holdout: Sequence[int],
    pv_model: str = "simple",
) -> list[dict[str, Any]]:
    """Rows ``location, month, variant, ghi_mean, pv_cf, t_mean, t_p01,
    t_p99, t_min, t_max`` on the hold-out years."""
    hold = set(holdout)
    fit_years = tuple(y for y in cfg.overlap_years if y not in hold)
    if not hold or not fit_years:
        raise bld.BuildError("hold-out needs years inside and outside the overlap")
    tables = bld.fit_tables(
        era5, solar, locations, replace(cfg, overlap_years=fit_years)
    )
    ie, isol = bld._common_rows(era5.times, solar.times)  # pylint: disable=protected-access
    keep = np.array([era5.times[i].year in hold for i in ie], dtype=bool)
    ie, isol = ie[keep], isol[keep]
    times = [era5.times[i] for i in ie]
    month, hour = bld.local_month_hour(times, cfg.utc_offset)
    engine = _pv.resolve_model(pv_model)
    rows: list[dict[str, Any]] = []
    for j, loc in enumerate(locations):
        raw = {f: era5.data[f][ie, j] for f in bld.FIELDS if f in era5.data}
        variants = {
            "era5_raw": raw,
            "era5_bc": bld.correct(raw, tables[loc.name], month, hour),
            "explorador": {
                f: solar.data[f][isol, j] for f in bld.FIELDS if f in solar.data
            },
        }
        for name, d in variants.items():
            cf = _pv.pv_cf(engine, times, d, loc.lat, loc.lon, _pv_opt(loc))
            for m in range(1, 13):
                sel = month == m
                t = d["temperature"][sel]
                rows.append(
                    {
                        "location": loc.name,
                        "month": m,
                        "variant": name,
                        "ghi_mean": float(d["ghi"][sel].mean()),
                        "pv_cf": float(cf[sel].mean()),
                        "t_mean": float(t.mean()),
                        "t_p01": float(np.quantile(t, 0.01)),
                        "t_p99": float(np.quantile(t, 0.99)),
                        "t_min": float(t.min()),
                        "t_max": float(t.max()),
                    }
                )
    return rows


def annual_summary(rows: Sequence[dict[str, Any]]) -> list[dict[str, Any]]:
    """Per location and variant: annual mean GHI and CF (mean of the
    months), coldest p01 and hottest p99, and the mean absolute monthly
    CF error against the Explorador variant."""
    out = []
    locs = list(dict.fromkeys(r["location"] for r in rows))
    for loc in locs:
        ref = {
            r["month"]: r
            for r in rows
            if r["location"] == loc and r["variant"] == "explorador"
        }
        for v in VARIANTS:
            sel = [r for r in rows if r["location"] == loc and r["variant"] == v]
            if not sel:
                continue
            out.append(
                {
                    "location": loc,
                    "variant": v,
                    "ghi_mean": float(np.mean([r["ghi_mean"] for r in sel])),
                    "pv_cf": float(np.mean([r["pv_cf"] for r in sel])),
                    "cf_mae_vs_explorador": float(
                        np.mean(
                            [abs(r["pv_cf"] - ref[r["month"]]["pv_cf"]) for r in sel]
                        )
                    )
                    if ref
                    else float("nan"),
                    "t_p01": float(min(r["t_p01"] for r in sel)),
                    "t_p99": float(max(r["t_p99"] for r in sel)),
                    "t_min": float(min(r["t_min"] for r in sel)),
                    "t_max": float(max(r["t_max"] for r in sel)),
                }
            )
    return out


def daily_anomaly_correlation(
    times: Sequence[datetime], values: FloatArray, utc_offset: float = -4.0
) -> FloatArray:
    """Correlation matrix between locations of the daily-mean anomaly
    (daily mean minus the calendar-month mean) of an (hours, locations)
    series: the spatial coherence a shared weather year preserves."""
    t = np.array(times, dtype="datetime64[h]") + np.timedelta64(
        int(round(utc_offset)), "h"
    )
    day = t.astype("datetime64[D]")
    days, inv = np.unique(day, return_inverse=True)
    n_l = values.shape[1]
    daily = np.zeros((days.size, n_l))
    np.add.at(daily, inv, values)
    daily /= np.bincount(inv)[:, None]
    month = days.astype("datetime64[M]").astype(np.int64) % 12
    anom = daily.copy()
    for m in np.unique(month):
        anom[month == m] -= daily[month == m].mean(axis=0)
    return np.asarray(np.corrcoef(anom.T), dtype=float)
