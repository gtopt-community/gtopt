# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Residual loss-arbitrage exposure of the ``loss_thermal_cost`` guard.

The default loss model keeps ``tangent_signed_flow`` with a per-MWh loss
price ``ε = loss_thermal_cost`` (0.1 $/MWh).  Dumping energy into the loss
column of line ``l`` (ends ``a``, ``b``) earns ``−(λ_a + λ_b)/2`` per MWh,
so the guard only holds while ``ε ≥ ½·|λ_a + λ_b|``.  This check counts
the (line, block) cells where it does not:

* **exposed**: a negative LMP at either end (``λ_a < −tol`` or
  ``λ_b < −tol``) or a negative dual sum, AND ``ε < ½·|λ_a + λ_b|``.
  ``linear`` and ``piecewise_direct`` have no loss column, so their
  effective ε is 0 (any negative price exposes them); the SOS2 λ-form
  (``loss_use_sos2`` with ``loss_secant_segments ≥ 2``) closes the
  channel exactly and is never exposed.
* **realised** (needs ``Line/loss_sol``): an exposed cell whose booked
  loss exceeds the physical ``r·f²`` (``r = R/V²``) beyond
  ``abs_tol + rel_tol·r·f²`` plus, for the secant (piecewise-family)
  modes, the secant overstatement ``r·(E/K)²/4`` (``E`` the loss
  envelope or rating, ``K`` the segments).  ``idle`` = realised at
  ``|f| < abs_tol``.
* **phantom bidirectional flow** (needs ``Line/flown_sol``, written only
  with ``--write-out ...,extras:Line``): an exposed cell with both
  directional flows above ``abs_tol``.  ``tangent_signed_flow`` has a
  single signed flow and cannot circulate by construction.

Cost: ONE pass over the already-written ``Bus/balance_dual``,
``Line/flow_sol`` and ``Line/loss_sol`` (plus ``Line/flown_sol`` when
present), one (scene, phase) partition at a time -- memory is bounded by
one partition of the line streams plus the end-bus columns of the duals.
Missing streams are reported as "not available"; nothing is re-solved.
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow as pa

from ._partition_pool import map_chunks, uses_threads
from ._reader import (
    dataset_layout,
    fragment_cell_key,
    get_block_durations,
    open_dataset,
)

CHECK_ID = "loss_thermal_cost_exposure"
STATUS_PREFIX = "loss thermal cost exposure: "

#: gtopt's built-in ``model_options.loss_thermal_cost`` [$/MWh].
DEFAULT_LOSS_THERMAL_COST = 0.1
#: ``λ < −tol`` threshold for a negative LMP [$/MWh].
DEFAULT_DUAL_TOL = 1e-6
#: Absolute flow / loss tolerance [MW].
DEFAULT_ABS_TOL = 1e-3
#: Relative loss tolerance over ``r·f²``.
DEFAULT_REL_TOL = 0.05
#: Lines listed in the report.
DEFAULT_TOP_N = 10

#: Modes without a loss column: ε cannot price them.
UNGUARDED_MODES = frozenset({"linear", "piecewise_direct"})
#: Secant (piecewise-family) modes: loss may legally exceed ``r·f²``.
SECANT_MODES = frozenset(
    {"piecewise", "bidirectional", "adaptive", "dynamic", "piecewise_direct"}
)
SOS2_LABEL = "tangent_signed_flow+sos2"

ENABLE_HINT = (
    "enable with write_out / --write-out including 'sol' for Line and "
    "'dual' for Bus (both in the default write-out)"
)
LOSS_NA = (
    "realised fictitious loss: not available (Line/loss_sol not written; "
    "add 'sol' for Line to --write-out)"
)
FLOWN_NA = (
    "phantom bidirectional flow: not available (Line/flown_sol is "
    "opt-in: --write-out ...,extras:Line)"
)

_STB = ["scenario", "stage", "block"]


@dataclass(frozen=True)
class LineSpec:
    """Resolved loss configuration of one lossy line."""

    uid: int
    name: str
    bus_a: int | None
    bus_b: int | None
    mode: str
    thermal_cost: float
    coef: float
    allowance: float


@dataclass
class _LineAcc:
    cells: int = 0
    hours: float = 0.0
    exp_cells: int = 0
    exp_hours: float = 0.0
    worst_sum: float = math.inf
    real_cells: int = 0
    excess_mwh: float = 0.0
    idle_cells: int = 0
    phantom_cells: int = 0


@dataclass
class _State:
    lines: dict[int, _LineAcc] = field(default_factory=dict)
    has_loss: bool = False
    has_flown: bool = False


# ── planning resolution ──────────────────────────────────────────────


def _num(value: object, default: float = 0.0) -> float:
    """Scalar float of a JSON field (schedules / strings -> *default*)."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return default
    return float(value)


def _bus_uid_map(planning: dict) -> dict[str, int]:
    out: dict[str, int] = {}
    for bus in planning.get("system", {}).get("bus_array", []) or []:
        uid = int(bus.get("uid", 0))
        out[str(uid)] = uid
        if bus.get("name") is not None:
            out[str(bus["name"])] = uid
    return out


def _resolve_bus(ref: object, names: dict[str, int]) -> int | None:
    if isinstance(ref, bool) or ref is None:
        return None
    if isinstance(ref, int):
        return ref
    return names.get(str(ref))


def _resolve_mode(line: dict, mopts: dict) -> str:
    """Configured loss mode of *line*: line > model option > ``adaptive``
    (the compiled default), honouring the deprecated ``use_line_losses``
    switches."""
    own = line.get("line_losses_mode")
    if own:
        return str(own)
    if mopts.get("line_losses_mode"):
        global_mode = str(mopts["line_losses_mode"])
    elif mopts.get("use_line_losses") is False:
        global_mode = "none"
    else:
        global_mode = "adaptive"
    use = line.get("use_line_losses")
    if use is None:
        return global_mode
    if not use:
        return "none"
    return global_mode if global_mode != "none" else "adaptive"


def resolve_line_specs(planning: dict) -> dict[int, LineSpec]:
    """Per-line mode, ε, ``r = R/V²`` and secant allowance, mirroring
    ``line_losses::make_config``'s fall-backs (``K ≤ 0`` → none; PWL with
    ``R ≤ 0`` or ``K < 2`` → linear).  Lossless lines are omitted."""
    opts = planning.get("options", {}) or {}
    mopts = opts.get("model_options", {}) or {}
    thermal_cost_default = _num(
        mopts.get("loss_thermal_cost"), DEFAULT_LOSS_THERMAL_COST
    )
    nseg_default = int(_num(mopts.get("loss_segments"), 1.0))
    sos2_default = bool(mopts.get("loss_use_sos2", False))
    secant_default = int(_num(mopts.get("loss_secant_segments"), 1.0))
    names = _bus_uid_map(planning)
    out: dict[int, LineSpec] = {}
    for line in planning.get("system", {}).get("line_array", []) or []:
        uid = int(line.get("uid", 0))
        mode = _resolve_mode(line, mopts)
        resistance = _num(line.get("resistance"))
        voltage = _num(line.get("voltage")) or 1.0
        lossfactor = _num(line.get("lossfactor"))
        nseg = int(_num(line.get("loss_segments"), nseg_default))
        coef = resistance / (voltage * voltage) if resistance > 0.0 else 0.0
        if mode == "none" or (mode != "linear" and nseg <= 0):
            continue
        if mode != "linear" and (coef <= 0.0 or nseg < 2):
            mode = "linear"
        if mode == "linear" and coef <= 0.0 and lossfactor <= 0.0:
            continue
        sos2 = line.get("loss_use_sos2")
        sos2 = sos2_default if sos2 is None else bool(sos2)
        secant = int(_num(line.get("loss_secant_segments"), secant_default))
        if mode == "tangent_signed_flow" and sos2 and secant >= 2:
            mode = SOS2_LABEL
        own_thermal_cost = line.get("loss_thermal_cost")
        thermal_cost = (
            thermal_cost_default if own_thermal_cost is None else _num(own_thermal_cost)
        )
        if mode in UNGUARDED_MODES:
            thermal_cost = 0.0
        allowance = 0.0
        if mode in SECANT_MODES and nseg >= 1:
            env = _num(line.get("loss_envelope")) or max(
                _num(line.get("tmax_ab")),
                _num(line.get("tmax_ba")),
                _num(line.get("tmax")),
            )
            allowance = coef * (env / nseg) ** 2 / 4.0
        out[uid] = LineSpec(
            uid=uid,
            name=str(line.get("name", f"uid:{uid}")),
            bus_a=_resolve_bus(line.get("bus_a"), names),
            bus_b=_resolve_bus(line.get("bus_b"), names),
            mode=mode,
            thermal_cost=max(thermal_cost, 0.0),
            coef=coef,
            allowance=allowance,
        )
    return out


# ── streaming over (scene, phase) partitions ─────────────────────────


def _fragment_key(fragment: Any) -> str:
    """Partition key shared by every stream of one cell group: the hive
    partition expression (``(scene, phase)`` under ``per_phase``, the
    scene under ``per_scene``) or the CSV shard's ``_s<S>[_p<P>]``."""
    expr = str(getattr(fragment, "partition_expression", "true"))
    if expr and expr != "true":
        return expr
    return fragment_cell_key(fragment)


def _group_fragments(dataset: Any) -> dict[str, list[Any]]:
    groups: dict[str, list[Any]] = {}
    for frag in dataset.get_fragments():
        groups.setdefault(_fragment_key(frag), []).append(frag)
    return groups


def _read_long(
    dataset: Any, frags: list[Any], uids: set[int] | None
) -> pd.DataFrame | None:
    """Long ``(scenario, stage, block, uid, value)`` frame of *frags*,
    reading only the ``uid:N`` columns in *uids* (wide) / filtering them
    (long).  Missing time columns become 1."""
    names = set(dataset.schema.names)
    tcols = [c for c in _STB if c in names]
    if dataset_layout(dataset) == "long":
        cols = tcols + ["uid", "value"]
        wide = False
    else:
        ucols = [
            n
            for n in dataset.schema.names
            if n.startswith("uid:")
            and (uids is None or int(n.split(":", 1)[1]) in uids)
        ]
        if not ucols:
            return None
        cols = tcols + ucols
        wide = True
    tables = [f.to_table(columns=cols) for f in frags]
    table = pa.concat_tables(tables) if len(tables) > 1 else tables[0]
    frame = table.to_pandas()
    if wide:
        frame = frame.melt(id_vars=tcols, var_name="uid", value_name="value")
        frame["uid"] = frame["uid"].str.split(":", n=1).str[1]
    for col in _STB:
        if col not in frame.columns:
            frame[col] = 1
    frame["uid"] = pd.to_numeric(frame["uid"], errors="coerce")
    frame = frame.dropna(subset=["uid"])
    frame["uid"] = frame["uid"].astype("int64")
    if uids is not None:
        frame = frame[frame["uid"].isin(uids)]
    frame["value"] = pd.to_numeric(frame["value"], errors="coerce").fillna(0.0)
    for col in _STB:
        frame[col] = (
            pd.to_numeric(frame[col], errors="coerce").fillna(1).astype("int64")
        )
    return frame[_STB + ["uid", "value"]].drop_duplicates(
        subset=_STB + ["uid"], keep="last"
    )


def _process_chunk(
    frames: dict[str, pd.DataFrame | None],
    specs: dict[int, LineSpec],
    durations: dict[int, float],
    state: _State,
    tols: tuple[float, float, float],
) -> None:
    _fold_agg(state, _partition_agg(frames, specs, durations, tols))


def _partition_agg(
    frames: dict[str, pd.DataFrame | None],
    specs: dict[int, LineSpec],
    durations: dict[int, float],
    tols: tuple[float, float, float],
) -> pd.DataFrame | None:
    """Per-line tallies of one partition (``None`` without data)."""
    dual_tol, abs_tol, rel_tol = tols
    duals = frames["dual"]
    flow = frames["flow"]
    if duals is None or flow is None:
        return None
    times = pd.concat(
        [f[_STB] for f in frames.values() if f is not None], ignore_index=True
    ).drop_duplicates()
    spec_df = pd.DataFrame(
        {
            "uid": list(specs),
            "bus_a": [np.nan if s.bus_a is None else s.bus_a for s in specs.values()],
            "bus_b": [np.nan if s.bus_b is None else s.bus_b for s in specs.values()],
            "thermal_cost": [s.thermal_cost for s in specs.values()],
            "coef": [s.coef for s in specs.values()],
            "allow": [s.allowance for s in specs.values()],
            "realisable": [s.mode != "linear" for s in specs.values()],
            "closed": [s.mode == SOS2_LABEL for s in specs.values()],
        }
    )
    grid = times.merge(spec_df, how="cross")
    for key, col in (("flow", "flow"), ("loss", "loss"), ("flown", "flow_n")):
        frame = frames.get(key)
        if frame is None:
            grid[col] = 0.0
            continue
        grid = grid.merge(
            frame.rename(columns={"value": col}), on=_STB + ["uid"], how="left"
        )
        grid[col] = grid[col].fillna(0.0)
    dual = duals.rename(columns={"uid": "bus", "value": "lam"})
    dual["bus"] = dual["bus"].astype("float64")
    for end in ("a", "b"):
        grid = grid.merge(
            dual.rename(columns={"bus": f"bus_{end}", "lam": f"lam_{end}"}),
            on=_STB + [f"bus_{end}"],
            how="left",
        )
        grid[f"lam_{end}"] = grid[f"lam_{end}"].fillna(0.0)

    pair = grid["lam_a"] + grid["lam_b"]
    negative = (
        (grid["lam_a"] < -dual_tol) | (grid["lam_b"] < -dual_tol) | (pair < -dual_tol)
    )
    exposed = negative & (grid["thermal_cost"] < 0.5 * pair.abs()) & ~grid["closed"]
    weight = grid["block"].map(durations).fillna(1.0)
    physical = grid["coef"] * grid["flow"] ** 2
    excess = grid["loss"] - physical
    realised = (
        exposed
        & grid["realisable"]
        & (excess > abs_tol + rel_tol * physical + grid["allow"])
    )
    idle = realised & (grid["flow"].abs() < abs_tol)
    flow_p = grid["flow"] + grid["flow_n"]
    phantom = exposed & (grid["flow_n"] > abs_tol) & (flow_p > abs_tol)

    work = pd.DataFrame(
        {
            "uid": grid["uid"],
            "w": weight,
            "exp": exposed,
            "exp_w": weight.where(exposed, 0.0),
            "sum": pair.where(exposed, np.inf),
            "real": realised,
            "excess_mwh": (excess * weight).where(realised, 0.0),
            "idle": idle,
            "phantom": phantom,
        }
    )
    agg = work.groupby("uid").agg(
        cells=("w", "size"),
        hours=("w", "sum"),
        exp_cells=("exp", "sum"),
        exp_hours=("exp_w", "sum"),
        worst_sum=("sum", "min"),
        real_cells=("real", "sum"),
        excess_mwh=("excess_mwh", "sum"),
        idle_cells=("idle", "sum"),
        phantom_cells=("phantom", "sum"),
    )
    return agg


def _fold_agg(state: _State, agg: pd.DataFrame | None) -> None:
    """Fold one partition's tallies into *state* (partition order)."""
    if agg is None:
        return
    for uid, row in agg.iterrows():
        acc = state.lines.setdefault(int(str(uid)), _LineAcc())
        acc.cells += int(row["cells"])
        acc.hours += float(row["hours"])
        acc.exp_cells += int(row["exp_cells"])
        acc.exp_hours += float(row["exp_hours"])
        acc.worst_sum = min(acc.worst_sum, float(row["worst_sum"]))
        acc.real_cells += int(row["real_cells"])
        acc.excess_mwh += float(row["excess_mwh"])
        acc.idle_cells += int(row["idle_cells"])
        acc.phantom_cells += int(row["phantom_cells"])


def _pct(num: float, den: float) -> float:
    return 100.0 * num / den if den > 0 else 0.0


def _not_available(message: str) -> dict:
    return {"status": "N/A", "message": f"{STATUS_PREFIX}not available ({message})"}


def compute_loss_thermal_cost_exposure(  # pylint: disable=too-many-locals
    results_dir: Path,
    planning: dict,
    *,
    dual_tol: float = DEFAULT_DUAL_TOL,
    abs_tol: float = DEFAULT_ABS_TOL,
    rel_tol: float = DEFAULT_REL_TOL,
    top_n: int = DEFAULT_TOP_N,
    workers: int = 1,
) -> dict:
    """Residual exposure of the ε guard, as a JSON-serialisable dict.

    ``status`` is ``N/A`` (a needed stream is missing, or no lossy
    line), ``OK`` (no exposed cell), ``EXPOSED`` (exposed cells, no
    realised fictitious loss / phantom flow) or ``WARN`` (realised).
    ``workers`` > 1 computes the partitions on a pool
    (:mod:`._partition_pool`) and folds them in partition order: same
    result.
    """
    specs = resolve_line_specs(planning)
    if not specs:
        return _not_available("no lossy line in the planning")
    dual_ds = open_dataset(results_dir, "Bus/balance_dual")
    flow_ds = open_dataset(results_dir, "Line/flow_sol")
    missing = [
        stem
        for stem, ds in (("Bus/balance_dual", dual_ds), ("Line/flow_sol", flow_ds))
        if ds is None
    ]
    if missing or dual_ds is None or flow_ds is None:
        return _not_available(f"{', '.join(missing)} not written; {ENABLE_HINT}")
    loss_ds = open_dataset(results_dir, "Line/loss_sol")
    flown_ds = open_dataset(results_dir, "Line/flown_sol")
    state = _State(has_loss=loss_ds is not None, has_flown=flown_ds is not None)

    durations = get_block_durations(planning)
    end_buses = {b for s in specs.values() for b in (s.bus_a, s.bus_b) if b is not None}
    line_uids = set(specs)
    tols = (dual_tol, abs_tol, rel_tol)
    flow_groups = _group_fragments(flow_ds)
    if workers > 1 and len(flow_groups) > 1:
        shared = (flow_ds, dual_ds, loss_ds, flown_ds) if uses_threads() else None
        for aggs in map_chunks(
            "loss thermal cost exposure",
            _exposure_aggs,
            list(flow_groups),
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
        dual_groups = _group_fragments(dual_ds)
        loss_groups = _group_fragments(loss_ds) if loss_ds is not None else {}
        flown_groups = _group_fragments(flown_ds) if flown_ds is not None else {}
        for key, frags in flow_groups.items():
            dual_frags = dual_groups.get(key)
            if not dual_frags:
                continue
            frames: dict[str, pd.DataFrame | None] = {
                "flow": _read_long(flow_ds, frags, line_uids),
                "dual": _read_long(dual_ds, dual_frags, end_buses),
                "loss": (
                    _read_long(loss_ds, loss_groups[key], line_uids)
                    if loss_ds is not None and key in loss_groups
                    else None
                ),
                "flown": (
                    _read_long(flown_ds, flown_groups[key], line_uids)
                    if flown_ds is not None and key in flown_groups
                    else None
                ),
            }
            _process_chunk(frames, specs, durations, state, tols)

    if not state.lines:
        return _not_available("no (line, block) cell to check")
    return _summarise(state, specs, durations, top_n)


def _exposure_aggs(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    keys: list[str],
    results_dir: Path,
    shared: tuple | None,
    specs: dict[int, LineSpec],
    durations: dict[int, float],
    tols: tuple[float, float, float],
) -> list[pd.DataFrame | None]:
    """Worker (:func:`._partition_pool.map_chunks`): the per-line tallies
    of the partitions *keys*, in order.  *shared* are the caller's open
    datasets (thread workers); process workers open their own."""
    if shared is None:
        shared = tuple(
            open_dataset(results_dir, stem)
            for stem in (
                "Line/flow_sol",
                "Bus/balance_dual",
                "Line/loss_sol",
                "Line/flown_sol",
            )
        )
    flow_ds, dual_ds, loss_ds, flown_ds = shared
    end_buses = {b for s in specs.values() for b in (s.bus_a, s.bus_b) if b is not None}
    line_uids = set(specs)
    groups = {
        name: (_group_fragments(ds) if ds is not None else {})
        for name, ds in (
            ("flow", flow_ds),
            ("dual", dual_ds),
            ("loss", loss_ds),
            ("flown", flown_ds),
        )
    }
    out: list[pd.DataFrame | None] = []
    for key in keys:
        frags = groups["flow"].get(key)
        dual_frags = groups["dual"].get(key)
        if not frags or not dual_frags:
            out.append(None)
            continue
        frames: dict[str, pd.DataFrame | None] = {
            "flow": _read_long(flow_ds, frags, line_uids),
            "dual": _read_long(dual_ds, dual_frags, end_buses),
            "loss": (
                _read_long(loss_ds, groups["loss"][key], line_uids)
                if key in groups["loss"]
                else None
            ),
            "flown": (
                _read_long(flown_ds, groups["flown"][key], line_uids)
                if key in groups["flown"]
                else None
            ),
        }
        out.append(_partition_agg(frames, specs, durations, tols))
    return out


def _summarise(
    state: _State,
    specs: dict[int, LineSpec],
    durations: dict[int, float],
    top_n: int,
) -> dict:
    accs = state.lines
    cells = sum(a.cells for a in accs.values())
    hours = sum(a.hours for a in accs.values())
    exp_cells = sum(a.exp_cells for a in accs.values())
    exp_hours = sum(a.exp_hours for a in accs.values())
    real_cells = sum(a.real_cells for a in accs.values())
    phantom_cells = sum(a.phantom_cells for a in accs.values())

    by_mode: dict[str, dict[str, Any]] = {}
    for uid, acc in accs.items():
        mode = specs[uid].mode
        row = by_mode.setdefault(
            mode,
            {
                "mode": mode,
                "lines": 0,
                "cells": 0,
                "hours": 0.0,
                "exposed_cells": 0,
                "exposed_hours": 0.0,
                "realised_cells": 0,
            },
        )
        row["lines"] += 1
        row["cells"] += acc.cells
        row["hours"] += acc.hours
        row["exposed_cells"] += acc.exp_cells
        row["exposed_hours"] += acc.exp_hours
        row["realised_cells"] += acc.real_cells
    for row in by_mode.values():
        row["pct_hours"] = _pct(row["exposed_hours"], row["hours"])

    ranked = sorted(
        ((u, a) for u, a in accs.items() if a.exp_cells > 0),
        key=lambda ua: (-ua[1].excess_mwh, -ua[1].exp_hours, ua[1].worst_sum, ua[0]),
    )
    top = [
        {
            "uid": uid,
            "name": specs[uid].name,
            "mode": specs[uid].mode,
            "thermal_cost": specs[uid].thermal_cost,
            "exposed_cells": acc.exp_cells,
            "pct_hours": _pct(acc.exp_hours, acc.hours),
            "worst_pair_sum": acc.worst_sum,
            "thermal_cost_needed": 0.5 * abs(acc.worst_sum),
            "realised_cells": acc.real_cells,
            "excess_mwh": acc.excess_mwh,
            "idle_cells": acc.idle_cells,
            "phantom_cells": acc.phantom_cells,
        }
        for uid, acc in ranked[:top_n]
    ]

    weighted = bool(durations)
    basis = "line-hours" if weighted else "line-blocks (unweighted)"
    pct = _pct(exp_hours, hours)
    if exp_cells == 0:
        status, message = (
            "OK",
            f"OK (thermal_cost >= 1/2|lambda_a+lambda_b| on all {basis})",
        )
    elif real_cells or phantom_cells:
        status = "WARN"
        message = (
            f"WARN ({exp_cells} {basis} exposed, {pct:.2f}%; "
            f"{real_cells} with fictitious loss, {phantom_cells} with "
            "phantom bidirectional flow)"
        )
    else:
        status = "EXPOSED"
        realised_txt = (
            "no fictitious loss realised"
            if state.has_loss
            else "realised loss not available"
        )
        message = f"EXPOSED ({exp_cells} {basis}, {pct:.2f}%; {realised_txt})"
    return {
        "status": status,
        "message": STATUS_PREFIX + message,
        "weighted": weighted,
        "cells": cells,
        "hours": hours,
        "exposed_cells": exp_cells,
        "exposed_hours": exp_hours,
        "pct_cells": _pct(exp_cells, cells),
        "pct_hours": pct,
        "realised": {
            "available": state.has_loss,
            "cells": real_cells if state.has_loss else None,
            "excess_mwh": (
                sum(a.excess_mwh for a in accs.values()) if state.has_loss else None
            ),
            "idle_cells": (
                sum(a.idle_cells for a in accs.values()) if state.has_loss else None
            ),
        },
        "phantom": {
            "available": state.has_flown,
            "cells": phantom_cells if state.has_flown else None,
        },
        "by_mode": sorted(by_mode.values(), key=lambda r: r["mode"]),
        "top_lines": top,
    }


def format_exposure_lines(stats: dict) -> list[str]:
    """Human-readable detail lines (no status line)."""
    if stats.get("status") in ("N/A", "OK"):
        return []
    lines = ["by loss mode (exposed share of line-hours):"]
    for row in stats["by_mode"]:
        lines.append(
            f"  {row['mode']}: {row['exposed_cells']}/{row['cells']} cells "
            f"({row['pct_hours']:.2f}%), {row['lines']} line(s), "
            f"{row['realised_cells']} realised"
        )
    real = stats["realised"]
    if real["available"]:
        lines.append(
            f"realised fictitious loss: {real['cells']} cell(s), "
            f"{real['excess_mwh']:.3f} MWh above r*f^2 ({real['idle_cells']} idle)"
        )
    else:
        lines.append(LOSS_NA)
    phantom = stats["phantom"]
    lines.append(
        f"phantom bidirectional flow: {phantom['cells']} cell(s)"
        if phantom["available"]
        else FLOWN_NA
    )
    lines.append(f"worst {len(stats['top_lines'])} line(s):")
    for row in stats["top_lines"]:
        lines.append(
            f"  {row['name']} (uid {row['uid']}, {row['mode']}, "
            f"thermal_cost={row['thermal_cost']:g}): "
            f"{row['exposed_cells']} cell(s), {row['pct_hours']:.2f}% of hours, "
            f"worst lambda_a+lambda_b={row['worst_pair_sum']:.4g} "
            f"(thermal cost needed {row['thermal_cost_needed']:.4g}), "
            f"excess {row['excess_mwh']:.3f} MWh, phantom {row['phantom_cells']}"
        )
    return lines
