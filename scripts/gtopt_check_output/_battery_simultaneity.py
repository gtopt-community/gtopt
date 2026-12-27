# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Battery simultaneous charge / discharge.

Without ``Battery.commitment`` the LP battery may charge and discharge in
the same block.  Any cell with ``m = min(p_c, p_d) > tol`` cycles ``m·Δt``
MWh through the store and burns

    ``m · Δt · (1/η_out − η_in)``  MWh

in its round-trip losses.  It is optimal (not a tie) only when the
battery is paid to consume energy, i.e. at a NEGATIVE price at its bus
(Prat, Lusby & Pinson 2025, arXiv:2508.12999), so each flagged cell is
joined with ``Bus/balance_dual`` at the battery bus:

* **negative-price** cell: a price that counts as negative
  (:mod:`._price_tol`) -- the battery is burning
  energy for money (fix: ``Battery.commitment`` or
  ``model_options.battery_energy_envelope``);
* otherwise: a degenerate LP tie (no cost to remove, harmless).

Cost: ONE streaming pass over the already-written ``Battery/finp_sol``
(charge), ``Battery/fout_sol`` (discharge) and, when present,
``Bus/balance_dual``, one (scene, phase) partition at a time.  Missing
duals only drop the price join; nothing is re-solved.
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from ._loss_exposure import (
    _STB,
    _group_fragments,
    _read_long,
)
from ._loss_model import bus_uid_map, resolve_bus
from ._partition_pool import map_chunks, uses_threads
from ._price_tol import PriceTol
from ._reader import BlockWeights, open_dataset, row_weights
from ._resolve import number
from ._store import time_key

CHECK_ID = "battery_simultaneity"
STATUS_PREFIX = "battery simultaneity: "

#: ``min(p_c, p_d) > tol`` threshold [MW] (gtopt's
#: ``model_options.battery_simultaneity_tol`` default).
DEFAULT_TOL = 1e-4
#: Batteries listed in the report.
DEFAULT_TOP_N = 10

ENABLE_HINT = (
    "enable with write_out / --write-out including 'sol' for Battery "
    "(in the default write-out)"
)
FIX_HINT = (
    "fix: Battery.commitment (exact, MIP) or "
    "model_options.battery_energy_envelope (LP facets)"
)


@dataclass(frozen=True)
class BatterySpec:
    """Resolved data of one battery."""

    uid: int
    name: str
    bus: int | None
    eta_in: float
    eta_out: float

    @property
    def burn_factor(self) -> float:
        """MWh burned per MWh cycled simultaneously: ``1/η_out − η_in``."""
        return max(1.0 / self.eta_out - self.eta_in, 0.0) if self.eta_out else 0.0


@dataclass
class _Acc:
    cells: int = 0
    flagged: int = 0
    flagged_hours: float = 0.0
    cycled_mwh: float = 0.0
    burned_mwh: float = 0.0
    neg_cells: int = 0
    neg_burned_mwh: float = 0.0
    worst_lambda: float = math.inf
    max_mw: float = 0.0


@dataclass
class _State:
    batteries: dict[int, _Acc] = field(default_factory=dict)
    has_dual: bool = False


# ── planning resolution ──────────────────────────────────────────────


def _efficiency(value: object) -> float:
    """Scalar efficiency; schedules / file references fall back to 1."""
    eta = number(value)
    eta = 1.0 if eta is None else eta
    return eta if eta > 0.0 else 1.0


def _converter_buses(system: dict, names: dict[str, int]) -> dict[str, int]:
    """``{battery ref: bus uid}`` through ``Converter.generator`` for
    batteries without an own ``bus`` (the explicit converter form)."""
    gen_bus: dict[str, int] = {}
    for gen in system.get("generator_array", []) or []:
        bus = resolve_bus(gen.get("bus"), names)
        if bus is None:
            continue
        gen_bus[str(gen.get("uid", ""))] = bus
        if gen.get("name") is not None:
            gen_bus[str(gen["name"])] = bus
    out: dict[str, int] = {}
    for conv in system.get("converter_array", []) or []:
        bus = gen_bus.get(str(conv.get("generator")))
        if bus is not None and conv.get("battery") is not None:
            out[str(conv["battery"])] = bus
    return out


def resolve_battery_specs(planning: dict) -> dict[int, BatterySpec]:
    """Per battery: bus uid (own ``bus``, else its converter's generator
    bus) and scalar efficiencies (gtopt default 1)."""
    system = planning.get("system", {}) or {}
    names = bus_uid_map(planning)
    via_conv = _converter_buses(system, names)
    out: dict[int, BatterySpec] = {}
    for bat in system.get("battery_array", []) or []:
        uid = int(bat.get("uid", 0))
        name = str(bat.get("name", f"uid:{uid}"))
        bus = resolve_bus(bat.get("bus"), names)
        if bus is None:
            bus = via_conv.get(name, via_conv.get(str(uid)))
        out[uid] = BatterySpec(
            uid=uid,
            name=name,
            bus=bus,
            eta_in=_efficiency(bat.get("input_efficiency")),
            eta_out=_efficiency(bat.get("output_efficiency")),
        )
    return out


# ── streaming ────────────────────────────────────────────────────────


def _process_chunk(
    frames: dict[str, pd.DataFrame | None],
    specs: dict[int, BatterySpec],
    durations: dict[int, float],
    state: _State,
    tols: tuple[float, PriceTol],
) -> None:
    _fold_agg(state, _partition_agg(frames, specs, durations, tols))


def _partition_agg(
    frames: dict[str, pd.DataFrame | None],
    specs: dict[int, BatterySpec],
    durations: dict[int, float],
    tols: tuple[float, PriceTol],
) -> pd.DataFrame | None:
    """Per-battery tallies of one partition (``None`` without data)."""
    tol, price_tol = tols
    charge = frames["charge"]
    discharge = frames["discharge"]
    found = [f for f in frames.values() if f is not None]
    if not found:
        return None
    times = np.unique(np.concatenate([time_key(f) for f in found]))
    if times.size == 0:
        return None
    if charge is None or discharge is None:
        # A sparse output drops the zeros: nothing (dis)charges here.
        empty = found[0].iloc[:0]
        charge = empty if charge is None else charge
        discharge = empty if discharge is None else discharge
    grid = charge.rename(columns={"value": "pc"}).merge(
        discharge.rename(columns={"value": "pd"}), on=_STB + ["uid"], how="inner"
    )
    grid["bus"] = grid["uid"].map({u: s.bus for u, s in specs.items()})
    grid["burn"] = grid["uid"].map({u: s.burn_factor for u, s in specs.items()})
    duals = frames.get("dual")
    if duals is not None:
        dual = price_tol.clean(duals).rename(columns={"uid": "bus", "value": "lam"})
        grid["bus"] = grid["bus"].astype("float64")
        dual["bus"] = dual["bus"].astype("float64")
        grid = grid.merge(dual, on=_STB + ["bus"], how="left")
        grid["lam"] = grid["lam"].fillna(0.0)
    else:
        grid["lam"] = 0.0
    weight = grid["block"].map(durations).fillna(1.0)
    simul = grid[["pc", "pd"]].min(axis=1)
    flagged = simul > tol
    negative = flagged & (grid["lam"] < 0.0)
    energy = pd.Series(row_weights(grid, durations), index=grid.index)
    cycled = (simul * energy).where(flagged, 0.0)
    burned = cycled * grid["burn"].fillna(0.0)
    work = pd.DataFrame(
        {
            "uid": grid["uid"],
            "flag": flagged,
            "flag_w": weight.where(flagged, 0.0),
            "cycled": cycled,
            "burned": burned,
            "neg": negative,
            "neg_burned": burned.where(negative, 0.0),
            "lam": grid["lam"].where(flagged, math.inf),
            "mw": simul.where(flagged, 0.0),
        }
    )
    agg = work.groupby("uid").agg(
        cells=("flag", "size"),
        flagged=("flag", "sum"),
        flagged_hours=("flag_w", "sum"),
        cycled=("cycled", "sum"),
        burned=("burned", "sum"),
        neg=("neg", "sum"),
        neg_burned=("neg_burned", "sum"),
        lam=("lam", "min"),
        mw=("mw", "max"),
    )
    # Every battery counts in every block, also where the output has no row.
    agg = agg.reindex(sorted(specs), fill_value=0)
    agg["lam"] = agg["lam"].where(agg["flagged"] > 0, math.inf)
    agg["cells"] = times.size
    return agg


def _fold_agg(state: _State, agg: pd.DataFrame | None) -> None:
    """Fold one partition's tallies into *state* (partition order)."""
    if agg is None:
        return
    for uid, row in zip(agg.index, agg.to_dict("records")):
        acc = state.batteries.setdefault(int(str(uid)), _Acc())
        acc.cells += int(row["cells"])
        acc.flagged += int(row["flagged"])
        acc.flagged_hours += float(row["flagged_hours"])
        acc.cycled_mwh += float(row["cycled"])
        acc.burned_mwh += float(row["burned"])
        acc.neg_cells += int(row["neg"])
        acc.neg_burned_mwh += float(row["neg_burned"])
        acc.worst_lambda = min(acc.worst_lambda, float(row["lam"]))
        acc.max_mw = max(acc.max_mw, float(row["mw"]))


def _not_available(message: str) -> dict:
    return {"status": "N/A", "message": f"{STATUS_PREFIX}not available ({message})"}


def compute_battery_simultaneity(
    results_dir: Path,
    planning: dict,
    *,
    tol: float = DEFAULT_TOL,
    dual_tol: float | None = None,
    top_n: int = DEFAULT_TOP_N,
    workers: int = 1,
) -> dict:
    """Simultaneous charge/discharge cells, as a JSON-serialisable dict.

    ``status`` is ``N/A`` (no battery, or a flow stream missing), ``OK``
    (no cell with ``min(p_c, p_d) > tol``), ``TIES`` (flagged cells, none
    at a negative bus price: degenerate LP ties) or ``WARN`` (flagged
    cells at a negative bus price: energy burned for money).
    ``workers`` > 1 computes the partitions on a pool
    (:mod:`._partition_pool`) and folds them in partition order: same
    result.
    """
    specs = resolve_battery_specs(planning)
    if not specs:
        return _not_available("no battery in the planning")
    charge_ds = open_dataset(results_dir, "Battery/finp_sol")
    discharge_ds = open_dataset(results_dir, "Battery/fout_sol")
    missing = [
        stem
        for stem, ds in (
            ("Battery/finp_sol", charge_ds),
            ("Battery/fout_sol", discharge_ds),
        )
        if ds is None
    ]
    if missing or charge_ds is None or discharge_ds is None:
        return _not_available(f"{', '.join(missing)} not written; {ENABLE_HINT}")
    dual_ds = open_dataset(results_dir, "Bus/balance_dual")
    state = _State(has_dual=dual_ds is not None)
    durations = BlockWeights(planning)
    tols = (tol, PriceTol(planning, dual_tol))
    uids = set(specs)
    buses = {s.bus for s in specs.values() if s.bus is not None}
    charge_groups = _group_fragments(charge_ds)
    keys = list(
        dict.fromkeys(
            [
                *charge_groups,
                *_group_fragments(discharge_ds),
                *(_group_fragments(dual_ds) if dual_ds is not None else {}),
            ]
        )
    )
    if workers > 1 and len(keys) > 1:
        shared = (charge_ds, discharge_ds, dual_ds) if uses_threads() else None
        for aggs in map_chunks(
            "battery simultaneity",
            _simultaneity_aggs,
            keys,
            workers,
            results_dir,
            shared,
            specs,
            durations,
            tols,
        ):
            for agg in aggs:
                _fold_agg(state, agg)
    else:
        discharge_groups = _group_fragments(discharge_ds)
        dual_groups = _group_fragments(dual_ds) if dual_ds is not None else {}
        for key in keys:
            frags = charge_groups.get(key)
            dis_frags = discharge_groups.get(key)
            frames: dict[str, pd.DataFrame | None] = {
                "charge": _read_long(charge_ds, frags, uids) if frags else None,
                "discharge": (
                    _read_long(discharge_ds, dis_frags, uids) if dis_frags else None
                ),
                "dual": (
                    _read_long(dual_ds, dual_groups[key], buses)
                    if dual_ds is not None and key in dual_groups
                    else None
                ),
            }
            _process_chunk(frames, specs, durations, state, tols)
    if not state.batteries:
        return _not_available("no (battery, block) cell to check")
    return _summarise(state, specs, tol, top_n)


def _simultaneity_aggs(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    keys: list[str],
    results_dir: Path,
    shared: tuple | None,
    specs: dict[int, BatterySpec],
    durations: dict[int, float],
    tols: tuple[float, PriceTol],
) -> list[pd.DataFrame | None]:
    """Worker (:func:`._partition_pool.map_chunks`): the per-battery
    tallies of the partitions *keys*, in order.  *shared* are the
    caller's open datasets (thread workers); process workers open their
    own."""
    if shared is None:
        shared = tuple(
            open_dataset(results_dir, stem)
            for stem in ("Battery/finp_sol", "Battery/fout_sol", "Bus/balance_dual")
        )
    charge_ds, discharge_ds, dual_ds = shared
    uids = set(specs)
    buses = {s.bus for s in specs.values() if s.bus is not None}
    charge_groups = _group_fragments(charge_ds) if charge_ds is not None else {}
    discharge_groups = (
        _group_fragments(discharge_ds) if discharge_ds is not None else {}
    )
    dual_groups = _group_fragments(dual_ds) if dual_ds is not None else {}
    out: list[pd.DataFrame | None] = []
    for key in keys:
        frags = charge_groups.get(key)
        dis_frags = discharge_groups.get(key)
        frames: dict[str, pd.DataFrame | None] = {
            "charge": _read_long(charge_ds, frags, uids) if frags else None,
            "discharge": (
                _read_long(discharge_ds, dis_frags, uids) if dis_frags else None
            ),
            "dual": (
                _read_long(dual_ds, dual_groups[key], buses)
                if key in dual_groups
                else None
            ),
        }
        out.append(_partition_agg(frames, specs, durations, tols))
    return out


def _summarise(
    state: _State, specs: dict[int, BatterySpec], tol: float, top_n: int
) -> dict:
    accs = state.batteries
    flagged = sum(a.flagged for a in accs.values())
    neg = sum(a.neg_cells for a in accs.values())
    burned = sum(a.burned_mwh for a in accs.values())
    cycled = sum(a.cycled_mwh for a in accs.values())
    ranked = sorted(
        ((u, a) for u, a in accs.items() if a.flagged > 0),
        key=lambda ua: (-ua[1].neg_burned_mwh, -ua[1].burned_mwh, ua[0]),
    )
    top: list[dict[str, Any]] = [
        {
            "uid": uid,
            "name": specs[uid].name,
            "bus": specs[uid].bus,
            "flagged_cells": acc.flagged,
            "flagged_hours": acc.flagged_hours,
            "cycled_mwh": acc.cycled_mwh,
            "burned_mwh": acc.burned_mwh,
            "negative_price_cells": acc.neg_cells,
            "negative_price_burned_mwh": acc.neg_burned_mwh,
            "worst_lambda": (
                acc.worst_lambda
                if state.has_dual and math.isfinite(acc.worst_lambda)
                else None
            ),
            "max_simultaneous_mw": acc.max_mw,
        }
        for uid, acc in ranked[:top_n]
    ]
    cells = sum(a.cells for a in accs.values())
    if flagged == 0:
        status, message = "OK", f"OK (no battery-block with min(p_c, p_d) > {tol:g} MW)"
    elif neg:
        status = "WARN"
        message = (
            f"WARN ({flagged}/{cells} battery-blocks charge and discharge at "
            f"once, {neg} at a negative bus price; {burned:.3f} MWh burned, "
            f"{cycled:.3f} MWh cycled)"
        )
    else:
        price = (
            "none at a negative bus price"
            if state.has_dual
            else "bus prices not available (Bus/balance_dual not written)"
        )
        status = "TIES"
        message = (
            f"TIES ({flagged}/{cells} battery-blocks charge and discharge at "
            f"once, {price}; {burned:.3f} MWh burned)"
        )
    return {
        "status": status,
        "message": STATUS_PREFIX + message,
        "tol": tol,
        "cells": cells,
        "flagged_cells": flagged,
        "negative_price_cells": neg if state.has_dual else None,
        "cycled_mwh": cycled,
        "burned_mwh": burned,
        "prices_available": state.has_dual,
        "top_batteries": top,
    }


def format_simultaneity_lines(stats: dict) -> list[str]:
    """Human-readable detail lines (no status line)."""
    if stats.get("status") in ("N/A", "OK"):
        return []
    lines = [f"worst {len(stats['top_batteries'])} battery(ies):"]
    for row in stats["top_batteries"]:
        lam = row["worst_lambda"]
        lam_txt = f", lowest price {lam:.4g}" if lam is not None else ""
        lines.append(
            f"  {row['name']} (uid {row['uid']}, bus {row['bus']}): "
            f"{row['flagged_cells']} block(s), max {row['max_simultaneous_mw']:.4g} "
            f"MW, {row['burned_mwh']:.3f} MWh burned "
            f"({row['negative_price_cells']} block(s) / "
            f"{row['negative_price_burned_mwh']:.3f} MWh at a negative price"
            f"{lam_txt})"
        )
    if stats["status"] == "WARN":
        lines.append(FIX_HINT)
    return lines
