"""AEMO ISP PLEXOS model → gtopt **dispatch window** (prototype).

AEMO publishes the Integrated System Plan (ISP) capacity-outlook model
as one PLEXOS XML per scenario plus trace archives.  This module builds
a chronological, hourly gtopt dispatch case for a short window (default
one week) of one scenario, using the fleet that exists on the first day
of the window:

* Buses: the ISP sub-regions (PLEXOS ``Node``).
* Lines: the notional inter-sub-regional flow paths (``Line`` Max/Min
  Flow, timesliced + dated), as a transport model (no Kirchhoff, no
  losses).
* Generators: every ``Generator`` with ``Units > 0`` on the start day;
  hourly ``pmax = Units × Rating (trace or timesliced value, else Max
  Capacity) × (1 − Aux Incr)``; ``gcost = Heat Rate × Fuel Price +
  VO&M`` (legacy) or VO&M + ``fuel`` / ``heat_rate``.  Load-subtracter
  pseudo generators (used only for PLEXOS LDC fitting) are skipped.
* Batteries: every ``Battery`` with ``Units > 0`` (utility BESS,
  coordinated CER storage, V2G); SoC pinned to 50 % at both ends.
* Hydro: ``Storage`` → Reservoir + Junction, ``Waterway`` → Waterway,
  hydro generators with a ``Head Storage`` → Turbine (``Efficiency
  Incr`` MW per m³/s), daily / half-hourly natural inflows → Flow.
  Storage volumes are PLEXOS ML (1000 m³) → hm³ (``flow_conversion_rate``
  0.0036).  ``Pump Load`` units → tail→head Waterway + Pump + flexible
  Demand.  Week-start level and end-of-week condition: see
  :func:`_week_start_volume` and :func:`_end_volume`.
* Demand: sub-regional operational demand traces (``Node.Load``).
* Daily energy limits: ``Max Energy Day`` (DSP) and ``Max Energy
  Year`` (non-storage hydro) as ``daily_sum`` user constraints.
* ``Mark-up`` → added to ``gcost``; ``Min Load`` → per-block ``pmin``;
  ``Min Capacity Factor Year`` → window energy floor only with
  ``--long-periods prorate`` (see :data:`GENERATOR_PROPERTY_NOTES`;
  ``--legacy`` turns these off).

* PLEXOS ``Constraint`` objects, purchasers (electrolysers → hydrogen),
  emissions, gas-zone offtake and REZ buses: see
  :mod:`plexos2gtopt.aemo_isp_constraints` (``--legacy`` turns them all
  off and reproduces the earlier output).  With fuel offtake on (the
  default), thermal units carry ``fuel`` + ``heat_rate`` and ``gcost``
  is the VO&M only; the fuel cost comes from ``Fuel.price``.

What it does **not** do (see the scoping report): capacity expansion
(``Max Units Built``/``Build Cost``), capacity / build constraints,
line losses / MLFs, unit outages, reserves.

Run as ``python -m plexos2gtopt.aemo_isp --help``.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import logging
import math
import subprocess
import sys
from collections import defaultdict
from collections.abc import Sequence
from dataclasses import dataclass, field
from datetime import date, datetime, timedelta
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from gtopt_shared.cli_flags import add_spill_om_cost_argument, apply_spill_om_cost
from gtopt_shared.committed_csv import open_csv_text

from . import aemo_isp_constraints as isp_c
from . import aemo_isp_odp as odp_mod
from ._numfmt import fmt_exact
from .isp_traces import (
    TimesliceCalendar,
    TraceLocator,
    parse_month_pattern,
    read_interval_trace,
    read_yearly_column,
    steps_per_day,
)
from .plexos_xml import PlexosDataRow, PlexosDb, load_xml

logger = logging.getLogger(__name__)

#: Generator categories that are not physical plant in a dispatch run.
SKIP_GENERATOR_CATEGORY_PREFIXES = ("Load Subtracters", "Network Augmentation")


# ---------------------------------------------------------------------------
# Property resolution
# ---------------------------------------------------------------------------


@dataclass
class _Row:
    value: float
    date_from: datetime | None
    date_to: datetime | None
    timeslices: tuple[str, ...]
    data_file: str | None  # Data File object name
    other_tag: bool
    #: object ids of the non-Timeslice / non-Data-File tags (e.g. a
    #: ``Variable`` multiplying a constraint coefficient)
    others: tuple[int, ...] = ()


#: hm³ per (m³/s · h)
HM3_PER_M3S_HOUR = 3600.0 / 1.0e6


class IspResolver:
    """Resolve System-collection property values for a given day.

    Selection rule for (object, property, day), approximating PLEXOS:

    1. keep band-1 rows whose date window contains ``day`` and whose
       tags are only Timeslice / Data File objects;
    2. timeslice-tagged rows apply only while one of their timeslices is
       active; if any applies, they take precedence over untagged rows;
    3. within the winning group the latest ``date_from`` wins, and a
       Data File reference wins over a plain number at the same date.
    """

    def __init__(
        self,
        db: PlexosDb,
        locator: TraceLocator,
        calendar: TimesliceCalendar | None = None,
    ) -> None:
        self.db = db
        self.locator = locator
        self.obj = {o.object_id: o for o in db.objects}
        self.cls = db.classes_by_id
        self.cat = db.categories_by_id
        sys_cid = db.class_id("System")
        coll_by_id = {c.collection_id: c for c in db.collections}
        prop_by_id = {p.property_id: p for p in db.properties}
        mem_by_id = {m.membership_id: m for m in db.memberships}
        self._system_coll = {
            c.collection_id for c in db.collections if c.parent_class_id == sys_cid
        }
        self.rows: dict[tuple[int, str], list[_Row]] = defaultdict(list)
        self.coll_rows: dict[tuple[int, int, str], list[_Row]] = defaultdict(list)
        df_cid = db.class_id("Data File")
        ts_cid = db.class_id("Timeslice")
        for d in db.data_rows:
            if db.band_for_data.get(d.data_id, 1) != 1:
                continue
            prop = prop_by_id.get(d.property_id)
            mem = mem_by_id.get(d.membership_id)
            if prop is None or mem is None:
                continue
            row = self._make_row(d, df_cid, ts_cid)
            if prop.collection_id in self._system_coll:
                self.rows[(mem.child_object_id, prop.name)].append(row)
            else:
                coll = coll_by_id[prop.collection_id]
                self.coll_rows[
                    (
                        mem.parent_object_id,
                        mem.child_object_id,
                        f"{coll.name}::{prop.name}",
                    )
                ].append(row)
        # Data File object name → Filename text (``Traces\\kind\\x.csv``)
        self.filename: dict[str, str] = {}
        for d in db.data_rows:
            prop = prop_by_id.get(d.property_id)
            if prop is None or prop.name != "Filename":
                continue
            text = db.text_for_data.get(d.data_id)
            mem = mem_by_id.get(d.membership_id)
            if text and mem is not None:
                self.filename[self.obj[mem.child_object_id].name] = text
        self.missing_traces: set[str] = set()
        #: ``(file, column)`` of yearly traces without the element's column
        self.missing_columns: set[tuple[str, str]] = set()
        #: number of trace() calls answered with zeros (file or column
        #: missing)
        self.missing_hits = 0
        #: PLEXOS ``Filename`` texts actually read (for provenance)
        self.used_files: set[str] = set()
        self.calendar = calendar or self.build_calendar()

    def _make_row(
        self, d: PlexosDataRow, df_cid: int | None, ts_cid: int | None
    ) -> _Row:
        timeslices: list[str] = []
        data_file = None
        others: list[int] = []
        for oid in self.db.tag_for_data.get(d.data_id, []):
            o = self.obj.get(oid)
            if o is None:
                continue
            if o.class_id == ts_cid:
                timeslices.append(o.name)
            elif o.class_id == df_cid:
                data_file = o.name
            else:
                others.append(oid)
        return _Row(
            value=d.value,
            date_from=d.date_from,
            date_to=d.date_to,
            timeslices=tuple(timeslices),
            data_file=data_file,
            other_tag=bool(others),
            others=tuple(others),
        )

    # -- object helpers ------------------------------------------------------
    def objects(self, class_name: str) -> list[Any]:
        return self.db.objects_of_class(class_name)

    def category(self, obj: Any) -> str:
        return self.cat.get(obj.category_id, "") if obj.category_id is not None else ""

    def children(self, parent_class: str, collection: str) -> dict[int, list[int]]:
        """parent object id → child object ids for a named collection."""
        pcid = self.db.class_id(parent_class)
        for c in self.db.collections:
            if c.parent_class_id == pcid and c.name == collection:
                return self.db.parent_to_children(c.collection_id)
        return {}

    # -- timeslices ----------------------------------------------------------
    def build_calendar(self) -> TimesliceCalendar:
        cal = TimesliceCalendar()
        state_files: dict[str, list[str]] = defaultdict(list)
        ts_cid = self.db.class_id("Timeslice")
        prop_by_id = {p.property_id: p for p in self.db.properties}
        mem_by_id = {m.membership_id: m for m in self.db.memberships}
        for o in self.objects("Timeslice"):
            cal.add_month_name(o.name)
        for d in self.db.data_rows:
            prop = prop_by_id.get(d.property_id)
            mem = mem_by_id.get(d.membership_id)
            if prop is None or mem is None or prop.name != "Include":
                continue
            o = self.obj[mem.child_object_id]
            if o.class_id != ts_cid:
                continue
            text = self.db.text_for_data.get(d.data_id)
            if text:
                months = parse_month_pattern(text)
                if months:
                    cal.months[o.name] = months
            for tag in self.db.tag_for_data.get(d.data_id, []):
                t = self.obj.get(tag)
                if t is not None and self.cls.get(t.class_id) == "Data File":
                    state_files[t.name].append(o.name)
        for df_name, names in state_files.items():
            fname = self.filename.get(df_name)
            path = self.locator.resolve(fname) if fname else None
            if path is None:
                logger.warning("timeslice file for %s not found (%s)", df_name, fname)
                continue
            cal.add_state_csv(path, names)
            self.used_files.add(str(fname))
        return cal

    # -- value selection -----------------------------------------------------
    def _select(self, rows: list[_Row], day: date) -> _Row | None:
        t = datetime(day.year, day.month, day.day)
        live = [
            r
            for r in rows
            if not r.other_tag
            and (r.date_from is None or r.date_from <= t)
            and (r.date_to is None or r.date_to >= t)
        ]
        if not live:
            return None
        sliced = [
            r
            for r in live
            if r.timeslices
            and any(self.calendar.is_active(n, day) for n in r.timeslices)
        ]
        pool = sliced or [r for r in live if not r.timeslices]
        if not pool:
            return None
        return max(
            pool,
            key=lambda r: (r.date_from or datetime.min, r.data_file is not None),
        )

    def select_row(self, rows: list[_Row], day: date) -> _Row | None:
        """Public form of the row-selection rule (see the class docstring)."""
        return self._select(rows, day)

    def has(self, oid: int, prop: str) -> bool:
        return bool(self.rows.get((oid, prop)))

    def scalar(
        self, oid: int, prop: str, day: date, default: float | None = None
    ) -> float | None:
        """Plain value on ``day`` (a Data File reference yields ``default``)."""
        row = self._select(self.rows.get((oid, prop), []), day)
        if row is None or row.data_file is not None:
            return default
        return row.value

    def hourly(
        self, oid: int, prop: str, start: date, days: int, default: float | None = None
    ) -> np.ndarray | None:
        """Hourly values over the window, following Data File traces."""
        rows = self.rows.get((oid, prop), [])
        if not rows and default is None:
            return None
        spd = steps_per_day()
        out = np.empty(spd * days)
        found = False
        for k in range(days):
            day = start + timedelta(days=k)
            row = self._select(rows, day)
            sl = slice(spd * k, spd * (k + 1))
            if row is None:
                if default is None:
                    out[sl] = np.nan
                else:
                    out[sl] = default
                continue
            found = True
            if row.data_file is not None:
                out[sl] = self.trace(row.data_file, day, column=self.obj[oid].name)
            else:
                out[sl] = row.value
        if not found and default is None:
            return None
        return out

    def trace(self, data_file: str, day: date, *, column: str) -> np.ndarray:
        """24 hourly values of ``data_file`` for ``day``.

        A missing file (or a yearly file without the element's column) is
        answered with zeros, counted in :attr:`missing_hits` and recorded
        in :attr:`missing_traces` / :attr:`missing_columns`;
        :func:`build_dispatch_case` turns any such record into an error
        unless ``IspCaseOptions.missing_traces == "zero"`` (#871).
        """
        fname = self.filename.get(data_file)
        path = self.locator.resolve(fname) if fname else None
        if path is None:
            self.missing_hits += 1
            if data_file not in self.missing_traces:
                logger.warning(
                    "trace for Data File %r not found (%s)", data_file, fname
                )
                self.missing_traces.add(data_file)
            return np.zeros(steps_per_day())
        self.used_files.add(str(fname))
        with open_csv_text(path, encoding="utf-8-sig") as fh:
            header = next(csv.reader(fh), [])
        if (
            header
            and header[0].strip() == "Year"
            and len(header) > 1
            and header[1].strip() != "Month"
        ):
            val = read_yearly_column(path, day.year, column)
            if val is None:
                self.missing_hits += 1
                key = (str(fname), column)
                if key not in self.missing_columns:
                    logger.warning(
                        "trace %s (Data File %r) has no column %r for %s",
                        fname,
                        data_file,
                        column,
                        day.year,
                    )
                    self.missing_columns.add(key)
                return np.zeros(steps_per_day())
            return np.full(steps_per_day(), val)
        return read_interval_trace(path, day, 1)


# ---------------------------------------------------------------------------
# Case builder
# ---------------------------------------------------------------------------


@dataclass
class IspCaseOptions:
    """User options for :func:`build_dispatch_case`."""

    xml: Path
    trace_roots: list[Path]
    start: date
    days: int = 7
    name: str = "isp_week"
    include_hydro: bool = True
    #: hydro realism (off with ``--legacy``): pumping, week-start levels,
    #: Max Spill, explicit hm³ flow conversion, source-data end targets
    hydro_extras: bool = True
    #: end of the week for reservoirs whose source data give no end target
    #: (End Effects Method Free / unset): ``"hold"`` = hard ``efin = eini``
    #: without a price (the end volume may not fall below the start; a
    #: single week has no future value of water — that should come from
    #: SDDP cuts); ``"free"`` = no ``efin``
    hydro_end: str = "hold"
    #: opt-in water value [$/MWh]: those reservoirs get ``efin = eini``
    #: as a soft target priced at the value (overrides ``hydro_end``)
    hydro_water_value: float | None = None
    include_batteries: bool = True
    demand_fail_cost: float | None = None
    #: PLEXOS constraints / purchasers / H2 / emissions / fuel offtake /
    #: REZ buses (see :mod:`plexos2gtopt.aemo_isp_constraints`)
    isp: isp_c.ConstraintOptions = field(default_factory=isp_c.ConstraintOptions)
    #: expansion candidates with a ``capainst`` column in this window (see
    #: :mod:`plexos2gtopt.aemo_isp_expansion`); their capacity terms in
    #: PLEXOS constraints become variables instead of constants
    expansion_names: frozenset[str] = frozenset()
    #: a Data File trace the model references but that is not under the
    #: trace roots (or a yearly trace without the element's column):
    #: ``"error"`` (default) fails the conversion listing every one;
    #: ``"zero"`` zero-fills them (old behaviour) with a WARNING each
    missing_traces: str = "error"
    #: ``model_options.spill_om_cost`` [USD/hm3] (``--spill-om-cost``;
    #: ``None`` = the converter default 0.1, 0 = off)
    spill_om_cost: float | None = None


class MissingTraceError(FileNotFoundError):
    """Data File traces referenced by the ISP model are missing."""


def check_missing_traces(res: IspResolver, policy: str) -> None:
    """Raise :class:`MissingTraceError` for missing traces unless ``zero``.

    A missing AEMO ISP trace used to become an all-zero series silently
    (demand, capacity, inflow -> 0 / #871).
    """
    if policy not in ("error", "zero"):
        raise ValueError(f"missing_traces must be 'error' or 'zero', got {policy!r}")
    if policy == "zero" or not (res.missing_traces or res.missing_columns):
        return
    lines = [
        f"  Data File {name!r}: {res.filename.get(name)!r} not found"
        for name in sorted(res.missing_traces)
    ]
    lines += [
        f"  {fname}: no column {col!r}" for fname, col in sorted(res.missing_columns)
    ]
    roots = ", ".join(str(r) for r in res.locator.roots)
    raise MissingTraceError(
        f"{len(lines)} ISP trace(s) referenced by the model are missing "
        f"(trace roots: {roots}):\n"
        + "\n".join(lines)
        + "\nFix: point --trace-root at the unpacked AEMO trace folders, "
        "or pass --missing-traces zero to zero-fill them (the affected "
        "demand / capacity / inflow series are then 0)."
    )


@dataclass
class IspCase:
    """In-memory result: planning dict + per-field schedules."""

    planning: dict[str, Any]
    schedules: dict[tuple[str, str], dict[int, np.ndarray]] = field(
        default_factory=dict
    )
    stats: dict[str, Any] = field(default_factory=dict)


def _pct(v: float | None, default: float) -> float:
    return default if v is None else v / 100.0


def build_dispatch_case(opts: IspCaseOptions, db: PlexosDb | None = None) -> IspCase:
    """Build the gtopt dispatch case for ``opts``."""
    db = db or load_xml(opts.xml)
    roots = list(opts.trace_roots) or [Path(opts.xml).parent]
    res = IspResolver(db, TraceLocator(roots))
    day0, days = opts.start, opts.days
    nb = steps_per_day() * days
    #: real hours per block (1, or 0.5 for a half-hourly build)
    step_h = 24.0 / steps_per_day()
    sched: dict[tuple[str, str], dict[int, np.ndarray]] = defaultdict(dict)
    stats: dict[str, Any] = defaultdict(int)

    # ---- buses ------------------------------------------------------------
    nodes = sorted(res.objects("Node"), key=lambda o: o.name)
    bus_array = [{"uid": i + 1, "name": o.name} for i, o in enumerate(nodes)]
    node_name = {o.object_id: o.name for o in nodes}
    gen_node = _single_child(res, "Generator", "Nodes")
    bat_node = _single_child(res, "Battery", "Nodes")
    gen_fuel = _single_child(res, "Generator", "Fuels")
    head = _single_child(res, "Generator", "Head Storage")
    tail = _single_child(res, "Generator", "Tail Storage")

    # ---- demand -----------------------------------------------------------
    demand_array: list[dict[str, Any]] = []
    for o in nodes:
        load = res.hourly(o.object_id, "Load", day0, days)
        if load is None:
            continue
        uid = len(demand_array) + 1
        demand_array.append(
            {"uid": uid, "name": f"load_{o.name}", "bus": o.name, "lmax": "lmax"}
        )
        sched[("Demand", "lmax")][uid] = np.nan_to_num(load)
    stats["demand_energy_mwh"] = float(
        sum(v.sum() for v in sched[("Demand", "lmax")].values()) * step_h
    )
    stats["demand_peak_mw"] = float(
        np.sum(list(sched[("Demand", "lmax")].values()), axis=0).max()
    )

    # ---- generators -------------------------------------------------------
    generator_array: list[dict[str, Any]] = []
    gen_info: dict[str, isp_c.GenInfo] = {}
    fuel_array: list[dict[str, Any]] = []
    fuel_price: dict[str, float] = {}
    turbine_gens: list[tuple[str, int, int | None, float]] = []
    pump_gens: list[PumpGen] = []
    user_constraints: list[dict[str, Any]] = []
    gx_stats: dict[str, Any] = defaultdict(int)
    for o in sorted(res.objects("Generator"), key=lambda o: o.name):
        cat = res.category(o)
        if cat.startswith(SKIP_GENERATOR_CATEGORY_PREFIXES):
            stats["gen_skipped_category"] += 1
            continue
        units = res.scalar(o.object_id, "Units", day0, default=0.0) or 0.0
        if units <= 0:
            stats["gen_skipped_no_units"] += 1
            continue
        bus = node_name.get(gen_node.get(o.object_id, -1))
        if bus is None:
            stats["gen_skipped_no_node"] += 1
            continue
        maxcap = res.hourly(o.object_id, "Max Capacity", day0, days)
        rating = res.hourly(o.object_id, "Rating", day0, days)
        cap = rating if rating is not None else maxcap
        if cap is None:
            logger.debug("generator %s: no Rating / Max Capacity, skipped", o.name)
            stats["gen_skipped_no_capacity"] += 1
            continue
        cap = np.nan_to_num(cap)
        if rating is not None and maxcap is not None:
            # Timesliced Rating rows can leave days uncovered: fall back to
            # Max Capacity there.
            gap = np.isnan(rating)
            cap = np.where(gap, np.nan_to_num(maxcap), np.nan_to_num(rating))
        rfac = res.hourly(o.object_id, "Rating Factor", day0, days)
        if rfac is not None:
            cap = cap * np.where(np.isnan(rfac), 100.0, rfac) / 100.0
        aux = _pct(res.scalar(o.object_id, "Aux Incr", day0), 0.0)
        pmax = np.clip(units * cap * (1.0 - aux), 0.0, None)
        vom = res.scalar(o.object_id, "VO&M Charge", day0, default=0.0) or 0.0
        if opts.isp.generator_extras:
            vom += _generator_extras(res, o, day0, gx_stats)
        hr = res.scalar(o.object_id, "Heat Rate", day0)
        fuel_cost = 0.0
        fuel_oid = gen_fuel.get(o.object_id)
        price = 0.0
        if hr is not None and fuel_oid is not None:
            price = res.scalar(fuel_oid, "Price", day0, default=0.0) or 0.0
            fuel_cost = hr * price
        uid = len(generator_array) + 1
        gtype = _gen_type(cat, o.name)
        item: dict[str, Any] = {
            "uid": uid,
            "name": o.name,
            "bus": bus,
            "type": gtype,
            "gcost": round(fuel_cost + vom, 6),
            "pmax": "pmax",
            "capacity": float(np.max(pmax)) if pmax.size else 0.0,
        }
        fname = res.obj[fuel_oid].name if fuel_oid is not None else None
        if opts.isp.fuels and hr is not None and hr > 0 and fname is not None:
            # native fuel form: gcost = VO&M, fuel cost = heat_rate × price.
            # PLEXOS Heat Rate is per gross MWh; gtopt dispatches sent-out
            # MWh (pmax already × (1 − Aux Incr)), so the sent-out heat
            # rate Heat Rate / (1 − Aux Incr) is what fuel cost, fuel
            # offtake and emissions all use.
            item["gcost"] = round(vom, 6)
            item["fuel"] = fname
            item["heat_rate"] = hr / (1.0 - aux) if aux < 1.0 else hr
            if fname not in fuel_price:
                fuel_price[fname] = price
                fuel_array.append(
                    {"uid": len(fuel_array) + 1, "name": fname, "price": price}
                )
        gen_info[o.name] = isp_c.GenInfo(
            name=o.name,
            bus=bus,
            aux=aux,
            heat_rate=hr if hr is not None and hr > 0 else None,
            fuel=fname,
        )
        generator_array.append(item)
        sched[("Generator", "pmax")][uid] = pmax
        if opts.isp.generator_extras:
            pmin = _min_load(res, o, day0, days, pmax, gx_stats)
            if pmin is not None:
                item["pmin"] = "pmin"
                sched[("Generator", "pmin")][uid] = pmin
            uc = _min_cf_year_uc(res, o, day0, nb, units, aux, pmax, opts, gx_stats)
            if uc is not None:
                user_constraints.append(uc)
        stats[f"gen_{gtype}"] += 1
        stats[f"cap_{gtype}_mw"] += float(np.max(pmax))
        h = head.get(o.object_id)
        if opts.include_hydro and h is not None:
            eff = res.scalar(o.object_id, "Efficiency Incr", day0)
            if eff and eff > 0:
                turbine_gens.append((o.name, h, tail.get(o.object_id), eff))
                pg = _pump_gen(res, o, day0, units, bus, h, tail, eff)
                if pg is not None:
                    pump_gens.append(pg)
        # daily energy limits
        e_day = res.scalar(o.object_id, "Max Energy Day", day0)
        if e_day is not None and e_day > 0:
            user_constraints.append(
                _daily_energy_uc(o.name, e_day * 1000.0, "Max Energy Day")
            )
        if h is None and res.has(o.object_id, "Max Energy Year"):
            ey = res.hourly(o.object_id, "Max Energy Year", day0, 1)
            if ey is not None and float(ey[0]) > 0:
                user_constraints.append(
                    _daily_energy_uc(
                        o.name, float(ey[0]) * 1000.0 / 365.0, "Max Energy Year"
                    )
                )

    if opts.isp.generator_extras:
        stats["generator_properties"] = {
            **dict(sorted(gx_stats.items())),
            "approximations": GENERATOR_PROPERTY_NOTES,
        }

    # ---- batteries --------------------------------------------------------
    battery_array: list[dict[str, Any]] = []
    if opts.include_batteries:
        for o in sorted(res.objects("Battery"), key=lambda o: o.name):
            units = res.scalar(o.object_id, "Units", day0, default=0.0) or 0.0
            bus = node_name.get(bat_node.get(o.object_id, -1))
            if units <= 0 or bus is None:
                continue
            cap_mwh = res.scalar(o.object_id, "Capacity", day0, default=0.0) or 0.0
            pmax_raw = res.hourly(o.object_id, "Max Power", day0, days)
            if cap_mwh <= 0 or pmax_raw is None:
                continue
            pmax = units * np.nan_to_num(pmax_raw)
            if pmax.max() <= 0:
                continue
            emax = units * cap_mwh * _pct(res.scalar(o.object_id, "Max SoC", day0), 1.0)
            emin = units * cap_mwh * _pct(res.scalar(o.object_id, "Min SoC", day0), 0.0)
            ceff = _pct(res.scalar(o.object_id, "Charge Efficiency", day0), 1.0)
            deff = _pct(res.scalar(o.object_id, "Discharge Efficiency", day0), 1.0)
            mid = 0.5 * (emin + emax)
            uid = len(battery_array) + 1
            battery_array.append(
                {
                    "uid": uid,
                    "name": o.name,
                    "bus": bus,
                    "emin": round(emin, 6),
                    "emax": round(emax, 6),
                    "eini": round(mid, 6),
                    "efin": round(mid, 6),
                    # gtopt expands a Battery into an auxiliary charge
                    # Demand / discharge Generator, so a string file
                    # reference would be resolved against those classes:
                    # use the window maximum (Max Power is timesliced but
                    # rarely changes inside a dispatch week).
                    "pmax_charge": round(float(pmax.max()), 6),
                    "pmax_discharge": round(float(pmax.max()), 6),
                    "input_efficiency": ceff,
                    "output_efficiency": deff,
                    # pumped hydro carried as a Battery: no self-discharge
                    # (otherwise gtopt applies its Li-ion default)
                    **(
                        {"annual_standing_loss": 0.0}
                        if "PHES" in res.category(o).upper()
                        else {}
                    ),
                }
            )
            stats["battery_mw"] += float(pmax.max())
            stats["battery_mwh"] += emax

    # ---- lines ------------------------------------------------------------
    line_array: list[dict[str, Any]] = []
    line_from = _single_child(res, "Line", "Node From")
    line_to = _single_child(res, "Line", "Node To")
    for o in sorted(res.objects("Line"), key=lambda o: o.name):
        units = res.scalar(o.object_id, "Units", day0, default=1.0) or 0.0
        a = node_name.get(line_from.get(o.object_id, -1))
        b = node_name.get(line_to.get(o.object_id, -1))
        if units <= 0 or a is None or b is None:
            stats["line_skipped"] += 1
            continue
        fmax = res.hourly(o.object_id, "Max Flow", day0, days)
        fmin = res.hourly(o.object_id, "Min Flow", day0, days)
        if fmax is None or fmin is None:
            stats["line_skipped"] += 1
            continue
        fmax = _fill_nan_from_day_neighbours(fmax)
        fmin = _fill_nan_from_day_neighbours(fmin)
        uid = len(line_array) + 1
        line_array.append(
            {
                "uid": uid,
                "name": o.name,
                "bus_a": a,
                "bus_b": b,
                "tmax_ab": "tmax_ab",
                "tmax_ba": "tmax_ba",
            }
        )
        sched[("Line", "tmax_ab")][uid] = np.clip(fmax, 0.0, None)
        sched[("Line", "tmax_ba")][uid] = np.clip(-fmin, 0.0, None)

    # ---- hydro ------------------------------------------------------------
    hydro: dict[str, list[dict[str, Any]]] = {}
    if opts.include_hydro:
        hydro = _build_hydro(
            res,
            opts,
            HydroInputs(turbine_gens, pump_gens if opts.hydro_extras else []),
            sched,
            stats,
        )
        for dem in hydro.pop("demand_array", []):
            demand_array.append({"uid": len(demand_array) + 1, **dem})

    # ---- VoLL / options ---------------------------------------------------
    voll = opts.demand_fail_cost
    if voll is None:
        vals = [
            v
            for r in res.objects("Region")
            if (v := res.scalar(r.object_id, "VoLL", day0))
        ]
        voll = max(vals) if vals else 15000.0

    system: dict[str, Any] = {
        "name": opts.name,
        "bus_array": bus_array,
        "demand_array": demand_array,
        "generator_array": generator_array,
        "line_array": line_array,
    }
    if battery_array:
        system["battery_array"] = battery_array
    if fuel_array:
        system["fuel_array"] = fuel_array
    for key, arr in hydro.items():
        if arr:
            system[key] = arr
    isp = opts.isp
    if isp.constraints or isp.purchasers or isp.emissions or isp.fuels:
        view = isp_c.CaseView(
            res=res,
            day0=day0,
            days=days,
            gens=gen_info,
            batteries={b["name"]: b["bus"] for b in battery_array},
            lines={ln["name"] for ln in line_array},
            node_load={
                d["bus"]: sched[("Demand", "lmax")][d["uid"]]
                for d in demand_array
                if d["uid"] in sched[("Demand", "lmax")]  # skip pump loads
            },
            system=system,
            sched=sched,
            expansion=opts.expansion_names,
        )
        user_constraints.extend(isp_c.apply(view, isp, stats))
    if user_constraints:
        for i, uc in enumerate(user_constraints, start=1):
            uc["uid"] = i
            rhs = uc.pop("_rhs", None)
            if rhs is not None:
                sched[("UserConstraint", "rhs")][i] = np.asarray(rhs, dtype=float)
        system["user_constraint_array"] = user_constraints

    planning = {
        "options": {
            "input_format": "parquet",
            "output_format": "parquet",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": False,
                "demand_fail_cost": voll,
                "scale_objective": 1000.0,
                **apply_spill_om_cost({}, opts.spill_om_cost),
            },
        },
        "simulation": {
            "block_array": [{"uid": i + 1, "duration": step_h} for i in range(nb)],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": nb, "chronological": True}
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1.0}],
        },
        "system": system,
    }
    stats.update(
        {
            "start": day0.isoformat(),
            "days": days,
            "blocks": nb,
            "buses": len(system["bus_array"]),
            "generators": len(generator_array),
            "batteries": len(battery_array),
            "lines": len(system["line_array"]),
            "demands": len(system["demand_array"]),
            "user_constraints": len(user_constraints),
            "missing_traces": sorted(res.missing_traces),
            "missing_trace_columns": sorted(f"{f}:{c}" for f, c in res.missing_columns),
            "trace_files": sorted(res.used_files),
            "voll": voll,
        }
    )
    for key, arr in hydro.items():
        stats[key.replace("_array", "s")] = len(arr)
    check_missing_traces(res, opts.missing_traces)
    return IspCase(planning=planning, schedules=dict(sched), stats=dict(stats))


#: How the Generator properties outside the core dispatch fields are read.
GENERATOR_PROPERTY_NOTES = [
    "Mark-up [$/MWh] is added to gcost (rooftop PV −1 $/MWh: dispatched "
    "before utility VRE is curtailed)",
    "Min Load [MW, timesliced] is a per-block pmin, capped at pmax",
    "Min Capacity Factor Year [%] is a yearly energy floor: not enforced by "
    "default (long-period policy); --long-periods prorate enforces "
    "CF × Units × Max Capacity × (1 − Aux Incr) × window hours, capped at "
    "the window's Σ pmax",
    "Min Capacity Factor (no period) is not mapped (only a zero value in the XML)",
    "Outage Factor (bands 2-3, partial forced outages) and Maintenance Rate "
    "(new entrants) are not modelled: no outages in a deterministic week",
]


def _generator_extras(
    res: IspResolver, o: Any, day0: date, gx: dict[str, Any]
) -> float:
    """Mark-up [$/MWh] for ``o`` on ``day0`` and the unmapped-property counts."""
    for prop in ("Outage Factor", "Maintenance Rate", "Min Capacity Factor"):
        if res.has(o.object_id, prop):
            gx[f"not modelled: {prop}"] += 1
    markup = res.scalar(o.object_id, "Mark-up", day0)
    if markup is None or markup == 0.0:
        return 0.0
    gx["Mark-up → gcost"] += 1
    return float(markup)


def _min_load(
    res: IspResolver,
    o: Any,
    day0: date,
    days: int,
    pmax: np.ndarray,
    gx: dict[str, Any],
) -> np.ndarray | None:
    """PLEXOS ``Min Load`` [MW] (timesliced) as a per-block pmin ≤ pmax."""
    if not res.has(o.object_id, "Min Load"):
        return None
    ml = res.hourly(o.object_id, "Min Load", day0, days)
    if ml is None or not np.any(np.nan_to_num(ml) > 0):
        return None
    gx["Min Load → pmin"] += 1
    pmin: np.ndarray = np.minimum(np.nan_to_num(ml), pmax)
    return pmin


def _min_cf_year_uc(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    res: IspResolver,
    o: Any,
    day0: date,
    nb: int,
    units: float,
    aux: float,
    pmax: np.ndarray,
    opts: IspCaseOptions,
    gx: dict[str, Any],
) -> dict[str, Any] | None:
    """``Min Capacity Factor Year`` → window energy floor (prorate only)."""
    cf = res.scalar(o.object_id, "Min Capacity Factor Year", day0)
    if cf is None or cf <= 0:
        return None
    if opts.isp.long_periods != "prorate":
        gx["Min Capacity Factor Year: not enforced (long period)"] += 1
        return None
    maxcap = res.scalar(o.object_id, "Max Capacity", day0)
    if maxcap is None or maxcap <= 0:
        maxcap = float(np.max(pmax)) / max(units * (1.0 - aux), _TINY)
    hours = nb * 24.0 / steps_per_day()
    floor = cf / 100.0 * units * maxcap * (1.0 - aux) * hours
    floor = min(floor, float(np.sum(pmax)) * 24.0 / steps_per_day())
    gx["Min Capacity Factor Year → window energy floor"] += 1
    return {
        "name": f"min_cf_year_{_slug(o.name)}",
        "expression": f'sum{{b in stage}} dur[b] * (generator("{o.name}")'
        f".generation) >= {fmt_exact(floor)}",
        "scope": "stage",
        "constraint_type": "energy",
        "description": f"PLEXOS Min Capacity Factor Year {cf:g} % pro-rated to "
        "the window [MWh] — APPROXIMATION",
    }


_TINY = 1e-9


def _daily_energy_uc(gen: str, mwh_per_day: float, source: str) -> dict[str, Any]:
    return {
        "name": f"energy_day_{_slug(gen)}",
        "expression": f'generator("{gen}").generation <= {fmt_exact(mwh_per_day)}',
        "daily_sum": True,
        "constraint_type": "energy",
        "description": f"PLEXOS {source} → daily energy budget [MWh/day]",
    }


def _slug(name: str) -> str:
    return "".join(ch if ch.isalnum() else "_" for ch in name)


def _gen_type(category: str, name: str) -> str:
    c = category.lower()
    for key, t in (
        ("solar", "solar"),
        ("rooftop", "solar"),
        ("wind", "wind"),
        ("hydro", "hydro"),
        ("phes", "hydro"),
        ("black coal", "coal"),
        ("brown coal", "coal"),
        ("natural gas", "gas"),
        ("liquid fuel", "liquid"),
        ("biomass", "biomass"),
        ("dsp", "dsp"),
    ):
        if key in c:
            return t
    n = name.upper()
    if n.endswith(("SF1", "SF2", "_SAT", "_FFP")):
        return "solar"
    if "WF" in n:
        return "wind"
    return "other"


def _single_child(
    res: IspResolver, parent_class: str, collection: str
) -> dict[int, int]:
    return {p: ch[0] for p, ch in res.children(parent_class, collection).items() if ch}


def _fill_nan_from_day_neighbours(arr: np.ndarray) -> np.ndarray:
    """Fill uncovered (NaN) hours with the nearest covered value."""
    if not np.isnan(arr).any():
        return arr
    s = pd.Series(arr).ffill().bfill()
    filled: np.ndarray = s.fillna(0.0).to_numpy()
    return filled


#: m³/s × h → hm³ (PLEXOS volumes are 1000 m³, converted ÷ 1000 to hm³)
HM3_PER_M3S_H = 0.0036
#: MWh per hm³ released through a 1 MW/(m³/s) turbine (10⁶ m³ / 3600 s/h)
MWH_PER_HM3_PER_PF = 1.0e6 / 3600.0


@dataclass
class PumpGen:
    """A hydro generator that also pumps (PLEXOS ``Pump Load`` > 0)."""

    name: str
    bus: str
    head: int
    tail: int
    eff: float  # Efficiency Incr [MW/(m³/s)]
    pump_mw: float  # Pump Units × Pump Load
    pump_eff: float  # Pump Efficiency [p.u.]


@dataclass
class HydroInputs:
    """Hydro generators collected by the generator loop."""

    turbine_gens: list[tuple[str, int, int | None, float]]
    pump_gens: list[PumpGen] = field(default_factory=list)


def _pump_gen(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    res: IspResolver,
    o: Any,
    day0: date,
    units: float,
    bus: str,
    head: int,
    tail: dict[int, int],
    eff: float,
) -> PumpGen | None:
    """PLEXOS pumping: ``Pump Load`` MW per unit moving tail → head water."""
    load = res.scalar(o.object_id, "Pump Load", day0, default=0.0) or 0.0
    t = tail.get(o.object_id)
    if load <= 0.0 or t is None:
        return None
    pu = res.scalar(o.object_id, "Pump Units", day0)
    n = units if pu is None or pu >= 1e20 else pu
    peff = _pct(res.scalar(o.object_id, "Pump Efficiency", day0), 0.7)
    if n <= 0.0 or peff <= 0.0:
        return None
    return PumpGen(o.name, bus, head, t, eff, n * load, peff)


def _week_start_volume(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    res: IspResolver,
    oid: int,
    day0: date,
    vmin: float,
    vmax: float,
    counts: dict[str, int],
) -> float:
    """Reservoir level [hm³] at the window start.

    PLEXOS applies ``Initial Volume`` at the model horizon start only;
    later levels are a simulation result the XML does not carry.  Rule:
    the horizon-start day uses Initial Volume; otherwise a live ``Target
    Week`` (the level the previous week had to end at) or ``Target``
    wins; otherwise Initial Volume is kept as the modeller's
    representative level when it is above Min Volume; an Initial Volume
    at / below Min Volume (an "empty" placeholder, e.g. the irrigation
    dams) gives the middle of the band.
    """
    v0 = res.scalar(oid, "Initial Volume", day0)
    hs = res.db.horizon_start
    if hs is not None and day0 == hs.date() and v0 is not None:
        counts["horizon_start_initial_volume"] += 1
        return min(max(v0 / 1000.0, vmin), vmax)
    week = res.scalar(oid, "Target Week", day0)
    if week is not None:
        counts["target_week"] += 1
        return min(max(week / 1000.0, vmin), vmax)
    target = res.scalar(oid, "Target", day0)
    if target is not None and target > 0:
        counts["target"] += 1
        return min(max(target / 1000.0, vmin), vmax)
    if v0 is not None and v0 / 1000.0 > vmin + 1e-9:
        counts["initial_volume"] += 1
        return min(v0 / 1000.0, vmax)
    counts["mid_level"] += 1
    return 0.5 * (vmin + vmax)


def _downstream_energy(
    junction_names: list[str],
    arcs: list[tuple[str, str | None, float]],
) -> dict[str, float]:
    """MWh made by one hm³ leaving each junction on its best path down.

    ``arcs`` are (from, to, production factor) for turbines and (from,
    to, 0) for waterways.  Water leaves through ONE arc, so parallel
    units at a junction are alternatives (max), and a series cascade
    adds up: E(j) = max over arcs (pf + E(to)) × 10⁶ / 3600.
    """
    out_arcs: dict[str, list[tuple[str | None, float]]] = defaultdict(list)
    for a, b, pf in arcs:
        out_arcs[a].append((b, pf))
    memo: dict[str, float] = {}

    def best(j: str, path: frozenset[str]) -> float:
        if j in memo:
            return memo[j]
        val = 0.0
        for b, pf in out_arcs[j]:
            tail = 0.0 if b is None or b in path else best(b, path | {b})
            val = max(val, pf + tail)
        memo[j] = val
        return val

    return {j: MWH_PER_HM3_PER_PF * best(j, frozenset({j})) for j in junction_names}


def _build_hydro(  # pylint: disable=too-many-locals,too-many-branches,too-many-statements
    res: IspResolver,
    opts: IspCaseOptions,
    gens: HydroInputs,
    sched: dict[tuple[str, str], dict[int, np.ndarray]],
    stats: dict[str, Any],
) -> dict[str, list[dict[str, Any]]]:
    day0, days = opts.start, opts.days
    extras = opts.hydro_extras
    storages = sorted(res.objects("Storage"), key=lambda o: o.name)
    sname = {o.object_id: o.name for o in storages}
    junction_array = [
        {"uid": i + 1, "name": o.name, "drain": True} for i, o in enumerate(storages)
    ]
    reservoir_array: list[dict[str, Any]] = []
    flow_array: list[dict[str, Any]] = []
    level_rule: dict[str, int] = defaultdict(int)
    end_rule: dict[str, int] = defaultdict(int)
    for o in storages:
        vmax = (
            res.scalar(o.object_id, "Max Volume", day0, default=0.0) or 0.0
        ) / 1000.0
        vmin = (
            res.scalar(o.object_id, "Min Volume", day0, default=0.0) or 0.0
        ) / 1000.0
        if extras:
            v0 = _week_start_volume(res, o.object_id, day0, vmin, vmax, level_rule)
        else:
            vi = res.scalar(o.object_id, "Initial Volume", day0)
            v0 = vmax * 0.5 if vi is None else vi / 1000.0
            v0 = min(max(v0, vmin), vmax)
        rsv: dict[str, Any] = {
            "uid": len(reservoir_array) + 1,
            "name": o.name,
            "junction": o.name,
            "emin": round(vmin, 6),
            "emax": round(vmax, 6),
            "eini": round(v0, 6),
        }
        if extras:
            efin = _end_volume(res, o.object_id, day0, vmin, vmax, v0, end_rule)
            if efin is None and opts.hydro_water_value is not None:
                end_rule["water_value"] += 1
            elif efin is None and opts.hydro_end == "hold":
                end_rule["hold"] += 1
                efin = v0
            elif efin is None:
                end_rule["free"] += 1
            if efin is not None:
                rsv["efin"] = round(efin, 6)
        else:
            rsv["efin"] = round(v0, 6)
            rsv["efin_cost"] = 1.0e4
        if extras:
            # Volumes hm³, flows m³/s: say so explicitly (older gtopt
            # builds fell back to 3.6 — the 1000 m³ factor — when absent).
            rsv["flow_conversion_rate"] = HM3_PER_M3S_H
            spill = res.scalar(o.object_id, "Max Spill", day0)
            if spill is not None and 0.0 <= spill < 1e20:
                rsv["spillway_capacity"] = spill
        reservoir_array.append(rsv)
        inflow = res.hourly(o.object_id, "Natural Inflow", day0, days)
        if inflow is not None and np.nansum(inflow) > 0:
            uid = len(flow_array) + 1
            flow_array.append(
                {
                    "uid": uid,
                    "name": f"inflow_{_slug(o.name)}",
                    "junction": o.name,
                    "discharge": "discharge",
                }
            )
            sched[("Flow", "discharge")][uid] = np.nan_to_num(inflow)
    wfrom = _single_child(res, "Waterway", "Storage From")
    wto = _single_child(res, "Waterway", "Storage To")
    waterway_array: list[dict[str, Any]] = []
    for o in sorted(res.objects("Waterway"), key=lambda o: o.name):
        a = sname.get(wfrom.get(o.object_id, -1))
        if a is None:
            continue
        b = sname.get(wto.get(o.object_id, -1))
        item: dict[str, Any] = {
            "uid": len(waterway_array) + 1,
            "name": o.name,
            "junction_a": a,
        }
        if b is not None:
            item["junction_b"] = b
        fmax = res.scalar(o.object_id, "Max Flow", day0)
        if fmax is not None and fmax < 1e20:
            item["fmax"] = fmax
        waterway_array.append(item)
    turbine_array: list[dict[str, Any]] = []
    for gname, h, t, eff in gens.turbine_gens:
        item = {
            "uid": len(turbine_array) + 1,
            "name": f"turbine_{_slug(gname)}",
            "generator": gname,
            "junction_a": sname[h],
            "production_factor": eff,
            "main_reservoir": sname[h],
        }
        if t is not None and t in sname:
            item["junction_b"] = sname[t]
        else:
            item["drain"] = True
        turbine_array.append(item)
    out: dict[str, list[dict[str, Any]]] = {
        "junction_array": junction_array,
        "reservoir_array": reservoir_array,
        "waterway_array": waterway_array,
        "turbine_array": turbine_array,
        "flow_array": flow_array,
    }
    if extras:
        _add_pumps(gens.pump_gens, sname, out, stats)
        if opts.hydro_water_value is not None:
            _price_end_volume(out, opts.hydro_water_value)
        stats["hydro_level_rule"] = dict(level_rule)
        stats["hydro_end_rule"] = dict(end_rule)
    stats["hydro_storage_hm3"] = float(sum(r["emax"] for r in reservoir_array))
    return out


def _add_pumps(
    pump_gens: list[PumpGen],
    sname: dict[int, str],
    out: dict[str, list[dict[str, Any]]],
    stats: dict[str, Any],
) -> None:
    """Each pumping unit → tail→head Waterway + Pump + flexible Demand.

    PLEXOS stores ``Pump Load × Pump Efficiency`` of generating potential:
    water pumped [m³/s] = load [MW] × Pump Efficiency / Efficiency Incr,
    i.e. gtopt ``pump_factor = Efficiency Incr`` with ``efficiency = Pump
    Efficiency``.  The pump load is a Demand with no curtailment cost
    (``fcost = 0``): it draws 0 … Pump Load MW at the bus price.
    """
    waterways = out["waterway_array"]
    pumps: list[dict[str, Any]] = []
    demands: list[dict[str, Any]] = []
    for pg in pump_gens:
        if pg.head not in sname or pg.tail not in sname:
            continue
        slug = _slug(pg.name)
        qmax = pg.pump_mw * pg.pump_eff / pg.eff
        wname = f"pump_{slug}"
        waterways.append(
            {
                "uid": len(waterways) + 1,
                "name": wname,
                "junction_a": sname[pg.tail],
                "junction_b": sname[pg.head],
                "fmin": 0.0,
                "fmax": round(qmax, 6),
            }
        )
        dname = f"pump_load_{slug}"
        demands.append(
            {
                "name": dname,
                "bus": pg.bus,
                "type": "pump",
                "capacity": round(pg.pump_mw, 6),
                "fcost": 0.0,
            }
        )
        pumps.append(
            {
                "uid": len(pumps) + 1,
                "name": f"pump_{slug}",
                "waterway": wname,
                "demand": dname,
                "pump_factor": pg.eff,
                "efficiency": pg.pump_eff,
                "capacity": round(qmax, 6),
                "main_reservoir": sname[pg.head],
            }
        )
    if pumps:
        out["pump_array"] = pumps
        out["demand_array"] = demands
    stats["hydro_pumps"] = len(pumps)
    stats["hydro_pump_mw"] = float(sum(d["capacity"] for d in demands))


def _end_volume(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    res: IspResolver,
    oid: int,
    day0: date,
    vmin: float,
    vmax: float,
    v0: float,
    counts: dict[str, int],
) -> float | None:
    """Hard end-of-week volume floor given by the source data, else ``None``.

    ``Target Week`` (end-of-week level) → that level; ``End Effects
    Method`` 2 (Recycle) → the start volume (PLEXOS recycles over the
    ``Balance Period``, a day in the 2026 ISP; only the window end is
    closed here).  Free / Auto storages return ``None``; the caller
    applies ``hydro_end`` / ``hydro_water_value``.
    """
    week = res.scalar(oid, "Target Week", day0)
    if week is not None:
        counts["target_week"] += 1
        return min(max(week / 1000.0, vmin), vmax)
    if res.scalar(oid, "End Effects Method", day0) == 2:
        counts["recycle"] += 1
        return v0
    return None


def _price_end_volume(out: dict[str, list[dict[str, Any]]], water_value: float) -> None:
    """Opt-in: end target = start volume, shortfall at the water value.

    Applies to reservoirs without a source-data ``efin`` (see
    :func:`_end_volume`); those keep their hard target.

    ``efin_cost`` [$/hm³] = water value [$/MWh] × the MWh one hm³ makes
    on its best path down the cascade (largest sum of production factors
    along a path × 10⁶/3600; parallel units are alternatives).
    Reservoirs with no turbine below (tail ponds, weirs) use one
    1 MW/(m³/s) unit so their shortfall is still priced.
    """
    arcs = [
        (w["junction_a"], w.get("junction_b"), 0.0)
        for w in out["waterway_array"]
        if not w["name"].startswith("pump_")
    ] + [
        (t["junction_a"], t.get("junction_b"), float(t["production_factor"]))
        for t in out["turbine_array"]
    ]
    energy = _downstream_energy([r["junction"] for r in out["reservoir_array"]], arcs)
    for r in out["reservoir_array"]:
        if "efin" in r:
            continue
        e = energy.get(r["junction"], 0.0) or MWH_PER_HM3_PER_PF
        r["efin"] = r["eini"]
        cost = round(water_value * e, 3)
        if cost > 0.0:
            # 0 is never written: a bare ``efin_cost: 0`` is an input error
            # in gtopt (#1104); no cost keeps the end target hard.
            r["efin_cost"] = cost


# ---------------------------------------------------------------------------
# Writer + CLI
# ---------------------------------------------------------------------------


def write_case(case: IspCase, out_dir: Path, name: str) -> Path:
    """Write ``<out_dir>/<name>.json`` and the Parquet field schedules."""
    out_dir.mkdir(parents=True, exist_ok=True)
    for (cls, fld), cols in case.schedules.items():
        if not cols:
            continue
        nb = len(next(iter(cols.values())))
        frames = []
        for uid, arr in sorted(cols.items()):
            frames.append(
                pd.DataFrame(
                    {
                        "stage": np.ones(nb, dtype=np.int32),
                        "block": np.arange(1, nb + 1, dtype=np.int32),
                        "uid": np.full(nb, uid, dtype=np.int32),
                        "value": np.round(np.asarray(arr, dtype=np.float64), 6),
                    }
                )
            )
        if cls == "Flow":
            for f in frames:
                f.insert(0, "scenario", np.ones(len(f), dtype=np.int32))
        d = out_dir / cls
        d.mkdir(parents=True, exist_ok=True)
        pd.concat(frames, ignore_index=True).to_parquet(
            d / f"{fld}.parquet", index=False
        )
    path = out_dir / f"{name}.json"
    with path.open("w", encoding="utf-8") as fh:
        json.dump(case.planning, fh, indent=1, allow_nan=False)
        fh.write("\n")
    return path


#: Registry entry (``gtopt_operators/aemo/sources.toml``) of the ISP model:
#: the publication page and AEMO's copyright terms.  The model and its
#: traces are not redistributable, so the provenance only cites them.
_ISP_DATASET = ("aemo", "isp_model")


def git_revision() -> str | None:
    """Commit of the converter checkout (``None`` outside a git tree)."""
    try:
        out = subprocess.run(
            ["git", "rev-parse", "HEAD"],  # noqa: S607 - tool resolved on PATH
            cwd=Path(__file__).resolve().parent,
            capture_output=True,
            text=True,
            check=True,
            timeout=10,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    return out.stdout.strip() or None


def _sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _isp_source_citation() -> dict[str, Any]:
    """Publisher, page and terms of the ISP model, from the AEMO registry."""
    # pylint: disable-next=import-outside-toplevel
    from gtopt_operators.registry import load_registry

    reg = load_registry(_ISP_DATASET[0])
    ds = reg.dataset(_ISP_DATASET[1])
    return {
        "publisher": reg.operator.name,
        "dataset": ds.description,
        "page": ds.page,
        "terms": ds.terms,
        "redistributable": ds.redistributable,
    }


def _public_args(argv: Sequence[str]) -> list[str]:
    """``argv`` with local paths reduced to their basenames."""
    path_opts = {"-t", "--trace-root", "-o", "--output-dir", "--odp-augmentations"}
    out: list[str] = []
    take_path = False
    for i, a in enumerate(argv):
        if take_path or (i == 0 and not a.startswith("-")):
            out.append(Path(a).name)
        elif "=" in a and a.split("=", 1)[0] in path_opts:
            opt, val = a.split("=", 1)
            out.append(f"{opt}={Path(val).name}")
        else:
            out.append(a)
        take_path = a in path_opts
    return out


def build_provenance(
    case: IspCase, opts: IspCaseOptions, argv: Sequence[str] = ()
) -> dict[str, Any]:
    """The ``<name>.provenance.json`` sidecar of an ISP dispatch case.

    Cites the source (AEMO page and copyright terms, the scenario XML name
    and sha256, the trace files read) and records how the case was built
    (converter revision, arguments, window).  No source data is copied:
    the ISP model and traces are not redistributable.
    """
    xml = Path(opts.xml)
    return {
        "_comment": (
            "plexos2gtopt.aemo_isp conversion provenance: the cited AEMO "
            "source files and the conversion settings.  Companion to the "
            "planning JSON; not consumed by gtopt."
        ),
        "source": {
            **_isp_source_citation(),
            "xml": xml.name,
            "xml_sha256": _sha256(xml) if xml.is_file() else None,
            "trace_files": list(case.stats.get("trace_files", [])),
            "missing_traces": list(case.stats.get("missing_traces", [])),
        },
        "converter": {
            "tool": "python -m plexos2gtopt.aemo_isp",
            "gtopt_revision": git_revision(),
            "args": _public_args(list(argv)),
        },
        "window": {
            "start": opts.start.isoformat(),
            "days": opts.days,
            "blocks": case.stats.get("blocks"),
        },
    }


def write_provenance(provenance: dict[str, Any], out_dir: Path, name: str) -> Path:
    """Write ``<out_dir>/<name>.provenance.json``."""
    path = out_dir / f"{name}.provenance.json"
    path.write_text(json.dumps(provenance, indent=2) + "\n", encoding="utf-8")
    return path


def add_missing_traces_argument(p: argparse.ArgumentParser) -> None:
    """``--missing-traces {error,zero}``."""
    p.add_argument(
        "--missing-traces",
        choices=("error", "zero"),
        default="error",
        help="a Data File trace referenced by the model but absent from "
        "the trace roots (or a yearly trace without the element's column): "
        "'error' (default) fails listing all of them; 'zero' zero-fills "
        "them (the old behaviour; demand / capacity / inflow become 0)",
    )


def _parse_args(argv: Sequence[str] | None) -> argparse.Namespace:
    p = argparse.ArgumentParser(
        prog="python -m plexos2gtopt.aemo_isp",
        description="Build an hourly gtopt dispatch case from an AEMO ISP PLEXOS XML.",
    )
    p.add_argument(
        "xml", type=Path, help="scenario XML (e.g. '2026 ISP Step Change Model.xml')"
    )
    p.add_argument(
        "-t",
        "--trace-root",
        type=Path,
        action="append",
        default=[],
        help="directory searched for Traces\\<kind>\\<file>.csv (repeatable; "
        "the XML's folder is always searched first)",
    )
    add_missing_traces_argument(p)
    p.add_argument("-s", "--start", required=True, help="first day, YYYY-MM-DD")
    p.add_argument("-d", "--days", type=int, default=7)
    p.add_argument("-o", "--output-dir", type=Path, required=True)
    p.add_argument("-n", "--name", default=None, help="case name (JSON stem)")
    p.add_argument(
        "--no-hydro", action="store_true", help="hydro generators without water balance"
    )
    p.add_argument(
        "--hydro-water-value",
        type=float,
        default=None,
        help="opt-in water value [$/MWh]: reservoirs without a source-data "
        "end target (Target Week / Recycle) get efin = start volume, a "
        "shortfall priced at value × MWh per hm³ down the cascade (default: "
        "none, the end volume is free)",
    )
    p.add_argument(
        "--hydro-end",
        choices=("hold", "free"),
        default="hold",
        help="reservoirs without a source-data end target (End Effects Method "
        "Free / unset): hold = hard efin = start volume, no price (default); "
        "free = no end condition",
    )
    p.add_argument("--no-batteries", action="store_true")
    p.add_argument("--demand-fail-cost", type=float, default=None)
    add_spill_om_cost_argument(p)
    g = p.add_argument_group(
        "PLEXOS constraints, purchasers, hydrogen, emissions (default: all on)"
    )
    g.add_argument(
        "--no-isp-constraints",
        action="store_true",
        help="do not convert PLEXOS Constraint objects (REZ / group / special "
        "limits); H2 consumption is still governed by --no-purchasers",
    )
    g.add_argument(
        "--no-purchasers",
        action="store_true",
        help="no PLEXOS purchasers (electrolysers, fixed industrial loads) and "
        "no H2 consumption constraints",
    )
    g.add_argument(
        "--no-emissions", action="store_true", help="no emission accounting / budgets"
    )
    g.add_argument(
        "--no-fuel-offtake",
        action="store_true",
        help="keep fuel cost folded into gcost; no gas-zone offtake limits",
    )
    g.add_argument(
        "--no-rez-buses",
        action="store_true",
        help="keep REZ export/import limits as user constraints instead of "
        "REZ buses with radial lines",
    )
    g.add_argument(
        "--legacy",
        action="store_true",
        help="all of the above off: reproduces the pre-constraint converter output",
    )
    g.add_argument(
        "--h2-model",
        choices=("native", "demand"),
        default="native",
        help="native: electrolyser CarrierConverter -> HydrogenNode -> "
        "HydrogenDemand (needs a gtopt with HydrogenDemand); demand: "
        "electrolysers as Demand + window-sum user constraint (PLEXOS form)",
    )
    g.add_argument(
        "--long-periods",
        choices=("skip", "prorate"),
        default="skip",
        help="period RHS longer than one month (RHS Year / RHS Custom policy "
        "targets, emission budgets): skip = not enforced (budgets tracked "
        "without cap), prorate = enforce the share pro-rated to the window",
    )
    g.add_argument(
        "--electrolyser-kwh-per-kg",
        type=float,
        default=isp_c.DEFAULT_ELECTROLYSER_KWH_PER_KG,
        help="electrolyser specific consumption [kWh_e/kg H2] used for the H2 "
        "efficiency; required when the case has hydrogen targets (no "
        "default: take it from the AEMO IASR workbook, not redistributable; "
        "see `gtopt-fetch aemo info iasr_workbook`)",
    )
    g.add_argument(
        "--odp-augmentations",
        type=Path,
        default=None,
        metavar="XLSX",
        help="published ISP outlook workbook (e.g. '2026 ISP - Step Change - "
        "Core.xlsx', read only): add the network augmentations built in the "
        "--odp-cdp development path by the week's financial year to the REZ / "
        "group limits (default: XML Units, i.e. none built)",
    )
    g.add_argument(
        "--odp-cdp",
        default=odp_mod.DEFAULT_CDP,
        help="candidate development path read from --odp-augmentations "
        "(default %(default)s, the 2026 ISP optimal development path)",
    )
    p.add_argument("-l", "--log-level", default="INFO")
    return p.parse_args(argv)


def main(argv: Sequence[str] | None = None) -> int:
    args = _parse_args(argv)
    logging.basicConfig(
        level=args.log_level, format="%(asctime)s %(levelname)s %(message)s"
    )
    start = date.fromisoformat(args.start)
    name = args.name or f"isp_{start.strftime('%Y%m%d')}_{args.days}d"
    opts = IspCaseOptions(
        xml=args.xml,
        trace_roots=[args.xml.parent, *args.trace_root],
        start=start,
        days=args.days,
        name=name,
        include_hydro=not args.no_hydro,
        hydro_extras=not args.legacy,
        hydro_end=args.hydro_end,
        hydro_water_value=args.hydro_water_value,
        include_batteries=not args.no_batteries,
        demand_fail_cost=args.demand_fail_cost,
        missing_traces=args.missing_traces,
        spill_om_cost=args.spill_om_cost,
        isp=isp_c.ConstraintOptions(
            constraints=not (args.no_isp_constraints or args.legacy),
            purchasers=not (args.no_purchasers or args.legacy),
            emissions=not (args.no_emissions or args.legacy),
            fuels=not (args.no_fuel_offtake or args.legacy),
            rez_buses=not (args.no_rez_buses or args.legacy),
            h2_model=args.h2_model,
            long_periods=args.long_periods,
            electrolyser_kwh_per_kg=args.electrolyser_kwh_per_kg,
            generator_extras=not args.legacy,
            odp=(
                odp_mod.load_outlook(args.odp_augmentations, args.odp_cdp)
                if args.odp_augmentations is not None
                else None
            ),
        ),
    )
    try:
        case = build_dispatch_case(opts)
    except MissingTraceError as exc:
        logger.error("%s", exc)
        return 1
    path = write_case(case, args.output_dir, name)
    write_provenance(
        build_provenance(case, opts, sys.argv[1:] if argv is None else argv),
        args.output_dir,
        name,
    )
    stats_path = args.output_dir / f"{name}.stats.json"
    stats_path.write_text(
        json.dumps(case.stats, indent=1, sort_keys=True, default=_json_default) + "\n"
    )
    logger.info("wrote %s", path)
    logger.info(
        "stats: %s", json.dumps(case.stats, sort_keys=True, default=_json_default)
    )
    return 0


def _json_default(o: Any) -> Any:
    if isinstance(o, (np.floating, np.integer)):
        return o.item()
    if isinstance(o, float) and math.isnan(o):
        return None
    raise TypeError(type(o))


if __name__ == "__main__":
    raise SystemExit(main())
