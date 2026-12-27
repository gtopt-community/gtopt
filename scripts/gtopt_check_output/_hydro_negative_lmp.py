# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Hydro plants at a negative bus price: forced generation and spill.

A negative bus price (``Bus/balance_dual`` see :mod:`._price_tol`) at a hydro plant
means the LP would pay to take energy away from that bus.  Two hydro
symptoms follow, both reported per turbine:

* **generation at a negative price**: the turbine's generator produces
  while ``λ < 0`` at its bus (``Generator/generation_sol`` × block
  duration, MWh): water the LP cannot hold back (no storage room, a hard
  minimum flow, an irrigation or seepage row) pushed into a pocket that
  is already long -- or a KVL-coupled bus whose price the water does not
  set;
* **spill at a negative price**: the upstream junction of the turbine
  drains water (``Junction/drain_sol`` plus ``Reservoir/drain_sol`` of the
  reservoirs on that junction, m³/s × h → hm³) while its plant sees
  ``λ < 0``: the water value and the energy price are both pushed down
  by the same pocket.

Either one makes the status ``WARN``; ``OK`` means no turbine bus had a
negative price.  Cost: one streaming pass over the bus duals of the
turbine buses, the turbine generators and the drains of their junctions,
one (scene, phase) partition at a time (:mod:`._partitions`).
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field
from pathlib import Path

import pandas as pd

from ._loss_exposure import _STB
from ._loss_model import bus_uid_map, resolve_bus
from ._negative_dual_attribution import _ref_map
from ._partitions import StreamSpec, iter_partitions, open_streams
from ._price_tol import PriceTol
from ._reader import BlockWeights, row_weights

CHECK_ID = "hydro_negative_lmp"
STATUS_PREFIX = "hydro at negative price: "

#: Generation [MW] / drain [m³/s] below this is zero.
DEFAULT_ABS_TOL = 1e-3
#: Turbines listed in the report.
DEFAULT_TOP_N = 10
#: m³/s × h → hm³.
HM3_PER_M3S_HOUR = 3600.0 / 1e6


@dataclass(frozen=True)
class TurbineSpec:
    """Resolved data of one turbine."""

    uid: int
    name: str
    generator: int
    bus: int
    junction: int | None


@dataclass
class _Acc:
    neg_cells: int = 0
    neg_hours: float = 0.0
    gen_mwh: float = 0.0
    gen_cells: int = 0
    spill_hm3: float = 0.0
    spill_cells: int = 0
    worst_lambda: float = math.inf


@dataclass
class _State:
    turbines: dict[int, _Acc] = field(default_factory=dict)
    has_drain: bool = False
    #: Totals, each junction counted once per block.
    spill_hm3: float = 0.0
    spill_cells: int = 0


def resolve_turbines(planning: dict) -> dict[int, TurbineSpec]:
    """Per turbine: its generator, the generator bus and the upstream
    junction (``junction_a``, else the ``waterway``'s ``junction_a``).
    Turbines whose generator or bus cannot be resolved are skipped."""
    system = planning.get("system", {}) or {}
    buses = bus_uid_map(planning)
    gens = system.get("generator_array", []) or []
    gen_ref = _ref_map(gens)
    gen_bus = {int(g.get("uid", 0)): resolve_bus(g.get("bus"), buses) for g in gens}
    junction_ref = _ref_map(system.get("junction_array", []) or [])
    waterways = system.get("waterway_array", []) or []
    ww_ref = _ref_map(waterways)
    ww_junction = {
        int(w.get("uid", 0)): junction_ref.get(str(w.get("junction_a")))
        for w in waterways
    }
    out: dict[int, TurbineSpec] = {}
    for row in system.get("turbine_array", []) or []:
        uid = int(row.get("uid", 0))
        gen = gen_ref.get(str(row.get("generator")))
        bus = gen_bus.get(gen) if gen is not None else None
        if gen is None or bus is None:
            continue
        junction = junction_ref.get(str(row.get("junction_a")))
        if junction is None and row.get("waterway") is not None:
            ww = ww_ref.get(str(row.get("waterway")))
            junction = ww_junction.get(ww) if ww is not None else None
        out[uid] = TurbineSpec(
            uid=uid,
            name=str(row.get("name", f"uid:{uid}")),
            generator=gen,
            bus=bus,
            junction=junction,
        )
    return out


def _reservoirs_by_junction(planning: dict) -> dict[int, list[int]]:
    system = planning.get("system", {}) or {}
    junction_ref = _ref_map(system.get("junction_array", []) or [])
    out: dict[int, list[int]] = {}
    for row in system.get("reservoir_array", []) or []:
        junction = junction_ref.get(str(row.get("junction")))
        if junction is not None:
            out.setdefault(junction, []).append(int(row.get("uid", 0)))
    return out


def _drain_by_junction(
    frames: dict[str, pd.DataFrame | None], res_of: dict[int, list[int]]
) -> pd.DataFrame | None:
    """``(scenario, stage, block, junction, drain)`` of one partition:
    junction drain plus the drain of its reservoirs."""
    parts = []
    jdrain = frames.get("jdrain")
    if jdrain is not None:
        parts.append(jdrain.rename(columns={"uid": "junction"}))
    rdrain = frames.get("rdrain")
    if rdrain is not None:
        junction_of = {r: j for j, rs in res_of.items() for r in rs}
        mapped = rdrain.assign(junction=rdrain["uid"].map(junction_of)).dropna(
            subset=["junction"]
        )
        parts.append(mapped.drop(columns=["uid"]))
    if not parts:
        return None
    drain = pd.concat(parts, ignore_index=True)
    drain["junction"] = drain["junction"].astype("int64")
    return (
        drain.groupby(_STB + ["junction"], as_index=False)["value"]
        .sum()
        .rename(columns={"value": "drain"})
    )


def _fold_partition(  # pylint: disable=too-many-arguments,too-many-positional-arguments,too-many-locals
    frames: dict[str, pd.DataFrame | None],
    specs: dict[int, TurbineSpec],
    res_of: dict[int, list[int]],
    durations: dict[int, float],
    tols: tuple[PriceTol, float],
    state: _State,
) -> None:
    price_tol, abs_tol = tols
    dual = frames.get("dual")
    if dual is None:
        return
    neg = dual[dual["value"] < -price_tol.limit(dual)].rename(
        columns={"uid": "bus", "value": "lam"}
    )
    if neg.empty:
        return
    turb = pd.DataFrame(
        {
            "turbine": list(specs),
            "bus": [s.bus for s in specs.values()],
            "generator": [s.generator for s in specs.values()],
            "junction": [
                -1 if s.junction is None else s.junction for s in specs.values()
            ],
        }
    )
    grid = neg.merge(turb, on="bus", how="inner")
    if grid.empty:
        return
    gen = frames.get("gen")
    if gen is not None:
        grid = grid.merge(
            gen.rename(columns={"uid": "generator", "value": "mw"}),
            on=_STB + ["generator"],
            how="left",
        )
    else:
        grid["mw"] = 0.0
    grid["mw"] = grid["mw"].fillna(0.0)
    drain = _drain_by_junction(frames, res_of)
    if drain is not None:
        state.has_drain = True
        grid = grid.merge(drain, on=_STB + ["junction"], how="left")
    else:
        grid["drain"] = 0.0
    grid["drain"] = grid["drain"].fillna(0.0)
    grid["h"] = grid["block"].map(durations).fillna(1.0)
    grid["w"] = row_weights(grid, durations)
    # Turbines that share a junction share its spill.
    spills = grid[grid["drain"] > abs_tol].drop_duplicates([*_STB, "junction"])
    state.spill_cells += len(spills)
    state.spill_hm3 += float((spills["drain"] * spills["w"]).sum() * HM3_PER_M3S_HOUR)
    for uid, rows in grid.groupby("turbine"):
        acc = state.turbines.setdefault(int(str(uid)), _Acc())
        acc.neg_cells += len(rows)
        acc.neg_hours += float(rows["h"].sum())
        gen_on = rows["mw"] > abs_tol
        acc.gen_cells += int(gen_on.sum())
        acc.gen_mwh += float((rows["mw"] * rows["w"]).where(gen_on, 0.0).sum())
        spill_on = rows["drain"] > abs_tol
        acc.spill_cells += int(spill_on.sum())
        acc.spill_hm3 += float(
            (rows["drain"] * rows["w"] * HM3_PER_M3S_HOUR).where(spill_on, 0.0).sum()
        )
        acc.worst_lambda = min(acc.worst_lambda, float(rows["lam"].min()))


def _not_available(message: str) -> dict:
    return {"status": "N/A", "message": f"{STATUS_PREFIX}not available ({message})"}


def compute_hydro_negative_lmp(
    results_dir: Path,
    planning: dict,
    *,
    dual_tol: float | None = None,
    abs_tol: float = DEFAULT_ABS_TOL,
    top_n: int = DEFAULT_TOP_N,
) -> dict:
    """Hydro generation and spill at negative bus prices, as a dict.

    ``status``: ``N/A`` (no turbine, or no ``Bus/balance_dual``), ``OK``
    (no turbine bus with a negative price) or ``WARN``."""
    specs = resolve_turbines(planning)
    if not specs:
        return _not_available("no turbine in the planning")
    res_of = _reservoirs_by_junction(planning)
    junctions = {s.junction for s in specs.values() if s.junction is not None}
    streams: StreamSpec = {
        "dual": ("Bus/balance_dual", {s.bus for s in specs.values()}),
        "gen": ("Generator/generation_sol", {s.generator for s in specs.values()}),
        "jdrain": ("Junction/drain_sol", junctions),
        "rdrain": (
            "Reservoir/drain_sol",
            {r for j in junctions for r in res_of.get(j, [])},
        ),
    }
    datasets = open_streams(results_dir, streams)
    if datasets["dual"] is None:
        return _not_available("Bus/balance_dual not written")
    durations = BlockWeights(planning)
    state = _State()
    tol = PriceTol(planning, dual_tol)
    for frames in iter_partitions(datasets, streams, "dual", tol.any_negative):
        _fold_partition(
            frames,
            specs,
            res_of,
            durations,
            (tol, abs_tol),
            state,
        )
    return _summarise(state, specs, top_n)


def _summarise(state: _State, specs: dict[int, TurbineSpec], top_n: int) -> dict:
    accs = state.turbines
    neg_cells = sum(a.neg_cells for a in accs.values())
    gen_mwh = sum(a.gen_mwh for a in accs.values())
    spill_hm3 = state.spill_hm3
    gen_cells = sum(a.gen_cells for a in accs.values())
    spill_cells = state.spill_cells
    ranked = sorted(
        accs.items(), key=lambda ua: (-ua[1].gen_mwh, -ua[1].spill_hm3, ua[0])
    )
    top = [
        {
            "uid": uid,
            "name": specs[uid].name,
            "bus": specs[uid].bus,
            "negative_price_cells": acc.neg_cells,
            "negative_price_hours": acc.neg_hours,
            "generation_cells": acc.gen_cells,
            "generation_mwh": acc.gen_mwh,
            "spill_cells": acc.spill_cells,
            "spill_hm3": acc.spill_hm3,
            "worst_lambda": acc.worst_lambda,
        }
        for uid, acc in ranked[:top_n]
    ]
    if neg_cells == 0:
        status = "OK"
        message = f"OK (no negative price at the bus of any of {len(specs)} turbine(s))"
    elif gen_cells == 0 and spill_cells == 0:
        status = "OK"
        message = (
            f"OK ({neg_cells} turbine-block(s) at a negative price, "
            "none generating or spilling)"
        )
    else:
        status = "WARN"
        message = (
            f"WARN ({len(accs)} turbine(s), {neg_cells} turbine-block(s) at a "
            f"negative price: {gen_mwh:.3f} MWh generated in {gen_cells}, "
            f"{spill_hm3:.4f} hm3 spilled in {spill_cells} junction-block(s))"
        )
    return {
        "status": status,
        "message": STATUS_PREFIX + message,
        "turbines": len(specs),
        "negative_price_cells": neg_cells,
        "generation_cells": gen_cells,
        "generation_mwh": gen_mwh,
        "spill_cells": spill_cells,
        "spill_hm3": spill_hm3,
        "drains_available": state.has_drain,
        "top_turbines": top,
    }


def format_hydro_lines(stats: dict) -> list[str]:
    """Human-readable detail lines (no status line)."""
    if stats.get("status") != "WARN":
        return []
    lines = [f"worst {len(stats['top_turbines'])} turbine(s):"]
    for row in stats["top_turbines"]:
        lines.append(
            f"  {row['name']} (uid {row['uid']}, bus {row['bus']}): "
            f"{row['negative_price_cells']} block(s) at a negative price "
            f"(lowest {row['worst_lambda']:.4g} USD/MWh), "
            f"{row['generation_mwh']:.3f} MWh generated, "
            f"{row['spill_hm3']:.4f} hm3 spilled "
            "at its junction"
        )
    return lines
