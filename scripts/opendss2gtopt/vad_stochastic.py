# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Two-stage stochastic VAD on transmission price scenarios.

A gtopt **transmission** run (monolithic or SDDP simulation, several
scenarios) gives the LMP (``Bus/balance_dual``, USD/MWh, not weighted by
probability or discount) of every bus, scenario and block.  This module
maps the LMP of the T/D boundary bus onto the time grid of a **VAD case**
(peak day, typical days or years x typical days) and writes a
stochastic VAD case:

* investments (the capacity columns) are shared by all scenarios, so
  they are first-stage decisions; operation (losses, DER and battery
  dispatch, curtailment, ENS) is per scenario, weighted by
  ``probability_factor``;
* gtopt's ``Generator.gcost`` is a (stage, block) schedule, so the
  scenario price enters through one import generator per scenario,
  priced at that scenario's LMP and switched on only in its own
  scenario by a ``GeneratorProfile`` (a (scenario, stage, block)
  schedule: 1 in its scenario, 0 elsewhere);
* exports (optional, ``export_cap``) are one price-sensitive demand
  per scenario at the boundary, ``fcost`` = the scenario LMP, gated the
  same way.  An unserved export costs ``fcost``, so the objective
  carries the constant ``sum fcost x lmax`` over all blocks and
  scenarios; :func:`export_offset` returns it and the reports remove it.
  The converter's own export sink at a re-priced boundary bus (Demand
  ``source_export``, valued at the static ``sink_price``) is removed:
  the scenario LMP, not the static import cost, prices exports here.

**Time alignment** (VAD stage = (year, typical day) of 24 hourly blocks,
or any grid; the transmission stages are placed on a calendar by their
cumulative block hours):

* year: VAD year ``y`` takes the transmission stages that overlap hours
  ``[(y + year_offset) x 8760, +8760)``, each block weighted by its
  duration times the overlapped fraction of its stage.  Past the
  transmission horizon the last year is held.
* ``index``: same stage and block counts on both sides, mapped 1:1.
* ``hour``: hourly chronological transmission blocks (duration 1 h);
  the VAD block at hour ``h`` of its day gets the duration-weighted mean
  LMP of the transmission hours ``h`` of the year.
* ``rank``: any transmission blocks (e.g. PLP load blocks).  The VAD
  blocks of the year are sorted by their total demand and the
  transmission blocks by price, both as duration curves; each VAD block
  gets the mean price of the matching slice of the price-duration curve
  (load rank = price rank; the duration-weighted mean is preserved).
* ``mean``: one duration-weighted mean per (scenario, year).
* ``auto``: ``index`` when the grids match, else ``hour`` when every
  transmission block lasts 1 h and every VAD stage has 24 blocks, else
  ``rank``.

**Scenario reduction** (:func:`reduce_scenarios`): k-medoids on the
mapped price profiles (distance weighted by the VAD block durations),
the scenarios of the highest and the lowest mean price always kept as
medoids; each medoid carries the probability of its cluster.

**Value of the stochastic solution** (:func:`evaluate`): RP (the
stochastic optimum), EV (the mean-price plan), EEV (the stochastic case
with the EV plan pinned), WS (each scenario with perfect foresight);
VSS = EEV - RP and EVPI = RP - WS.
"""

from __future__ import annotations

import argparse
import copy
import csv
import json
import logging
import math
import sys
from collections.abc import Callable, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np

from gtopt_shared.case_reader import TimeGrid
from gtopt_shared.gtopt_binary import require_gtopt_binary
from gtopt_shared.results_reader import GtoptResults

from .vad_scenarios import (
    ClimateSet,
    JointScenario,
    apply_climate,
    climate_from_manifest,
    climate_offset,
    features,
    joint_tree,
    load_climate,
    load_manifest,
    manifest_links,
)
from .vad_time import stage_years

log = logging.getLogger(__name__)

HOURS_PER_YEAR = 8760.0
MODES = ("auto", "index", "hour", "rank", "mean")
STOCHASTICITY = ("price", "climate", "joint")
# (scenario, stage, block) schedules that must have one row per scenario
STB_FIELDS = (
    "profile",
    "discharge",
    "ambient_temperature",
    "wind_speed",
    "wind_direction",
    "solar_irradiance",
    "rating",
    "rating_emergency",
)
# system array -> PAMPL class of its capacity columns
CAP_CLASSES = {
    "generator_array": ("Generator", "generator"),
    "line_array": ("Line", "line"),
    "battery_array": ("Battery", "battery"),
    "converter_array": ("Converter", "converter"),
    "demand_array": ("Demand", "demand"),
}


# ── transmission prices ─────────────────────────────────────────────────


@dataclass
class TransmissionPrices:
    """LMPs of a transmission run: ``uid -> (n_scenarios, n_blocks)``."""

    grid: TimeGrid
    lmp: dict[int, np.ndarray]
    bus_uid: dict[str, int]

    @property
    def probabilities(self) -> np.ndarray:
        """Scenario probabilities, normalised to sum 1."""
        p = np.asarray(self.grid.probabilities, dtype=float)
        tot = float(p.sum())
        if tot <= 0.0:
            raise ValueError("transmission scenario probabilities sum to 0")
        return p / tot

    def of(self, bus: str | int) -> np.ndarray:
        """The LMP array of a bus given by name or uid."""
        key = str(bus)
        uid = self.bus_uid.get(key)
        if uid is None and key.lstrip("-").isdigit():
            uid = int(key)
        if uid is None or uid not in self.lmp:
            raise KeyError(f"transmission bus '{bus}' has no balance dual")
        return self.lmp[uid]

    def stage_spans(self) -> list[tuple[float, float]]:
        """``(start, end)`` hour of every transmission stage."""
        dur = self.grid.durations
        out = []
        t = 0.0
        for st in self.grid.stages:
            h = sum(dur[st.first_block : st.first_block + st.count_block])
            out.append((t, t + h))
            t += h
        return out


def read_transmission(
    out_dir: str | Path, planning: dict[str, Any] | None = None
) -> TransmissionPrices:
    """LMPs of every bus of a gtopt output directory.

    *planning* defaults to ``<out_dir>/planning.json`` (gtopt writes it).
    """
    out = Path(out_dir)
    if planning is None:
        planning = json.loads((out / "planning.json").read_text(encoding="utf-8"))
    grid = TimeGrid.from_planning(planning)
    res = GtoptResults(out, grid)
    lmp = res.blocks("Bus", "balance_dual")
    if not lmp:
        raise ValueError(f"{out}: no Bus/balance_dual output")
    names = {
        str(b["name"]): int(b["uid"])
        for b in planning.get("system", {}).get("bus_array", [])
        if "name" in b and "uid" in b
    }
    return TransmissionPrices(grid=grid, lmp=lmp, bus_uid=names)


# ── VAD time grid ───────────────────────────────────────────────────────


@dataclass
class VadGrid:
    """Blocks of a VAD planning with their year, hour and load."""

    stage_of: list[int]  # VAD stage index of each global block
    local: list[int]  # block index inside its stage
    year: list[int]  # horizon year (0-based) of each block
    duration: list[float]
    load: list[float]  # total demand lmax of each block [MW]
    counts: list[int]  # blocks per stage

    @property
    def n(self) -> int:
        """Number of blocks."""
        return len(self.duration)


def _sched_at(value: Any, stage: int, block: int) -> float:
    """A scalar or ``[stage][block]`` schedule at one cell (0 when absent)."""
    if value is None or isinstance(value, str):
        return 0.0
    if not isinstance(value, list):
        return float(value)
    row = value[min(stage, len(value) - 1)]
    if not isinstance(row, list):
        return float(row)
    return float(row[min(block, len(row) - 1)])


def vad_grid(planning: dict[str, Any]) -> VadGrid:
    """The block layout of a VAD planning."""
    sim = planning["simulation"]
    blocks = sim["block_array"]
    stages = sim.get("stage_array") or [{"first_block": 0, "count_block": len(blocks)}]
    years = stage_years(planning) if sim.get("stage_array") else [0]
    g = VadGrid([], [], [], [], [], [])
    demands = planning["system"].get("demand_array", [])
    for k, st in enumerate(stages):
        f, n = int(st.get("first_block", 0)), int(st.get("count_block", len(blocks)))
        g.counts.append(n)
        for j in range(n):
            g.stage_of.append(k)
            g.local.append(j)
            g.year.append(years[k])
            g.duration.append(float(blocks[f + j].get("duration", 1.0)))
            g.load.append(sum(_sched_at(d.get("lmax"), k, j) for d in demands))
    return g


def _year_weights(tp: TransmissionPrices, year: int) -> np.ndarray:
    """Weight of every transmission block in calendar year *year*."""
    spans = tp.stage_spans()
    horizon_years = max(1, math.ceil(spans[-1][1] / HOURS_PER_YEAR - 1e-9))
    y = min(year, horizon_years - 1)
    lo, hi = y * HOURS_PER_YEAR, (y + 1) * HOURS_PER_YEAR
    w = np.zeros(tp.grid.n_blocks)
    dur = np.asarray(tp.grid.durations, dtype=float)
    for st, (a, b) in zip(tp.grid.stages, spans):
        ov = max(0.0, min(b, hi) - max(a, lo))
        if ov <= 0.0 or b <= a:
            continue
        sl = slice(st.first_block, st.first_block + st.count_block)
        w[sl] = dur[sl] * ov / (b - a)
    if w.sum() <= 0.0:  # a horizon shorter than one year: take it all
        w = dur.copy()
    return w


def pick_mode(tp: TransmissionPrices, vg: VadGrid, mode: str) -> str:
    """Resolve ``auto`` (see the module doc)."""
    if mode != "auto":
        if mode not in MODES:
            raise ValueError(f"unknown mode '{mode}'")
        return mode
    if [st.count_block for st in tp.grid.stages] == vg.counts:
        return "index"
    hourly = all(abs(d - 1.0) < 1e-9 for d in tp.grid.durations)
    if hourly and all(c == 24 for c in vg.counts):
        return "hour"
    return "rank"


def _hour_of_block(tp: TransmissionPrices) -> np.ndarray:
    """Hour of day (0..23) at the start of every transmission block."""
    out = np.zeros(tp.grid.n_blocks, dtype=int)
    dur = tp.grid.durations
    for st in tp.grid.stages:
        t = 0.0
        for b in range(st.first_block, st.first_block + st.count_block):
            out[b] = int(math.floor(t + 1e-9)) % 24
            t += dur[b]
    return out


def _rank_map(
    price: np.ndarray, w: np.ndarray, vad_load: list[float], vad_w: list[float]
) -> list[float]:
    """Price-duration slice of every VAD block (load rank = price rank)."""
    keep = w > 0
    p, ww = price[keep], w[keep]
    order = np.argsort(-p, kind="stable")
    p, ww = p[order], ww[order]
    edges = np.concatenate([[0.0], np.cumsum(ww) / ww.sum()])
    vw = np.asarray(vad_w, dtype=float)
    vorder = sorted(range(len(vad_load)), key=lambda i: -vad_load[i])
    out = [0.0] * len(vad_load)
    acc = 0.0
    tot = float(vw.sum())
    for i in vorder:
        a, b = acc, acc + vw[i] / tot
        acc = b
        ov = np.clip(np.minimum(edges[1:], b) - np.maximum(edges[:-1], a), 0.0, None)
        s = float(ov.sum())
        out[i] = float((ov * p).sum() / s) if s > 0 else float(p[-1])
    return out


def map_prices(
    tp: TransmissionPrices,
    lmp: np.ndarray,
    vg: VadGrid,
    *,
    mode: str = "auto",
    year_offset: int = 0,
) -> np.ndarray:
    """``(n_scenarios, n_vad_blocks)`` VAD prices of one boundary bus."""
    mode = pick_mode(tp, vg, mode)
    ns = lmp.shape[0]
    out = np.zeros((ns, vg.n))
    if mode == "index":
        if [st.count_block for st in tp.grid.stages] != vg.counts:
            raise ValueError("index mode needs the same stages and blocks")
        return lmp.astype(float).copy()
    hours = _hour_of_block(tp) if mode == "hour" else None
    for y in sorted(set(vg.year)):
        idx = [i for i in range(vg.n) if vg.year[i] == y]
        w = _year_weights(tp, y + year_offset)
        for s in range(ns):
            price = lmp[s]
            if mode == "mean":
                out[s, idx] = float((price * w).sum() / w.sum())
            elif mode == "hour":
                if hours is None:
                    raise ValueError("mode 'hour' needs the block hours")
                for i in idx:
                    hw = w * (hours == vg.local[i] % 24)
                    out[s, i] = float((price * hw).sum() / hw.sum())
            else:
                vals = _rank_map(
                    price,
                    w,
                    [vg.load[i] for i in idx],
                    [vg.duration[i] for i in idx],
                )
                out[s, idx] = vals
    return out


# ── scenario reduction ──────────────────────────────────────────────────


def reduce_scenarios(
    profiles: np.ndarray,
    probs: Sequence[float],
    k: int,
    weights: Sequence[float] | None = None,
    max_iter: int = 100,
    keep: Sequence[int] = (),
) -> tuple[list[int], list[float]]:
    """k-medoids on scenario profiles; returns ``(medoids, probabilities)``.

    The scenarios with the highest and lowest weighted mean, and those
    in *keep* (extreme weather, drought or fire years), are always
    medoids (*keep* first, up to *k*).  Deterministic: farthest-point start, then alternate
    assignment and medoid update (probability-weighted) until stable.
    """
    x = np.asarray(profiles, dtype=float)
    p = np.asarray(probs, dtype=float)
    p = p / p.sum()
    n = x.shape[0]
    if k >= n:
        return list(range(n)), [float(v) for v in p]
    if k < 1:
        raise ValueError("k must be >= 1")
    w = np.ones(x.shape[1]) if weights is None else np.asarray(weights, dtype=float)
    w = w / w.sum()
    d = np.sqrt(((x[:, None, :] - x[None, :, :]) ** 2 * w).sum(axis=2))
    mean = (x * w).sum(axis=1)
    fixed: list[int] = list(dict.fromkeys(int(i) for i in keep))[:k]
    if k > 1 and len(fixed) < k:  # one medoid is the central scenario, not an extreme
        for i in (int(np.argmax(mean)), int(np.argmin(mean))):
            if i not in fixed and len(fixed) < k:
                fixed.append(i)
    med = list(fixed[:k]) or [int(np.argmin((d * p[:, None]).sum(axis=0)))]
    while len(med) < k:
        far = d[:, med].min(axis=1)
        far[med] = -1.0
        med.append(int(np.argmax(far)))
    for _ in range(max_iter):
        assign = np.asarray(med)[np.argmin(d[:, med], axis=1)]
        new = []
        for m in med:
            members = np.flatnonzero(assign == m)
            if m in fixed or len(members) == 0:
                new.append(m)
                continue
            cost = (d[np.ix_(members, members)] * p[members][:, None]).sum(axis=0)
            new.append(int(members[int(np.argmin(cost))]))
        if new == med:
            break
        med = new
    assign = np.asarray(med)[np.argmin(d[:, med], axis=1)]
    return med, [float(p[assign == m].sum()) for m in med]


# ── stochastic case ─────────────────────────────────────────────────────


def _rows(vg: VadGrid, flat: Sequence[float]) -> list[list[float]]:
    """A flat per-block list as a ``[stage][block]`` schedule."""
    rows: list[list[float]] = [[] for _ in vg.counts]
    for i, v in enumerate(flat):
        rows[vg.stage_of[i]].append(round(float(v), 6))
    return rows


def _gate(vg: VadGrid, ns: int, k: int) -> list[list[list[float]]]:
    """(scenario, stage, block) profile: 1 in scenario *k*, 0 elsewhere."""
    return [[[1.0 if s == k else 0.0] * n for n in vg.counts] for s in range(ns)]


def broadcast_scenarios(system: dict[str, Any], ns: int) -> None:
    """Give every one-scenario (scenario, stage, block) schedule *ns* rows."""
    for key, arr in system.items():
        if not key.endswith("_array") or not isinstance(arr, list):
            continue
        for el in arr:
            if not isinstance(el, dict):
                continue
            for fld in STB_FIELDS:
                v = el.get(fld)
                if isinstance(v, str):
                    raise ValueError(
                        f"{key} '{el.get('name')}': file-backed '{fld}' cannot "
                        "be broadcast to the price scenarios"
                    )
                if isinstance(v, list) and _depth(v) >= 3 and len(v) == 1:
                    el[fld] = [copy.deepcopy(v[0]) for _ in range(ns)]


def _depth(v: Any) -> int:
    """Nesting depth of a list schedule (0 for a scalar)."""
    d = 0
    while isinstance(v, list) and v:
        d += 1
        v = v[0]
    return d


def _next(arr: list[dict[str, Any]]) -> int:
    return max([int(e["uid"]) for e in arr] + [0]) + 1


def stochastic_case(
    planning: dict[str, Any],
    prices: dict[str, np.ndarray],
    probs: Sequence[float],
    *,
    export_cap: float = 0.0,
    names: Sequence[str] | None = None,
) -> dict[str, Any]:
    """The VAD planning with one price scenario per row of *prices*.

    *prices* maps each import generator (by name) to its
    ``(n_scenarios, n_vad_blocks)`` price.  With one scenario the
    generator keeps its name and no profile is added.
    """
    pl = copy.deepcopy(planning)
    vg = vad_grid(pl)
    p = np.asarray(probs, dtype=float)
    p = p / p.sum()
    ns = len(p)
    sim = pl["simulation"]
    sim["scenario_array"] = [
        {
            "uid": s + 1,
            "name": names[s] if names else f"s{s + 1}",
            "probability_factor": round(float(p[s]), 12),
        }
        for s in range(ns)
    ]
    system = pl["system"]
    if ns > 1:
        broadcast_scenarios(system, ns)
    gens = system.setdefault("generator_array", [])
    gprof = system.setdefault("generator_profile_array", [])
    dems = system.setdefault("demand_array", [])
    dprof = system.setdefault("demand_profile_array", [])
    for gname, arr in prices.items():
        if arr.shape != (ns, vg.n):
            raise ValueError(f"prices of '{gname}': shape {arr.shape} != {(ns, vg.n)}")
        pos = next((i for i, g in enumerate(gens) if str(g["name"]) == gname), None)
        if pos is None:
            raise KeyError(f"VAD case has no generator '{gname}'")
        base = gens.pop(pos)
        sinks = _drop_static_sinks(dems, str(base["bus"]))
        could_export = sinks or float(base.get("pmin", 0.0) or 0.0) < 0.0
        if could_export and export_cap <= 0.0:
            log.warning("'%s' could export; exports are off (export_cap = 0)", gname)
        pmax = float(base.get("pmax", 1.0e4))
        for s in range(ns):
            g = copy.deepcopy(base)
            g["uid"] = int(base["uid"]) if s == 0 else _next(gens + [base])
            g["name"] = gname if ns == 1 else f"{gname}_s{s + 1}"
            g["pmin"] = 0.0
            g["gcost"] = _rows(vg, arr[s])
            if ns > 1:
                g["capacity"] = pmax
                gprof.append(
                    {
                        "uid": _next(gprof + dprof),
                        "name": f"{g['name']}_gate",
                        "generator": g["name"],
                        "profile": _gate(vg, ns, s),
                    }
                )
            gens.insert(pos + s, g)
            if export_cap > 0.0:
                d: dict[str, Any] = {
                    "uid": _next(dems),
                    "name": f"{g['name']}_export",
                    "bus": base["bus"],
                    "lmax": export_cap,
                    "capacity": export_cap,
                    "fcost": _rows(vg, arr[s]),
                    "type": "export",
                }
                dems.append(d)
                if ns > 1:
                    dprof.append(
                        {
                            "uid": _next(gprof + dprof),
                            "name": f"{d['name']}_gate",
                            "demand": d["name"],
                            "profile": _gate(vg, ns, s),
                        }
                    )
    for key in ("generator_profile_array", "demand_profile_array"):
        if not system[key]:
            del system[key]
    return pl


def _drop_static_sinks(dems: list[dict[str, Any]], bus: str) -> list[str]:
    """Remove the static-price export sinks on *bus*; return their names.

    The converter values the substation's exports at a fixed
    ``sink_price``; under price scenarios the boundary LMP prices them
    (the per-scenario ``fcost`` exports of :func:`stochastic_case`).
    """
    drop = [
        d
        for d in dems
        if d.get("type") == "export" and "sink_price" in d and str(d.get("bus")) == bus
    ]
    for d in drop:
        dems.remove(d)
    if drop:
        log.info(
            "removed the static export sink(s) %s at bus '%s'",
            ", ".join(str(d["name"]) for d in drop),
            bus,
        )
    return [str(d["name"]) for d in drop]


def stage_discount(planning: dict[str, Any]) -> list[float]:
    """gtopt's discount factor of every stage (start hour, ``discount_factor``)."""
    sim = planning["simulation"]
    rate = sim.get("annual_discount_rate")
    if rate is None:
        rate = planning.get("options", {}).get("annual_discount_rate", 0.0)
    rate = float(rate or 0.0)
    blocks = sim["block_array"]
    stages = sim.get("stage_array") or [{"first_block": 0, "count_block": len(blocks)}]
    out = []
    t0 = 0.0
    for st in stages:
        f, n = int(st.get("first_block", 0)), int(st.get("count_block", len(blocks)))
        out.append(
            (1.0 + rate) ** (-t0 / HOURS_PER_YEAR)
            * float(st.get("discount_factor", 1.0))
        )
        t0 += sum(float(b.get("duration", 1.0)) for b in blocks[f : f + n])
    return out


def export_offset(planning: dict[str, Any]) -> float:
    """Constant ``sum p_s d_b delta_b fcost lmax`` of the export demands."""
    vg = vad_grid(planning)
    disc = stage_discount(planning)
    scen = planning["simulation"].get("scenario_array") or [{"probability_factor": 1}]
    p = np.asarray([float(s.get("probability_factor", 1.0)) for s in scen])
    p = p / p.sum()
    total = 0.0
    for d in planning["system"].get("demand_array", []):
        # Only the fcost-priced exports carry a constant: a sink_price
        # sink has no failure variable, so its unused headroom costs 0.
        if d.get("type") != "export" or "fcost" not in d:
            continue
        for i in range(vg.n):
            k = vg.stage_of[i]
            fc = _sched_at(d["fcost"], k, vg.local[i])
            lmax = _sched_at(d.get("lmax"), k, vg.local[i])
            total += float(p.sum()) * vg.duration[i] * disc[k] * fc * lmax
    return total


def pin_plan(planning: dict[str, Any], plan: dict[str, list[float]]) -> dict[str, Any]:
    """Copy of *planning* whose capacity is pinned to *plan* (``array:name``)."""
    pl = copy.deepcopy(planning)
    system = pl["system"]
    sim = pl["simulation"]
    blocks = sim["block_array"]
    stages = sim.get("stage_array") or [
        {"uid": 1, "first_block": 0, "count_block": len(blocks)}
    ]
    uc = system.setdefault("user_constraint_array", [])
    for key, caps in plan.items():
        arr, name = key.split(":", 1)
        cls = CAP_CLASSES[arr][1]
        for k, (st, v) in enumerate(zip(stages, caps)):
            buid = int(blocks[int(st.get("first_block", 0))].get("uid", 1))
            # the outputs carry ~5 decimals: pin within that rounding
            tol = 6e-6 + 1e-9 * abs(v)
            for sense, rhs in (("<=", v + tol), (">=", v - tol)):
                uc.append(
                    {
                        "uid": _next(uc),
                        "name": f"pin_{name}_{k + 1}_{'ub' if sense == '<=' else 'lb'}",
                        "constraint_type": "raw",
                        "expression": f"{cls}('{name}').capainst {sense} {rhs:.9f}"
                        f", for(stage = {int(st.get('uid', k + 1))}, block = {buid})",
                    }
                )
    return pl


# ── solving and the value of the stochastic solution ────────────────────


@dataclass
class Outcome:
    """One solved case: total, investment and operation (offset removed)."""

    total: float
    investment: float
    plan: dict[str, list[float]]
    seconds: float

    @property
    def operation(self) -> float:
        """Total minus investment."""
        return self.total - self.investment


SolveFn = Callable[[dict[str, Any], str], tuple[float, Path, float]]


def outcome(planning: dict[str, Any], obj: float, out: Path, seconds: float) -> Outcome:
    """Split a solved case into investment and operation; read its plan."""
    res = GtoptResults(out, TimeGrid.from_planning(planning))
    # capacost_sol is a rate [USD/h]: the objective weighs it by the
    # stage duration and discount factor
    vg = vad_grid(planning)
    hours = [0.0] * len(vg.counts)
    for i in range(vg.n):
        hours[vg.stage_of[i]] += vg.duration[i]
    disc = [d * h for d, h in zip(stage_discount(planning), hours)]
    inv = 0.0
    plan: dict[str, list[float]] = {}
    for arr, (cls, _) in CAP_CLASSES.items():
        costs = res.stages(cls, "capacost_sol")
        caps = res.stages(cls, "capainst_sol")
        for el in planning["system"].get(arr, []):
            uid = int(el["uid"])
            if uid in costs:
                inv += float(np.dot(costs[uid][0], disc[: costs[uid].shape[1]]))
            if "expcap" in el:  # zeros are dropped from the output
                row = caps[uid][0] if uid in caps else np.zeros(len(hours))
                plan[f"{arr}:{el['name']}"] = [round(float(v), 9) for v in row]
    vg2 = vad_grid(planning)
    sd = stage_discount(planning)
    bw = [vg2.duration[i] * sd[vg2.stage_of[i]] for i in range(vg2.n)]
    total = obj - export_offset(planning) - climate_offset(planning, vg2.counts, bw)
    return Outcome(total=total, investment=inv, plan=plan, seconds=seconds)


def evaluate(
    det: dict[str, Any],
    sto: dict[str, Any],
    solve: SolveFn,
    *,
    wait_and_see: bool = True,
    tag: str = "",
) -> dict[str, Any]:
    """RP, EV, EEV, WS, VSS and EVPI of a stochastic VAD case.

    *det* is the mean-price case and *sto* the stochastic one (both from
    :func:`stochastic_case`); ``solve(planning, tag)`` returns
    ``(objective, output_dir, seconds)``.
    """
    rp = outcome(sto, *solve(sto, f"{tag}rp"))
    ev = outcome(det, *solve(det, f"{tag}ev"))
    eev_pl = pin_plan(sto, ev.plan)
    eev = outcome(eev_pl, *solve(eev_pl, f"{tag}eev"))
    res: dict[str, Any] = {
        "scenarios": len(sto["simulation"]["scenario_array"]),
        "rp": rp.__dict__,
        "ev": ev.__dict__,
        "eev": eev.__dict__,
        "vss": eev.total - rp.total,
    }
    if wait_and_see:
        ws = 0.0
        scen = sto["simulation"]["scenario_array"]
        for k, sc in enumerate(scen):
            one = single_scenario(sto, k)
            ws += (
                float(sc["probability_factor"])
                * outcome(one, *solve(one, f"{tag}ws{k + 1}")).total
            )
        res["ws"] = ws
        res["evpi"] = rp.total - ws
    return res


def single_scenario(sto: dict[str, Any], k: int) -> dict[str, Any]:
    """Scenario *k* of a stochastic case alone (probability 1)."""
    pl = copy.deepcopy(sto)
    sim = pl["simulation"]
    sc = sim["scenario_array"][k]
    sim["scenario_array"] = [{**sc, "probability_factor": 1.0}]
    for arr in pl["system"].values():
        if not isinstance(arr, list):
            continue
        for el in arr:
            if not isinstance(el, dict):
                continue
            for fld in STB_FIELDS:
                v = el.get(fld)
                if isinstance(v, list) and v and isinstance(v[0], list) and len(v) > k:
                    if v[0] and isinstance(v[0][0], list):
                        el[fld] = [v[k]]
            for span in (el.get("dlr") or {}).get("critical_spans", []):
                r = span.get("rating")
                if isinstance(r, list) and len(r) > k:
                    span["rating"] = [r[k]]
    return pl


# ── command line ────────────────────────────────────────────────────────


def read_map(path: Path) -> dict[str, str]:
    """``vad_generator,transmission_bus`` CSV (header optional)."""
    out: dict[str, str] = {}
    with open(path, encoding="utf-8") as fh:
        for row in csv.reader(fh):
            if not row or row[0].startswith("#") or row[0] == "vad_generator":
                continue
            out[row[0].strip()] = row[1].strip()
    if not out:
        raise ValueError(f"{path}: empty mapping")
    return out


def import_generators(planning: dict[str, Any]) -> list[str]:
    """Names of the VAD case's import (boundary) generators."""
    return [
        str(g["name"])
        for g in planning["system"].get("generator_array", [])
        if g.get("type") == "import"
    ]


def build_cases(
    vad: dict[str, Any],
    tp: TransmissionPrices,
    mapping: dict[str, str],
    *,
    mode: str = "auto",
    year_offset: int = 0,
    k: int | None = None,
    export_cap: float = 0.0,
    climate: ClimateSet | None = None,
    stochasticity: str = "joint",
    risk: dict[str, Any] | None = None,
    links: list[Any] | None = None,
) -> tuple[dict[str, Any], dict[str, Any], dict[str, Any]]:
    """``(expected-value case, stochastic case, info)`` of a VAD planning.

    *stochasticity*: ``price`` (weather at its mean), ``climate``
    (prices at their mean) or ``joint`` (the tree of
    :func:`opendss2gtopt.vad_scenarios.joint_tree`).  *risk* is merged
    into ``model_options`` (e.g. ``risk_measure = cvar``; monolithic
    only).  *links* is the link value (hydrology year) of every
    transmission scenario; default: their ``hydrology`` field.
    """
    if stochasticity not in STOCHASTICITY:
        raise ValueError(f"unknown stochasticity '{stochasticity}'")
    vg = vad_grid(vad)
    tprices = {
        g: map_prices(tp, tp.of(bus), vg, mode=mode, year_offset=year_offset)
        for g, bus in mapping.items()
    }
    tprob = tp.probabilities
    if links is None:
        links = list(tp.grid.hydrologies)
    links = [None if h is None else str(h) for h in links]
    scen = joint_tree(
        list(tprob),
        links,
        climate,
        use_price=stochasticity != "climate",
        use_climate=stochasticity != "price",
    )
    tmean = {g: (a * tprob[:, None]).sum(axis=0) for g, a in tprices.items()}

    def price_of(sc: JointScenario, g: str) -> np.ndarray:
        return tmean[g] if sc.price < 0 else tprices[g][sc.price]

    if k is not None and k < len(scen):
        prof = np.asarray(
            [np.concatenate([price_of(sc, g) for g in mapping]) for sc in scen]
        )
        w = np.tile(np.asarray(vg.duration), len(mapping))
        keep = [i for i, sc in enumerate(scen) if sc.keep]
        if climate is not None and stochasticity != "price":
            f = features(climate, scen)
            if f.shape[1]:
                keep += [int(np.argmax(np.abs(f[:, j]))) for j in range(f.shape[1])]
                scale = float(prof.std()) or 1.0
                prof = np.concatenate([prof, f * scale], axis=1)
                w = np.concatenate([w, np.full(f.shape[1], float(w.mean()))])
        med, pk = reduce_scenarios(
            prof, [sc.probability for sc in scen], k, list(w), keep=keep
        )
        scen = [
            JointScenario(
                scen[m].name, pk[j], scen[m].price, scen[m].weights, scen[m].keep
            )
            for j, m in enumerate(med)
        ]
    probs = np.asarray([sc.probability for sc in scen])
    probs = probs / probs.sum()
    prices = {g: np.asarray([price_of(sc, g) for sc in scen]) for g in mapping}
    mean = {
        g: (a * probs[:, None]).sum(axis=0, keepdims=True) for g, a in prices.items()
    }
    det = stochastic_case(vad, mean, [1.0], export_cap=export_cap, names=["mean"])
    names = [sc.name for sc in scen]
    sto = stochastic_case(vad, prices, probs, export_cap=export_cap, names=names)
    if climate is not None:
        mw: dict[int, float] = {}
        for sc, p in zip(scen, probs):
            for i, wt in sc.weights.items():
                mw[i] = mw.get(i, 0.0) + float(p) * wt
        apply_climate(det, climate, [JointScenario("mean", 1.0, -1, mw)], vg.counts)
        apply_climate(sto, climate, scen, vg.counts)
    for pl in (det, sto):
        if risk:
            pl.setdefault("options", {}).setdefault("model_options", {}).update(risk)
    info = {
        "mode": pick_mode(tp, vg, mode),
        "stochasticity": stochasticity,
        "scenarios": names,
        "probabilities": [float(v) for v in probs],
        "mean_price": {
            g: float(mean[g][0].dot(vg.duration)) / float(sum(vg.duration))
            for g in prices
        },
    }
    return det, sto, info


def _parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="opendss2gtopt-vad-stochastic",
        description="Two-stage stochastic VAD on the LMP scenarios of a gtopt "
        "transmission run (mean-price and stochastic cases, VSS, EVPI).",
    )
    p.add_argument("vad", type=Path, help="VAD planning JSON (e.g. a monolithic case)")
    p.add_argument(
        "transmission", type=Path, help="gtopt output dir of the transmission run"
    )
    p.add_argument("--transmission-planning", type=Path, default=None)
    p.add_argument(
        "--map", type=Path, default=None, help="vad_generator,transmission_bus CSV"
    )
    p.add_argument(
        "--bus", default=None, help="transmission bus of every import generator"
    )
    p.add_argument("--mode", choices=MODES, default="auto")
    p.add_argument("--year-offset", type=int, default=0)
    p.add_argument(
        "--scenarios",
        default=None,
        help="k-medoids reduction: one K or a comma list (sensitivity)",
    )
    p.add_argument(
        "--export-cap", type=float, default=0.0, help="MW sold back at the LMP"
    )
    p.add_argument(
        "--climate", type=Path, default=None, help="realisation file (vad_scenarios)"
    )
    p.add_argument(
        "--manifest",
        type=Path,
        default=None,
        help="gtopt_weather weather_manifest.json (or build dir): the "
        "weather scenarios, linked to the price scenarios by uid",
    )
    p.add_argument(
        "--climate-rules",
        type=Path,
        default=None,
        help="JSON: manifest scenario (uid, name, weather year, default) -> "
        "multipliers",
    )
    p.add_argument(
        "--stochasticity",
        default="joint",
        help="comma list of price, climate, joint (one VSS/EVPI each)",
    )
    p.add_argument("--risk", choices=("expected", "cvar"), default="expected")
    p.add_argument("--cvar-alpha", type=float, default=None)
    p.add_argument("--cvar-weight", type=float, default=None)
    p.add_argument("-o", "--output", type=Path, required=True)
    p.add_argument("--write-only", action="store_true")
    p.add_argument("--no-ws", action="store_true", help="skip the wait-and-see solves")
    p.add_argument(
        "--gtopt",
        default=None,
        help="gtopt binary (default: $GTOPT_BIN, else this install's gtopt)",
    )
    p.add_argument("--solver", default="highs")
    p.add_argument("--threads", type=int, default=1)
    p.add_argument("--lp", action="store_true", help="relax the integer expansion")
    return p


def main(argv: list[str] | None = None) -> int:
    """CLI entry point."""
    args = _parser().parse_args(argv)
    logging.basicConfig(level=logging.INFO, format="%(message)s")
    vad = json.loads(args.vad.read_text(encoding="utf-8"))
    tpl = None
    if args.transmission_planning is not None:
        tpl = json.loads(args.transmission_planning.read_text(encoding="utf-8"))
    tp = read_transmission(args.transmission, tpl)
    if args.map is not None:
        mapping = read_map(args.map)
    elif args.bus is not None:
        mapping = {g: args.bus for g in import_generators(vad)}
    else:
        print("give --map or --bus", file=sys.stderr)
        return 2
    if not mapping:
        print("the VAD case has no import generator", file=sys.stderr)
        return 2
    climate = load_climate(args.climate) if args.climate is not None else None
    links = None
    manifest_id = None
    if args.manifest is not None:
        man = load_manifest(args.manifest)
        manifest_id = man.get("manifest_id")
        rules = None
        if args.climate_rules is not None:
            rules = json.loads(args.climate_rules.read_text(encoding="utf-8"))
        climate = climate_from_manifest(man, rules)
        links = manifest_links(man, list(tp.grid.scenario_uids))
    stoch = [v.strip() for v in str(args.stochasticity).split(",") if v.strip()]
    if climate is None:
        stoch = ["price"]
    risk: dict[str, Any] = {}
    if args.risk == "cvar":
        risk["risk_measure"] = "cvar"
        if args.cvar_alpha is not None:
            risk["cvar_alpha"] = args.cvar_alpha
        if args.cvar_weight is not None:
            risk["cvar_weight"] = args.cvar_weight
    ks: list[int | None] = (
        [int(v) for v in str(args.scenarios).split(",")] if args.scenarios else [None]
    )
    args.output.mkdir(parents=True, exist_ok=True)
    runner = None
    if not args.write_only:
        from .vad_decomp_run import (  # noqa: PLC0415  # pylint: disable=import-outside-toplevel
            GtoptRunner,
        )

        runner = GtoptRunner(
            binary=require_gtopt_binary(args.gtopt),
            workdir=args.output / "work",
            solver=args.solver,
            threads=args.threads,
        )
    results = []
    for st, k in ((st, k) for st in stoch for k in ks):
        det, sto, info = build_cases(
            vad,
            tp,
            mapping,
            mode=args.mode,
            year_offset=args.year_offset,
            k=k,
            export_cap=args.export_cap,
            climate=climate,
            stochasticity=st,
            risk=risk,
            links=links,
        )
        info["manifest_id"] = manifest_id
        tag = f"{st}_k{len(info['scenarios'])}_"
        for name, pl in (("mean", det), ("stochastic", sto)):
            (args.output / f"{tag}{name}.json").write_text(
                json.dumps(pl, indent=1), encoding="utf-8"
            )
        print(f"{tag}: mode {info['mode']}, {len(info['scenarios'])} scenarios")
        if runner is None:
            continue

        def solve(pl: dict[str, Any], t: str) -> tuple[float, Path, float]:
            if runner is None:
                raise RuntimeError("no solver runner")
            s = runner(pl, t, not args.lp)
            return s.obj, s.out, s.seconds

        r = evaluate(det, sto, solve, wait_and_see=not args.no_ws, tag=tag)
        r["info"] = info
        results.append(r)
        print(
            f"{tag}: RP {r['rp']['total']:.2f}  EV {r['ev']['total']:.2f}  "
            f"EEV {r['eev']['total']:.2f}  VSS {r['vss']:.2f}"
            + (f"  WS {r['ws']:.2f}  EVPI {r['evpi']:.2f}" if "ws" in r else "")
        )
    if results:
        (args.output / "results.json").write_text(
            json.dumps(results, indent=1), encoding="utf-8"
        )
    return 0


if __name__ == "__main__":  # pragma: no cover
    sys.exit(main())
