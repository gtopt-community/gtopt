# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Time representation of a VAD study: peak day, typical days, years.

``opendss2gtopt --study vad`` sizes the feeder on ONE peak day (24
hourly blocks, one stage, objective USD/day): the losses and the energy
are valued on the peak day only and days with reverse flow are never
seen.  :func:`expand_time` turns that peak-day planning into

* ``typical``: one dimensioning year of ``N`` typical days, one stage
  per day.  The blocks keep their real 1 h step (``Stage.period_hours =
  24``, a periodic stage) but their DURATION is the weight ``w_d`` of
  the day in days/year: a block stands for ``w_d`` hours of the year,
  so energy, losses and every cost are valued over the weighted year
  (``sum_d 24 w_d = 8760 h``), the duals stay in USD/MWh, and the
  batteries close their cycle within each typical day (``daily_cycle``,
  real 1 h steps).  Capacity is charged per stage hour (annuity / 8760),
  so the objective is USD/year with the annuity per year.  The peak day
  is the FIRST stage: the capacity it needs is installed there and stays
  for the other days (gtopt expansion capacity never decreases), so the
  sizing is driven by the peak day while the energy sees every day.
* ``multiyear``: ``years`` dimensioning years, each with the typical
  days; the demand of year ``y`` (0-based) is the nominal demand times
  ``growth^((y+1)/years)`` (the horizon ends at the dimensioning
  demand), or ``(1+growth_rate)^(y+1)`` with an explicit yearly rate.
  Costs are discounted at the social rate per year: gtopt discounts a
  stage by ``(1+r)^(-t/8760)`` of its start hour ``t``; the stage
  ``discount_factor`` corrects that to ``(1+r)^(-y)`` for every day of
  year ``y``.  Capacity installed in year ``y`` stays for the later
  years and its annuity is paid from ``y`` to the horizon end.

Day profiles: a typical day scales the peak-day profile of each load
(its OpenDSS ``daily`` LoadShape, or the class shape of
:data:`opendss2gtopt.vad_decomp.LOAD_SHAPES`) by the day's ``load``
level and flattens it by ``flatten`` (0 = peak-day shape, 1 = flat at
the mean: weekend-like); PV profiles are scaled by ``pv``.  The default
day set (:data:`DEFAULT_DAYS`) is an ILLUSTRATIVE assumption (no
measured Chilean data): a peak day, winter and summer week and weekend
days, 365 days in all.  A CSV (``name,weight,load,flatten,pv``) gives
another set.
"""

from __future__ import annotations

import csv
import json
import math
from dataclasses import dataclass
from pathlib import Path
from typing import Any

TIME_MODES = ("peak", "typical", "multiyear")
HOURS_PER_YEAR = 8760.0


@dataclass(frozen=True)
class TypicalDay:
    """One representative day: weight [days/yr] and profile modifiers."""

    name: str
    weight: float
    load: float = 1.0
    flatten: float = 0.0
    pv: float = 1.0
    # Measured day profiles per customer class, normalised to the class's
    # ANNUAL peak (vad_days): they replace the load/flatten scaling for
    # the loads of that class.
    profiles: tuple[tuple[str, tuple[float, ...]], ...] = ()

    def profile(self, cls: str | None) -> tuple[float, ...] | None:
        """The measured 24 h profile of class *cls* (``None``: none)."""
        for name, prof in self.profiles:
            if name == cls:
                return prof
        return None


DEFAULT_DAYS: tuple[TypicalDay, ...] = (
    TypicalDay("peak", 10.0, 1.00, 0.0, 0.80),
    TypicalDay("winter_wd", 85.0, 0.88, 0.0, 0.55),
    TypicalDay("winter_we", 35.0, 0.72, 0.5, 0.55),
    TypicalDay("summer_wd", 165.0, 0.78, 0.0, 1.00),
    TypicalDay("summer_we", 70.0, 0.62, 0.5, 1.00),
)


def load_days_json(path: str | Path) -> list[TypicalDay]:
    """Typical days written by :mod:`opendss2gtopt.vad_days` (JSON)."""
    data = json.loads(Path(path).read_text(encoding="utf-8"))
    days = [
        TypicalDay(
            name=str(d["name"]),
            weight=float(d["weight"]),
            load=float(d.get("load", 1.0)),
            flatten=float(d.get("flatten", 0.0)),
            pv=float(d.get("pv", 1.0)),
            profiles=tuple(
                (str(k), tuple(float(v) for v in vals))
                for k, vals in sorted(d.get("profiles", {}).items())
            ),
        )
        for d in data["days"]
    ]
    if not days:
        raise ValueError(f"{path}: no typical days")
    for d in days:
        for cls, prof in d.profiles:
            if len(prof) != 24:
                raise ValueError(
                    f"{path}: day '{d.name}' class '{cls}' needs 24 values"
                )
    return days


def load_days_csv(path: str | Path) -> list[TypicalDay]:
    """Typical days from a CSV ``name,weight[,load,flatten,pv]`` (or the
    JSON of :mod:`opendss2gtopt.vad_days`, by its ``.json`` suffix)."""
    if str(path).lower().endswith(".json"):
        return load_days_json(path)
    days: list[TypicalDay] = []
    with open(path, encoding="utf-8", newline="") as fh:
        for row in csv.DictReader(fh):
            days.append(
                TypicalDay(
                    name=row["name"].strip(),
                    weight=float(row["weight"]),
                    load=float(row.get("load") or 1.0),
                    flatten=float(row.get("flatten") or 0.0),
                    pv=float(row.get("pv") or 1.0),
                )
            )
    if not days:
        raise ValueError(f"{path}: no typical days")
    return days


def load_shapes_csv(path: str | Path) -> dict[str, tuple[float, ...]]:
    """Customer-class 24 h shapes from a CSV ``class,h1,...,h24`` (peak 1)."""
    out: dict[str, tuple[float, ...]] = {}
    with open(path, encoding="utf-8", newline="") as fh:
        for row in csv.reader(fh):
            if (
                not row
                or row[0].strip().lower() in ("class", "")
                or row[0].startswith("#")
            ):
                continue
            vals = tuple(float(v) for v in row[1:])
            if len(vals) != 24:
                raise ValueError(f"{path}: class '{row[0]}' has {len(vals)} values")
            peak = max(vals)
            if peak <= 0.0:
                raise ValueError(f"{path}: class '{row[0]}' has no positive value")
            out[row[0].strip()] = tuple(v / peak for v in vals)
    return out


def year_levels(years: int, growth: float, growth_rate: float | None) -> list[float]:
    """Demand level of each horizon year relative to the nominal demand."""
    if years < 1:
        raise ValueError("years must be >= 1")
    if growth_rate is not None:
        return [(1.0 + growth_rate) ** (y + 1) for y in range(years)]
    return [growth ** ((y + 1) / years) for y in range(years)]


def _day_row(
    row: list[float], day: TypicalDay, level: float, cls: str | None = None
) -> list[float]:
    prof = day.profile(cls)
    if prof is not None:
        peak = max(row, default=0.0)
        return [round(level * peak * v, 9) for v in prof]
    mean = sum(row) / len(row)
    f = day.flatten
    return [round(level * day.load * ((1.0 - f) * v + f * mean), 9) for v in row]


def _day_peak(day: TypicalDay, cls: str | None) -> float:
    prof = day.profile(cls)
    return max(prof) if prof is not None else day.load


def expand_time(
    planning: dict[str, Any],
    days: list[TypicalDay] | tuple[TypicalDay, ...] = DEFAULT_DAYS,
    *,
    levels: list[float] | None = None,
    cls: str | None = None,
) -> dict[str, Any]:
    """Peak-day planning -> typical days x years (in place; see module doc).

    *levels* is the demand level per year relative to the planning's
    current ``lmax`` (default ``[1.0]``: one year, the typical-day mode).
    *cls* is the customer class of the loads: a day with a measured
    profile of that class (:mod:`opendss2gtopt.vad_days`) gives every
    load ``peak x profile`` instead of the scaled peak-day shape.
    """
    sim = planning["simulation"]
    blocks = sim["block_array"]
    if len(blocks) != 24 or len(sim.get("stage_array", [])) != 1:
        raise ValueError("expand_time needs the 24-block, one-stage peak-day case")
    if not days:
        raise ValueError("no typical days")
    levels = levels or [1.0]
    total = sum(d.weight for d in days)
    if abs(total - 365.0) > 1e-6:
        raise ValueError(f"typical-day weights sum to {total} days, not 365")
    # peak day first: its stage installs the capacity the others inherit
    order = sorted(days, key=lambda d: -_day_peak(d, cls))
    rate = float(sim.get("annual_discount_rate", 0.0) or 0.0)
    new_blocks: list[dict[str, Any]] = []
    stages: list[dict[str, Any]] = []
    t0 = 0.0
    for y in range(len(levels)):
        for d in order:
            first = len(new_blocks)
            for _ in range(24):
                new_blocks.append({"uid": len(new_blocks) + 1, "duration": d.weight})
            corr = (1.0 + rate) ** (t0 / HOURS_PER_YEAR - y) if rate else 1.0
            stage: dict[str, Any] = {
                "uid": len(stages) + 1,
                "name": f"y{y + 1}_{d.name}" if len(levels) > 1 else d.name,
                "first_block": first,
                "count_block": 24,
                "active": 1,
                "period_hours": 24.0,
                "chronological": True,
            }
            if not math.isclose(corr, 1.0, rel_tol=0.0, abs_tol=1e-12):
                stage["discount_factor"] = corr
            stages.append(stage)
            t0 += 24.0 * d.weight
    sim["block_array"] = new_blocks
    sim["stage_array"] = stages
    system = planning["system"]
    seq = [(lv, d) for lv in levels for d in order]
    for dem in system.get("demand_array", []):
        lmax = dem.get("lmax")
        if isinstance(lmax, list):
            row = [float(v) for v in lmax[0]]
            dem["lmax"] = [_day_row(row, d, lv, cls) for lv, d in seq]
        elif lmax is not None:
            dem["lmax"] = [[round(float(lmax) * lv * d.load, 9)] * 24 for lv, d in seq]
    for prof in system.get("generator_profile_array", []):
        row = [float(v) for v in prof["profile"][0][0]]
        prof["profile"] = [[[round(v * d.pv, 9) for v in row] for _, d in seq]]
    return planning


def stage_years(planning: dict[str, Any]) -> list[int]:
    """0-based horizon year of each stage (from the ``y<N>_`` stage names)."""
    out = []
    for st in planning["simulation"]["stage_array"]:
        name = str(st.get("name", ""))
        if name.startswith("y") and "_" in name and name[1 : name.index("_")].isdigit():
            out.append(int(name[1 : name.index("_")]) - 1)
        else:
            out.append(0)
    return out
