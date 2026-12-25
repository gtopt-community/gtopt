# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""True hour-of-day shapes for the typical days of the ``months`` layout.

PLP gives every schedule on 5 hour bands (0-3, 3-6, 6-11, 11-20, 20-24 h,
local clock).  Copied onto 2-hour blocks they are false detail: solar at
19 h equal to solar at 13 h, a flat demand from 11 to 20 h.  This module
rewrites the later stages of the resampled base files, unit by unit, with
an hourly profile ``p[0..23]`` of the stage's typical day, averaged on the
stage's blocks.  PLP's energy per unit and stage is preserved:

solar (``type`` = ``solar``)
    PLP supplies only the energy of the DAY.  Shape = clear-sky output,
    the mean of a horizontal single-axis tracker and a fixed 20 degree
    plane, at two sites (north and centre of the SEN), for the sun of
    every date of the stage on the local clock (``America/Santiago``, so
    daylight saving moves it as in the PLP and the PCP); zero at night.
    A profile above the installed ``capacity`` is clipped and its energy
    moved to the other daylight hours.
wind (``type`` = ``wind``)
    PLP's band means are real information (night / day wind): each band
    keeps its energy and the steps become the smoothest circular profile
    with those band means, inside [0, capacity].
demand
    Each band keeps its energy too (so the day does): PLP's band means
    are averages of CEN's own hourly profiles.  Inside the bands the
    shape is, in this order: those profiles (``Demanda-R/-L/-LD`` and
    ``Consumo`` sheets of the ``IPLP*.xlsm`` workbook next to the PLP
    files: per bar, month and day type), the hour-of-day load of the PCP
    week, the smooth profile.  With the workbook the evening peak is the
    operator's own; scaling a day shape to the day energy alone would
    discard the band energies.

A stage of the working days or of the holidays of a span (``--month-days
workday_holiday``) sees the sun and the PLP values of its own dates.  Its
demand has the shape and the level of its day type; the band energies of
PLP hold for the two stages together, since PLP averages both.

Clock: hour h (0..23) is [h, h+1); ``indhor.csv`` counts hours ending
(1..24), :mod:`gtopt_daily.base` converts them.
"""

from __future__ import annotations

import logging
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field, replace
from datetime import date, datetime, timedelta, timezone
from functools import lru_cache
from pathlib import Path
from typing import Any
from zoneinfo import ZoneInfo

import numpy as np
import numpy.typing as npt
import openpyxl
import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_shared.cl_holidays import chile_holidays
from gtopt_shared.dataframe import int32_table
from gtopt_weather._pv import SimplePV, sun_position, surface

from gtopt_daily.base import BaseCase
from gtopt_daily.calendar import (
    DAY_HOLIDAY,
    DAY_WORKDAY,
    Layout,
    NewStage,
    is_workday,
)

_LOG = logging.getLogger(__name__)

FloatArray = npt.NDArray[np.float64]

#: ``--month-shapes``: hourly shapes, or the PLP bands as they are.
MONTH_SHAPE_MODES = ("hourly", "plp")
TIME_ZONE = ZoneInfo("America/Santiago")
#: (latitude, longitude) of the two solar reference sites: the Antofagasta
#: desert and Santiago, the two ends of most of the SEN's PV capacity.
SOLAR_SITES = ((-22.8, -69.5), (-33.45, -70.7))
SOLAR_MOUNTS = (SimplePV(), SimplePV(tracking="fixed", tilt=20.0))
_STEP_MIN = 10

_MONTHS_ES = (
    "ENERO",
    "FEBRERO",
    "MARZO",
    "ABRIL",
    "MAYO",
    "JUNIO",
    "JULIO",
    "AGOSTO",
    "SEPTIEMBRE",
    "OCTUBRE",
    "NOVIEMBRE",
    "DICIEMBRE",
)
#: Day types of the workbook: Sunday / holiday, Monday, Saturday, Tue-Fri.
_DAY_TYPES = ("DO", "LU", "SA", "TR")
_CATEGORIES = ("R", "L", "LD")


# ── solar ────────────────────────────────────────────────────────────────


@lru_cache(maxsize=None)
def solar_day_shape(day: date) -> tuple[float, ...]:
    """Clear-sky PV output of *day* per local clock hour, sum 1.

    Direct normal irradiance ``E0 * 0.7 ** (AM ** 0.678)`` (Meinel) plus
    10 % diffuse, plane of array of :data:`SOLAR_MOUNTS`, inverter clip at
    the DC/AC ratio; the mean of the sites and mounts, each with sum 1.
    """
    start = datetime(day.year, day.month, day.day, tzinfo=TIME_ZONE)
    end = datetime.fromordinal(day.toordinal() + 1).replace(tzinfo=TIME_ZONE)
    t0, t1 = (x.astimezone(timezone.utc) for x in (start, end))
    step = timedelta(minutes=_STEP_MIN)
    utc = [t0 + k * step for k in range(int((t1 - t0) / step))]
    hour = np.array([t.astimezone(TIME_ZONE).hour for t in utc])
    naive = [t.replace(tzinfo=None) for t in utc]
    out = np.zeros(24)
    for lat, lon in SOLAR_SITES:
        cosz, az, e0 = sun_position(naive, lat, lon, _STEP_MIN / 2)
        up = cosz > 0.0
        mass = 1.0 / np.maximum(cosz, 0.03)
        dni = np.where(up, e0 * 0.7 ** (mass**0.678), 0.0)
        for opt in SOLAR_MOUNTS:
            cos_aoi, _ = surface(opt, lat, cosz, az)
            ac = np.minimum(opt.dc_ac_ratio * dni * (cos_aoi + 0.1) / 1000.0, 1.0)
            per_hour = np.bincount(hour, weights=ac * up, minlength=24)
            out += per_hour / per_hour.sum()
    out /= out.sum()
    return tuple(float(v) for v in out)


def solar_shape(days: Sequence[date]) -> FloatArray:
    """Mean of :func:`solar_day_shape` over *days* (sum 1)."""
    return np.mean([solar_day_shape(d) for d in days], axis=0)


def fill_to_energy(
    shape: FloatArray, energy: float, cap: float | None
) -> tuple[FloatArray, float]:
    """``min(k * shape, cap)`` with sum *energy*; ``(profile, clipped)``.

    *clipped* = the energy of ``energy * shape`` above the cap, moved to
    the hours below it.  More energy than the cap holds in the hours of
    the shape is an error of the data: the profile stays at the cap there
    and its sum is below *energy* (the caller reports it).
    """
    raw = shape * (energy / shape.sum())
    if cap is None or raw.max() <= cap:
        return raw, 0.0
    clipped = float(np.maximum(raw - cap, 0.0).sum())
    prof = np.minimum(raw, cap)
    lit = shape > 0
    for _ in range(24):
        free = lit & (prof < cap)
        missing = energy - prof.sum()
        if missing <= 1e-12 * energy or not free.any():
            break
        prof[free] *= 1.0 + missing / prof[free].sum()
        prof = np.minimum(prof, cap)
    return prof, clipped


# ── band-preserving profiles ─────────────────────────────────────────────


def _band_matrix(bands: Sequence[int]) -> tuple[FloatArray, npt.NDArray[np.int64]]:
    """Band-mean matrix (n_bands x 24) and the band index of every hour."""
    _, idx = np.unique(np.asarray(bands), return_inverse=True)
    mat = np.zeros((int(idx.max()) + 1, 24))
    mat[idx, np.arange(24)] = 1.0
    return mat / mat.sum(axis=1, keepdims=True), idx


def _smooth_fixed(
    mean: FloatArray, level: FloatArray, fixed: Mapping[int, float]
) -> FloatArray:
    """Smoothest circular profile with band means *level* and *fixed* hours.

    Minimises the squared second differences (KKT system, least-norm
    multipliers: a band whose hours are all fixed is redundant).
    """
    eye = np.eye(24)
    d2 = np.roll(eye, 1, 0) + np.roll(eye, -1, 0) - 2.0 * eye
    rows = np.vstack([mean, eye[list(fixed)]])
    n = rows.shape[0]
    kkt = np.block([[d2.T @ d2, rows.T], [rows, np.zeros((n, n))]])
    rhs = np.concatenate([np.zeros(24), level, list(fixed.values())])
    return np.linalg.lstsq(kkt, rhs, rcond=None)[0][:24]


def smooth_bands(
    steps: FloatArray, bands: Sequence[int], cap: float | None = None
) -> FloatArray:
    """Smoothest hourly profile with the band means of *steps*, in [0, cap].

    The hours that leave the bounds are pinned to them and the rest solved
    again; where the band means then cannot be met, the profile is the
    unbounded one drawn back towards the steps just enough.
    """
    mean, idx = _band_matrix(bands)
    level = mean @ steps
    scale = float(level.max())
    if scale <= 0.0:
        return level[idx]
    top = np.inf if cap is None else max(cap, scale)
    tol = 1e-9 * scale
    free = prof = _smooth_fixed(mean, level, {})
    fixed: dict[int, float] = {}
    for _ in range(24):
        out = {int(h): 0.0 for h in np.flatnonzero(prof < -tol)}
        out |= {int(h): top for h in np.flatnonzero(prof > top + tol)}
        if not out:
            break
        fixed |= out
        prof = _smooth_fixed(mean, level, fixed)
    prof = np.clip(prof, 0.0, top)
    err = level - mean @ prof
    if np.abs(err).max() <= 1e-6 * scale:
        # what the solver's round-off left, spread pro rata (exact means)
        have = mean @ prof
        return (
            prof * np.where(have > 0, level / np.where(have > 0, have, 1.0), 1.0)[idx]
        )
    base = level[idx]
    delta = free - base
    room = np.where(delta < 0, base, top - base)
    move = np.abs(delta) > tol
    theta = min(1.0, float((room[move] / np.abs(delta[move])).min()))
    return base + theta * delta


def shape_in_bands(
    steps: FloatArray,
    bands: Sequence[int],
    shape: FloatArray,
    own: FloatArray | None = None,
) -> tuple[FloatArray, float]:
    """*shape* scaled band by band to the band means of *steps*.

    With *own* (the shape of some of the days, *shape* being that of all
    of them) the factors of *shape* scale *own*.

    Returns the profile and the largest band-mean difference [MW] between
    *shape* and *steps* (0 = the shape is PLP's own hourly load).
    """
    mean, idx = _band_matrix(bands)
    have, want = mean @ shape, mean @ steps
    prof = shape if own is None else own
    return prof * (want / have)[idx], float(np.abs(want - have).max())


# ── CEN's hourly demand profiles (PLP workbook) ──────────────────────────


@dataclass
class DemandWorkbook:
    """Hourly demand profiles of the PLP workbook.

    ``profile[cat][node]`` is ``(month, day type, hour)`` [MW];
    ``weeks`` = ``(first, last, {cat: GWh})``.
    """

    path: Path
    profile: dict[str, dict[str, FloatArray]]
    weeks: list[tuple[date, date, dict[str, float]]]
    holidays: set[date]
    _scale: dict[tuple[date, str], float] = field(default_factory=dict)

    def day_type(self, d: date) -> int:
        """Index in ``_DAY_TYPES`` of date *d*."""
        if d in self.holidays or d.weekday() == 6:
            return 0
        return {5: 2, 0: 1}.get(d.weekday(), 3)

    def _factor(self, week: tuple[date, date, dict[str, float]], cat: str) -> float:
        key = (week[0], cat)
        if key not in self._scale:
            total = sum(self.profile[cat].values(), np.zeros((12, 4, 24)))
            n = (week[1] - week[0]).days + 1
            days = [week[0] + timedelta(days=k) for k in range(n)]
            mwh = sum(float(total[d.month - 1, self.day_type(d)].sum()) for d in days)
            self._scale[key] = week[2][cat] * 1000.0 / mwh if mwh > 0 else 0.0
        return self._scale[key]

    def typical_day(self, days: Sequence[date]) -> dict[str, FloatArray]:
        """Mean hourly load [MW] of every node over *days*; {} = no data."""
        weight: dict[tuple[str, int, int], float] = {}
        for d in days:
            week = next((w for w in self.weeks if w[0] <= d <= w[1]), None)
            if week is None:
                return {}
            for cat in self.profile:
                key = (cat, d.month - 1, self.day_type(d))
                weight[key] = weight.get(key, 0.0) + self._factor(week, cat)
        out: dict[str, FloatArray] = {}
        for (cat, m, k), w in weight.items():
            for node, prof in self.profile[cat].items():
                out[node] = out.get(node, np.zeros(24)) + prof[m, k] * (w / len(days))
        return out


def _workbook_profiles(rows: Sequence[Sequence[Any]]) -> dict[str, FloatArray]:
    """``{node: (12, 4, 24)}`` of a ``Demanda-*`` sheet."""
    cols: dict[tuple[int, int], int] = {}
    month = None
    for j, (top, head) in enumerate(zip(rows[4], rows[5])):
        if top:
            month = str(top).strip().upper()
        if head in _DAY_TYPES and month in _MONTHS_ES:
            cols.setdefault((_MONTHS_ES.index(month), _DAY_TYPES.index(head)), j)
    out: dict[str, FloatArray] = {}
    node = None
    for r in rows[6:]:
        if r[0]:
            node = str(r[0]).strip()
        hour = r[1]
        if node is None or not isinstance(hour, (int, float)) or not 1 <= hour <= 24:
            continue
        prof = out.setdefault(node, np.zeros((12, 4, 24)))
        for (m, k), j in cols.items():
            if isinstance(r[j], (int, float)):
                prof[m, k, int(hour) - 1] = float(r[j])
    return out


def read_demand_workbook(path: Path) -> DemandWorkbook:
    """Read the demand sheets of CEN's ``IPLP<date>_*.xlsm``."""
    wb = openpyxl.load_workbook(path, read_only=True, data_only=True)
    try:
        sheets = {
            n: [tuple(r) for r in wb[n].iter_rows(values_only=True)]
            for n in ("Consumo", *(f"Demanda-{c}" for c in _CATEGORIES))
        }
    except KeyError as exc:
        raise ValueError(f"{path}: not a PLP demand workbook: {exc}") from None
    finally:
        wb.close()
    weeks, holidays = [], set()
    for r in sheets["Consumo"][4:]:
        if len(r) > 10 and isinstance(r[10], datetime):
            holidays.add(r[10].date())
        if isinstance(r[3], datetime) and isinstance(r[4], datetime):
            gwh = {c: float(r[6 + k] or 0.0) for k, c in enumerate(_CATEGORIES)}
            weeks.append((r[3].date(), r[4].date(), gwh))
    prof = {c: _workbook_profiles(sheets[f"Demanda-{c}"]) for c in _CATEGORIES}
    return DemandWorkbook(path, prof, weeks, holidays)


def find_demand_workbook(plp_dir: Path | None) -> Path | None:
    """The one ``IPLP*.xlsm`` / ``.xlsx`` of the PLP input directory."""
    if plp_dir is None or not plp_dir.is_dir():
        return None
    found = sorted(p for p in plp_dir.glob("IPLP*.xls[mx]") if p.is_file())
    return found[0] if len(found) == 1 else None


def pcp_day_shape(
    pcp: Mapping[str, Any] | None, first: date | None = None
) -> dict[str | None, FloatArray]:
    """Hour-of-day mean of the PCP week's total load (inline schedules).

    Key None = every day; with the *first* date, also the working days and
    the holidays (``calendar.DAY_WORKDAY`` / ``DAY_HOLIDAY``).
    """
    total: FloatArray | None = None
    for d in (pcp or {}).get("system", {}).get("demand_array", []):
        v = d.get("lmax")
        if not isinstance(v, list):
            continue
        flat = [x for row in v for x in (row if isinstance(row, list) else [row])]
        if len(flat) % 24 or not flat:
            continue
        arr = np.asarray(flat, dtype=float)
        if total is not None and len(total) != len(arr):
            continue
        total = arr if total is None else total + arr
    if total is None:
        return {}
    days = total.reshape(-1, 24)
    out: dict[str | None, FloatArray] = {None: days.mean(axis=0)}
    if first is not None:
        dates = [first + timedelta(days=k) for k in range(len(days))]
        free = chile_holidays(dates[0], dates[-1])
        work = np.array([is_workday(d, free) for d in dates])
        for kind, sel in ((DAY_WORKDAY, work), (DAY_HOLIDAY, ~work)):
            if sel.any():
                out[kind] = days[sel].mean(axis=0)
    return out


# ── the rewrite ──────────────────────────────────────────────────────────


@dataclass
class DemandShapes:
    """Sources of the within-band demand shape, best first."""

    workbook: DemandWorkbook | None = None
    #: day type (None = every day) -> hour-of-day load of the PCP week
    pcp: dict[str | None, FloatArray] = field(default_factory=dict)


@dataclass
class _Stage:
    """A later stage: its hours, dates and the PLP band of every clock hour."""

    uid: int
    blocks: list[int]
    cells: list[npt.NDArray[np.int64]]
    #: base-block hour counts per clock hour, / days (n_base_blocks x 24)
    weights: FloatArray
    dates: list[date]
    bands: tuple[int, ...] | None
    day_type: str | None = None
    #: the whole span of a typical day of some of its days
    span: _Stage | None = None

    def on_blocks(self, prof: FloatArray) -> list[float]:
        """Mean of the hourly profile on every block."""
        return [float(prof[c].mean()) for c in self.cells]


def _stage_view(
    base: BaseCase, layout: Layout, s_idx: int, st: NewStage, first_block: int
) -> _Stage:
    hours = np.sort(np.concatenate([np.asarray(b) for b in st.blocks]))
    off = (hours + layout.origin.hour) % 24
    n_days = len(hours) // 24
    weights = np.zeros((len(base.simulation["block_array"]), 24))
    np.add.at(weights, (base.hour_block[hours], off), 1.0 / n_days)
    pos = base.hour_position[hours]
    bands = [sorted(set(pos[off == h].tolist())) for h in range(24)]
    one = tuple(b[0] for b in bands) if all(len(b) == 1 for b in bands) else None
    return _Stage(
        uid=s_idx + 1,
        blocks=[first_block + k for k in range(len(st.blocks))],
        cells=[np.unique((np.asarray(b) + layout.origin.hour) % 24) for b in st.blocks],
        weights=weights,
        dates=[(layout.origin + timedelta(hours=int(h))).date() for h in hours[::24]],
        bands=one,
        day_type=st.day_type,
    )


def _later_stages(base: BaseCase, layout: Layout) -> list[_Stage]:
    out, uid = [], 1
    for s_idx, st in enumerate(layout.stages):
        if st.phase > 0:
            view = _stage_view(base, layout, s_idx, st, uid)
            if st.day_type is not None:
                hours = [
                    h
                    for o in layout.stages
                    if o.phase == st.phase
                    for b in o.blocks
                    for h in b
                ]
                span = replace(st, blocks=(tuple(hours),))
                view.span = _stage_view(base, layout, s_idx, span, uid)
            out.append(view)
        uid += len(st.blocks)
    return out


@dataclass
class _ClassReport:
    """What one element class got (energies in MWh)."""

    units: set[int] = field(default_factory=set)
    kept_bands: int = 0
    max_energy_error: float = 0.0
    clipped_mwh: float = 0.0
    #: bars whose workbook profile is not PLP's load, and by how much [MW]
    sources: dict[str, set[int]] = field(default_factory=dict)
    max_band_diff_mw: float = 0.0
    #: units with more PLP energy than their capacity holds in daylight
    short: dict[str, float] = field(default_factory=dict)
    before: dict[int, FloatArray] = field(default_factory=dict)
    after: dict[int, FloatArray] = field(default_factory=dict)

    def to_json(self, names: Mapping[int, str]) -> dict[str, Any]:
        """Report form: totals and the hourly MW of every stage."""
        return {
            "units": len(self.units),
            "unit_stages_on_plp_bands": self.kept_bands,
            "max_relative_energy_error": self.max_energy_error,
            "clipped_at_capacity_mwh": round(self.clipped_mwh, 3),
            "energy_above_capacity_lost_mwh": {
                k: round(v, 1) for k, v in sorted(self.short.items())
            },
            "units_by_source": {k: len(v) for k, v in sorted(self.sources.items())},
            "max_workbook_band_difference_mw": round(self.max_band_diff_mw, 4),
            "stages": {
                names[s]: {
                    "plp_mw": [round(float(v), 2) for v in self.before[s]],
                    "mw": [round(float(v), 2) for v in self.after[s]],
                }
                for s in sorted(self.before)
            },
        }


def _capacity(elem: Mapping[str, Any]) -> float | None:
    cap = elem.get("capacity")
    if isinstance(cap, (int, float)) and not isinstance(cap, bool) and cap > 0:
        return float(cap)
    return None


def _demand_profile(
    steps: FloatArray,
    st: _Stage,
    load: tuple[FloatArray | None, FloatArray | None],
    src: DemandShapes,
) -> tuple[FloatArray, str, float]:
    """``(profile, source, band difference)`` from the best source at hand.

    *steps* are the PLP values of the span of *st*, *load* the workbook
    profiles of the span and of the days of *st*.
    """
    bands = (st.span or st).bands or ()
    whole, own = load
    if whole is not None and own is not None and (whole > 0).all():
        prof, diff = shape_in_bands(steps, bands, whole, own)
        return prof, "workbook", diff
    total = src.pcp.get(None)
    if total is not None and (total > 0).all():
        part = src.pcp.get(st.day_type, total)
        if st.span is not None:
            # the day types weighed as in the span, not as in the PCP week
            n, m = len(st.dates), len(st.span.dates)
            other = DAY_HOLIDAY if st.day_type == DAY_WORKDAY else DAY_WORKDAY
            total = (n * part + (m - n) * src.pcp.get(other, total)) / m
        return shape_in_bands(steps, bands, total, part)[0], "pcp_week", 0.0
    return smooth_bands(steps, bands), "smooth", 0.0


def _shape_file(
    base: BaseCase,
    rel: str,
    kinds: Mapping[int, str],
    stages: Sequence[_Stage],
    out_dir: Path,
    demand: DemandShapes,
) -> dict[str, _ClassReport]:
    """Rewrite the later stages of one block schedule of the output."""
    # pylint: disable=too-many-locals,too-many-arguments,too-many-positional-arguments
    src, dst = base.input_directory / rel, out_dir / rel
    if not kinds or not src.is_file() or not dst.is_file():
        return {}
    df = pq.read_table(src).to_pandas()
    if not {"block", "uid", "value"} <= set(df.columns):
        return {}
    keys = ["scenario", "uid"] if "scenario" in df.columns else ["uid"]
    df = df[df["uid"].isin(kinds)]
    pos = {u: i for i, u in enumerate(base.block_uids())}
    elems = {
        int(e["uid"]): e for e in base.system[f"{rel.split('/', 1)[0].lower()}_array"]
    }
    buses = {int(b["uid"]): str(b["name"]) for b in base.system.get("bus_array", [])}
    book = demand.workbook
    typical = []
    for st in stages:
        own = book.typical_day(st.dates) if book else {}
        whole = book.typical_day(st.span.dates) if book and st.span else own
        typical.append((whole, own))
    reps: dict[str, _ClassReport] = {}
    new: dict[tuple[int, ...], float] = {}
    for key, sub in df.groupby(keys, sort=True):
        ident = tuple(int(k) for k in (key if isinstance(key, tuple) else (key,)))
        uid = ident[-1]
        vals = np.full(len(pos), np.nan)
        vals[sub["block"].map(pos).to_numpy()] = sub["value"].to_numpy(dtype=float)
        have = ~np.isnan(vals)
        rep = reps.setdefault(kinds[uid], _ClassReport())
        elem = elems[uid]
        cap = _capacity(elem)
        bus = elem.get("bus")
        bus = buses.get(bus, "") if isinstance(bus, int) else str(bus)
        rep.units.add(uid)
        for st, (whole, own) in zip(stages, typical, strict=True):
            covered = st.weights[have].sum(axis=0)
            if (covered < 1.0 - 1e-9).any():
                rep.kept_bands += 1  # hours without a row: nothing to shape
                continue
            steps = np.nan_to_num(vals) @ st.weights
            energy = float(steps.sum())
            if energy <= 0.0:
                continue
            top = None if cap is None else max(cap, float(steps.max()))
            if kinds[uid] == "solar":
                prof, cut = fill_to_energy(solar_shape(st.dates), energy, cap)
                rep.clipped_mwh += cut * len(st.dates)
                short = energy - float(prof.sum())
                if short > 1e-9 * energy:
                    name = str(elem.get("name", uid))
                    lost = short * len(st.dates)
                    rep.short[name] = rep.short.get(name, 0.0) + lost
                    energy -= short
            elif st.bands is None:
                rep.kept_bands += 1
                prof = steps
            elif kinds[uid] == "wind":
                prof = smooth_bands(steps, st.bands, top)
            else:
                if st.span is not None:
                    steps = np.nan_to_num(vals) @ st.span.weights
                prof, how, diff = _demand_profile(
                    steps, st, (whole.get(bus), own.get(bus)), demand
                )
                if st.span is not None:
                    energy = float(prof.sum())  # PLP's holds for the span
                rep.sources.setdefault(how, set()).add(uid)
                rep.max_band_diff_mw = max(rep.max_band_diff_mw, diff)
            values = st.on_blocks(prof)
            got = sum(v * len(c) for v, c in zip(values, st.cells, strict=True))
            if energy > 0.0:  # 0: a load that rests on the days of its type
                error = abs(got - energy) / energy
                rep.max_energy_error = max(rep.max_energy_error, error)
            rep.before[st.uid] = rep.before.get(st.uid, np.zeros(24)) + steps
            rep.after[st.uid] = rep.after.get(st.uid, np.zeros(24)) + prof
            for b, v in zip(st.blocks, values, strict=True):
                new[ident + (b,)] = v
    if new:
        table = pq.read_table(dst)
        cur = table.to_pandas()
        idx = pd.MultiIndex.from_frame(cur[[*keys, "block"]])
        hit = pd.Series(new).reindex(idx).to_numpy(dtype=float)
        cur["value"] = np.where(np.isnan(hit), cur["value"].to_numpy(float), hit)
        out = pa.Table.from_pandas(cur, schema=table.schema, preserve_index=False)
        pq.write_table(int32_table(out), dst, compression="zstd")
    return reps


def apply_month_shapes(
    base: BaseCase,
    layout: Layout,
    out_dir: Path,
    plp_dir: Path | None = None,
    pcp: Mapping[str, Any] | None = None,
) -> dict[str, Any]:
    """Shape solar, wind and demand of every stage after the PCP week.

    Works on the resampled base files of *out_dir* (before the PCP base is
    applied, which splits and maps them).  Returns the report section.
    """
    stages = _later_stages(base, layout)
    path = find_demand_workbook(plp_dir)
    demand = DemandShapes(
        workbook=read_demand_workbook(path) if path else None,
        pcp=pcp_day_shape(pcp, layout.day),
    )
    gens = {
        int(g["uid"]): str(g["type"])
        for g in base.system.get("generator_array", [])
        if g.get("type") in ("solar", "wind")
    }
    loads = {int(d["uid"]): "demand" for d in base.system.get("demand_array", [])}
    reps = {
        **_shape_file(base, "Generator/pmax.parquet", gens, stages, out_dir, demand),
        **_shape_file(base, "Demand/lmax.parquet", loads, stages, out_dir, demand),
    }
    names = {k + 1: st.label for k, st in enumerate(layout.stages)}
    source = f"workbook {path.name}" if path else "PCP week"
    if path is None and not demand.pcp:
        source = "smoothed PLP bands"
    for kind, rep in reps.items():
        if rep.short:
            _LOG.warning(
                "%s: PLP energy above what the capacity holds in daylight, lost [MWh]: %s",
                kind,
                {k: round(v) for k, v in rep.short.items()},
            )
    return {
        "demand_shape": source,
        **{k: r.to_json(names) for k, r in sorted(reps.items())},
    }
