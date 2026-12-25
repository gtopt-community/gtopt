# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Working day / holiday type of each day (``--day-types``).

``demand`` (default when the days have hourly demand)
    the type is deduced from the hourly demand (owner, 2026-12-19): each
    day is its 24-h profile of the case's total demand (sum of every
    ``Demand.lmax``, MW, local clock hours) divided by the mean hourly
    demand of the days classified, so a day's vector carries both its
    shape and its energy.  Two-means on these vectors with a fixed start
    -- the highest-energy day seeds the working days, the lowest-energy
    day the holidays; ties go to the earlier day and, in the assignment,
    to the working days -- so the result is deterministic.  The cluster
    with the lower mean daily energy is the holiday type.  Fallback to
    the calendar (reason logged) when the demand shows no weekly pattern:
    every day in one cluster, or a mean daily energy gap between the
    clusters below ``min_gap`` (3 %).
``calendar``
    Monday to Friday are working days unless the day is a holiday of the
    Chilean list (:mod:`gtopt_shared.cl_holidays`) or an extra date.

Both are always computed; the days where they disagree (a "sandwich"
day, a holiday eve, a holiday missing from the list) are reported with
their daily energy and distance to each cluster.
"""

from __future__ import annotations

import logging
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from datetime import date
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from gtopt_daily.calendar import DAY_HOLIDAY, DAY_WORKDAY, is_workday

logger = logging.getLogger(__name__)

DAY_TYPE_MODES = ("demand", "calendar")
#: Below this relative gap of mean daily energy there is no weekly pattern.
MIN_GAP = 0.03
_WEEKDAYS = ("Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun")


@dataclass
class DemandClusters:
    """Two-means result on the day profiles."""

    types: list[str]
    #: daily energy [MWh] and distance to the (working, holiday) centroids
    energy: list[float]
    dist: list[tuple[float, float]]
    gap: float


@dataclass
class DayTypes:
    """Day types of some days and how they were chosen."""

    dates: list[date]
    types: list[str]
    method: str
    reason: str = ""
    calendar: list[str] = field(default_factory=list)
    disagreements: list[dict[str, Any]] = field(default_factory=list)
    gap: float | None = None

    def of(self) -> dict[date, str]:
        """Date -> day type."""
        return dict(zip(self.dates, self.types, strict=True))

    def to_json(self) -> dict[str, Any]:
        """Report form."""
        return {
            "method": self.method,
            "reason": self.reason,
            "days": [
                {"date": d.isoformat(), "type": t, "calendar": c}
                for d, t, c in zip(self.dates, self.types, self.calendar, strict=True)
            ],
            "energy_gap": self.gap,
            "disagreements": self.disagreements,
        }


def cluster_days(
    profiles: np.ndarray, min_gap: float = MIN_GAP
) -> tuple[DemandClusters | None, str]:
    """Deterministic two-means of the day *profiles* (n_days x 24).

    Returns ``(None, reason)`` when the demand shows no weekly pattern.
    """
    x = np.asarray(profiles, dtype=float)
    if x.ndim != 2 or x.shape[0] < 2 or x.shape[1] != 24:
        return None, f"need >= 2 days of 24 hourly values, got {x.shape}"
    energy = x.sum(axis=1)
    scale = float(x.mean())
    if not np.isfinite(x).all() or scale <= 0.0:
        return None, "no positive demand"
    feat = x / scale
    hi, lo = int(np.argmax(energy)), int(np.argmin(energy))
    if hi == lo or energy[hi] == energy[lo]:
        return None, "every day has the same energy"
    cent = np.stack([feat[hi], feat[lo]])
    label = np.zeros(len(x), dtype=int)
    for _ in range(100):
        dist = np.linalg.norm(feat[:, None, :] - cent[None, :, :], axis=2)
        new = (dist[:, 1] < dist[:, 0]).astype(int)  # ties: working day
        if not (new == 0).any() or not (new == 1).any():
            return None, "every day falls in one demand cluster"
        cent = np.stack([feat[new == k].mean(axis=0) for k in (0, 1)])
        if (new == label).all():
            break
        label = new
    dist = np.linalg.norm(feat[:, None, :] - cent[None, :, :], axis=2)
    e = [float(energy[label == k].mean()) for k in (0, 1)]
    work = 0 if e[0] >= e[1] else 1
    gap = (e[work] - e[1 - work]) / e[work]
    if gap < min_gap:
        return None, f"no weekly pattern: energy gap {gap:.1%} < {min_gap:.0%}"
    types = [DAY_WORKDAY if k == work else DAY_HOLIDAY for k in label]
    d = [(float(r[work]), float(r[1 - work])) for r in dist]
    return DemandClusters(types, [float(v) for v in energy], d, float(gap)), ""


def classify_days(
    dates: Sequence[date],
    profiles: np.ndarray | None,
    holidays: Mapping[date, str],
    mode: str = "demand",
    min_gap: float = MIN_GAP,
) -> DayTypes:
    """Day types of *dates* by *mode*, with the calendar cross-check."""
    if mode not in DAY_TYPE_MODES:
        raise ValueError(f"day types {mode!r} not in {DAY_TYPE_MODES}")
    cal = [DAY_WORKDAY if is_workday(d, holidays) else DAY_HOLIDAY for d in dates]
    out = DayTypes(list(dates), list(cal), "calendar", calendar=cal)
    if mode == "calendar":
        out.reason = "--day-types calendar"
        return out
    if profiles is None:
        out.reason = "no hourly demand for these days: calendar"
        logger.info("day types: %s", out.reason)
        return out
    res, why = cluster_days(profiles, min_gap)
    if res is None:
        out.reason = f"{why}: calendar"
        logger.info("day types: %s", out.reason)
        return out
    out.types, out.method, out.gap = res.types, "demand", res.gap
    for k, d in enumerate(dates):
        if res.types[k] == cal[k]:
            continue
        row = {
            "date": d.isoformat(),
            "weekday": _WEEKDAYS[d.weekday()],
            "holiday": holidays.get(d, ""),
            "demand": res.types[k],
            "calendar": cal[k],
            "energy_mwh": round(res.energy[k], 3),
            "dist_workday": round(res.dist[k][0], 4),
            "dist_holiday": round(res.dist[k][1], 4),
        }
        out.disagreements.append(row)
        logger.info("day types: demand and calendar disagree: %s", row)
    return out


def block_demand(
    input_dir: Path, system: Mapping[str, Any], block_uids: Sequence[int]
) -> dict[int, float] | None:
    """Total ``Demand.lmax`` [MW] of each block in *block_uids*.

    ``lmax`` is a number or a ``Demand/<name>.parquet`` file (long layout,
    mean over scenarios).  None when there is no demand, a demand's lmax
    is of another kind (e.g. an inline list) or a block has no value.
    """
    wanted = {int(b) for b in block_uids}
    total = dict.fromkeys(wanted, 0.0)
    demands = list(system.get("demand_array", []))
    if not demands:
        return None
    tables: dict[str, pd.DataFrame] = {}
    for dem in demands:
        lmax = dem.get("lmax")
        if isinstance(lmax, (int, float)) and not isinstance(lmax, bool):
            for b in wanted:
                total[b] += float(lmax)
            continue
        if not isinstance(lmax, str):
            return None
        if lmax not in tables:
            path = input_dir / "Demand" / f"{lmax}.parquet"
            if not path.exists():
                return None
            tables[lmax] = pd.read_parquet(path)
        df = tables[lmax]
        sub = df[(df["uid"] == dem["uid"]) & df["block"].isin(wanted)]
        vals = sub.groupby("block")["value"].mean()
        if len(vals) != len(wanted):
            return None
        for b, v in vals.items():
            total[int(b)] += float(v)
    return total


def day_profiles(
    hour_blocks: Sequence[int], demand: Mapping[int, float] | None
) -> np.ndarray | None:
    """``(n_days, 24)`` profiles from the block uid of every hour."""
    if demand is None or len(hour_blocks) % 24:
        return None
    vals = np.array([demand[int(b)] for b in hour_blocks], dtype=float)
    return vals.reshape(-1, 24)
