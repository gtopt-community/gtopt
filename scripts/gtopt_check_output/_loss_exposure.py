# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Residual loss-arbitrage exposure of the ``loss_thermal_cost`` guard.

The default loss model keeps ``tangent_signed_flow`` with a per-MWh loss
price ``ε = loss_thermal_cost`` (0.1 USD/MWh).  Dumping energy into the loss
column of line ``l`` (ends ``a``, ``b``) earns ``−(λ_a + λ_b)/2`` per MWh,
so the guard only holds while ``ε ≥ −(λ_a + λ_b)/2``.  This check counts
the (line, block) cells where it does not:

* **exposed**: ``ε < −(λ_a + λ_b)/2``.  A pair of prices with a positive
  sum is never exposed, also when one of them is negative: the loss would
  cost more at one end than it earns at the other.
  ``linear`` and ``piecewise_direct`` have no loss column, so their
  effective ε is 0 (any negative price exposes them); the SOS2 λ-form
  (``loss_use_sos2`` with ``loss_secant_segments ≥ 2``) closes the
  channel exactly and is never exposed.
* **realised** (needs ``Line/loss_sol``): an exposed cell whose booked
  loss is above the loss model of the line for its flow
  (:mod:`._loss_model`), beyond ``abs_tol`` + ``rel_tol`` × the physical
  loss.  ``idle`` = realised at ``|f| < abs_tol``.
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

from ._loss_model import SOS2_LABEL, LineSpec, resolve_line_specs
from ._partition_pool import map_chunks, uses_threads
from ._price_tol import PriceTol
from ._reader import (
    BlockWeights,
    dataset_layout,
    energy_weights,
    fragment_cell_key,
    map_ints,
    open_dataset,
)
from ._resolve import fields_of
from ._store import MemStream, block_of_key, time_key

CHECK_ID = "loss_thermal_cost_exposure"
STATUS_PREFIX = "loss thermal cost exposure: "

#: A price sum ``λ_a + λ_b`` is negative below ``-PAIR_TOL`` [$/MWh].
PAIR_TOL = 1e-6
#: Absolute flow / loss tolerance [MW].
DEFAULT_ABS_TOL = 1e-3
#: Relative loss tolerance over the physical loss.
DEFAULT_REL_TOL = 0.05
#: Lines listed in the report.
DEFAULT_TOP_N = 10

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
    if isinstance(dataset, MemStream):  # read whole: *frags* is everything
        whole = dataset.frame()
        if whole is None or uids is None:
            return whole
        found = whole[whole["uid"].isin(uids)]
        wide_stream = dataset_layout(dataset) == "wide"
        return None if wide_stream and found.empty else found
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
    tols: tuple[PriceTol, float, float],
) -> None:
    _fold_agg(state, _partition_agg(frames, specs, durations, tols))


def _partition_agg(
    frames: dict[str, pd.DataFrame | None],
    specs: dict[int, LineSpec],
    durations: dict[int, float],
    tols: tuple[PriceTol, float, float],
) -> pd.DataFrame | None:
    """Per-line tallies of one partition (``None`` without data)."""
    price_tol, abs_tol, rel_tol = tols
    duals = frames["dual"]
    flow = frames["flow"]
    if duals is None or flow is None:
        return None
    times = np.unique(
        np.concatenate([time_key(f) for f in frames.values() if f is not None])
    )
    if times.size == 0:
        return None
    hours = float(map_ints(block_of_key(times), durations, 1.0).sum())
    duals = price_tol.clean(duals)
    # Only a time cell with a negative price can be exposed.
    neg_times = np.unique(time_key(duals[duals["value"] < 0.0]))
    spec_df = pd.DataFrame(
        {
            "uid": list(specs),
            "bus_a": [np.nan if s.bus_a is None else s.bus_a for s in specs.values()],
            "bus_b": [np.nan if s.bus_b is None else s.bus_b for s in specs.values()],
            "thermal_cost": [s.thermal_cost for s in specs.values()],
            "coef": [s.coef for s in specs.values()],
            "allow": [s.allowance for s in specs.values()],
            "slope": [s.slope for s in specs.values()],
            "closed": [s.mode == SOS2_LABEL for s in specs.values()],
        }
    )
    grid = pd.DataFrame({"tk": neg_times}).merge(spec_df, how="cross")

    def _at_neg(frame: pd.DataFrame, uid: str, value: str) -> pd.DataFrame:
        keys = time_key(frame)
        hit = np.isin(keys, neg_times)
        return pd.DataFrame(
            {
                "tk": keys[hit],
                uid: frame["uid"].to_numpy()[hit],
                value: frame["value"].to_numpy()[hit],
            }
        )

    for key, col in (("flow", "flow"), ("loss", "loss"), ("flown", "flow_n")):
        frame = frames.get(key)
        if frame is None:
            grid[col] = 0.0
            continue
        grid = grid.merge(_at_neg(frame, "uid", col), on=["tk", "uid"], how="left")
        grid[col] = grid[col].fillna(0.0)
    dual = _at_neg(duals, "bus", "lam")
    dual["bus"] = dual["bus"].astype("float64")
    for end in ("a", "b"):
        grid = grid.merge(
            dual.rename(columns={"bus": f"bus_{end}", "lam": f"lam_{end}"}),
            on=["tk", f"bus_{end}"],
            how="left",
        )
        grid[f"lam_{end}"] = grid[f"lam_{end}"].fillna(0.0)

    pair = grid["lam_a"] + grid["lam_b"]
    exposed = (
        (pair < -PAIR_TOL) & (grid["thermal_cost"] < -0.5 * pair) & ~grid["closed"]
    )
    weight = pd.Series(
        map_ints(block_of_key(grid["tk"].to_numpy()), durations, 1.0), index=grid.index
    )
    energy = energy_weights(grid["tk"].to_numpy(), durations)
    physical = grid["coef"] * grid["flow"] ** 2 + grid["slope"] * grid["flow"].abs()
    excess = grid["loss"] - physical
    realised = exposed & (excess > abs_tol + rel_tol * physical + grid["allow"])
    idle = realised & (grid["flow"].abs() < abs_tol)
    flow_p = grid["flow"] + grid["flow_n"]
    phantom = exposed & (grid["flow_n"] > abs_tol) & (flow_p > abs_tol)

    work = pd.DataFrame(
        {
            "uid": grid["uid"],
            "exp": exposed,
            "exp_w": weight.where(exposed, 0.0),
            "sum": pair.where(exposed, np.inf),
            "real": realised,
            "excess_mwh": (excess * energy).where(realised, 0.0),
            "idle": idle,
            "phantom": phantom,
        }
    )
    agg = work.groupby("uid").agg(
        exp_cells=("exp", "sum"),
        exp_hours=("exp_w", "sum"),
        worst_sum=("sum", "min"),
        real_cells=("real", "sum"),
        excess_mwh=("excess_mwh", "sum"),
        idle_cells=("idle", "sum"),
        phantom_cells=("phantom", "sum"),
    )
    agg = agg.reindex(list(specs), fill_value=0)
    agg["worst_sum"] = agg["worst_sum"].where(agg["exp_cells"] > 0, np.inf)
    agg.insert(0, "hours", hours)
    agg.insert(0, "cells", times.size)
    return agg


def _fold_agg(state: _State, agg: pd.DataFrame | None) -> None:
    """Fold one partition's tallies into *state* (partition order)."""
    if agg is None:
        return
    for uid, row in zip(agg.index, agg.to_dict("records")):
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
    dual_tol: float | None = None,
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
    specs = resolve_line_specs(planning, fields_of(planning, results_dir))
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
        return {
            **_not_available(f"{', '.join(missing)} not written; {ENABLE_HINT}"),
            "missing": missing,
        }
    loss_ds = open_dataset(results_dir, "Line/loss_sol")
    flown_ds = open_dataset(results_dir, "Line/flown_sol")
    state = _State(has_loss=loss_ds is not None, has_flown=flown_ds is not None)

    durations = BlockWeights(planning)
    end_buses = {b for s in specs.values() for b in (s.bus_a, s.bus_b) if b is not None}
    line_uids = set(specs)
    tols = (PriceTol(planning, dual_tol), abs_tol, rel_tol)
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
    tols: tuple[PriceTol, float, float],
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
            f"OK (thermal_cost >= -(lambda_a+lambda_b)/2 on all {basis})",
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
            f"{real['excess_mwh']:.3f} MWh above the loss model ({real['idle_cells']} idle)"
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
