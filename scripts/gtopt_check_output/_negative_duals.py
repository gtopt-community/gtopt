# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Negative bus-dual (LMP) statistics for the output post-check.

Negative nodal prices are legitimate LP signals -- KVL angular coupling
in meshed networks, or the activated penalty of a soft constraint added
by the modeller (e.g. soft reserves).  They are also what makes
fictitious losses profitable (loss arbitrage), never the reverse, so
they are monitored here and never clipped to 0.

Everything is computed in one streaming pass over ``Bus/balance_dual``
(pyarrow record batches; the wide table is never materialised):

* cells: (bus, time cell) pairs with a non-null dual; a time cell is one
  ``(scenario, stage, block)``.  ``negative`` means below the limit of
  :mod:`._price_tol`: the noise and small negative prices are counted
  apart (``small_prices``).  A fixed ``tol`` replaces that limit.
* bus-hours: the same counts weighted by the block duration from the
  planning JSON; without a ``block_array`` the weights are 1 and the
  share is reported as unweighted.
* magnitude quantiles (p50 / p95 of ``|dual|`` over negative cells,
  reported with the sign of the dual): exact while at most
  ``exact_cap`` negative cells are seen, else read from a log-spaced
  histogram with ``_BINS_PER_DECADE`` bins per decade (relative error
  below 6 %).
* long layout (``scenario, stage, block, uid, value``) may drop zero
  rows, so its cell denominator is ``#time cells seen x #buses`` where
  the buses are the uids seen plus the planning ``bus_array``.
* averages (``mean_lmp``: every bus-hour; ``neg_mean_lmp``: the
  negative bus-hours), duration-weighted.  ``aggregate_only`` output
  (``encrypt_outputs`` runs: every output sealed) prints these averages,
  counts and shares only -- never a per-bus LMP, the minimum, its bus or
  a quantile.
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.compute as pc

from ._price_tol import PriceTol, SmallPrices, small_prices_line
from ._reader import (
    _scan_batches,
    dataset_layout,
    dataset_uid_cols,
    get_block_durations,
    map_ints,
    open_dataset,
)

#: Default WARNING threshold: share of bus-hours with a negative dual.
#: ``0`` = ANY negative bus-hour warns (every negative LMP is visible).
DEFAULT_NEG_DUAL_WARN_SHARE = 0.0
#: The pre-2026-12 threshold (1 % of the bus-hours); pass it as
#: ``--neg-dual-warn-share 0.01`` to restore the old OK-below-1 % status.
LEGACY_NEG_DUAL_WARN_SHARE = 0.01
#: Default number of buses / scenario-stage rows listed.
DEFAULT_NEG_DUAL_TOP_N = 10
#: Negative cells kept in memory for exact quantiles.
DEFAULT_EXACT_CAP = 1_000_000

_BINS_PER_DECADE = 20
_LOG_LO = -12.0
_LOG_HI = 9.0
_N_BINS = int((_LOG_HI - _LOG_LO) * _BINS_PER_DECADE)

CHECK_ID = "negative_duals"


@dataclass
class _BusAcc:
    cells: int = 0
    hours: float = 0.0
    neg_cells: int = 0
    neg_hours: float = 0.0
    min_dual: float = math.inf


@dataclass
class _Acc:
    """Streaming accumulators."""

    buses: dict[int, _BusAcc] = field(default_factory=dict)
    groups: dict[tuple, list[float]] = field(default_factory=dict)
    time_cells: int = 0
    time_hours: float = 0.0
    time_neg_cells: int = 0
    time_neg_hours: float = 0.0
    neg_sum: float = 0.0
    #: Σ dual·w over every cell / over the negative cells.
    all_sum_w: float = 0.0
    neg_sum_w: float = 0.0
    neg_min: float = math.inf
    neg_count: int = 0
    #: ``(uid, scenario, stage, block)`` of the most negative dual.
    min_where: tuple | None = None
    exact: list[np.ndarray] | None = field(default_factory=list)
    hist: np.ndarray = field(default_factory=lambda: np.zeros(_N_BINS, np.int64))

    def bus(self, uid: int) -> _BusAcc:
        return self.buses.setdefault(uid, _BusAcc())

    def add_neg_values(self, values: np.ndarray, exact_cap: int) -> None:
        """Fold the negative duals *values* into min / sum / quantiles."""
        if values.size == 0:
            return
        self.neg_count += int(values.size)
        self.neg_sum += float(values.sum())
        self.neg_min = min(self.neg_min, float(values.min()))
        mag = np.log10(np.abs(values))
        idx = np.clip(
            ((mag - _LOG_LO) * _BINS_PER_DECADE).astype(np.int64), 0, _N_BINS - 1
        )
        self.hist += np.bincount(idx, minlength=_N_BINS)
        if self.exact is not None:
            if self.neg_count > exact_cap:
                self.exact = None
            else:
                self.exact.append(values.copy())

    def note_min(self, value: float, where: tuple) -> None:
        """Remember *where* when *value* is the most negative dual so far
        (call BEFORE :meth:`add_neg_values` folds it into ``neg_min``)."""
        if value < self.neg_min:
            self.min_where = where

    def add_group(self, key: tuple, vals: tuple[float, float, float, float]) -> None:
        acc = self.groups.setdefault(key, [0.0, 0.0, 0.0, 0.0])
        for i, v in enumerate(vals):
            acc[i] += v


def _hist_quantile(hist: np.ndarray, q: float) -> float:
    """Approximate *q*-quantile of ``|dual|`` from the log histogram
    (geometric centre of the bin holding the quantile)."""
    total = int(hist.sum())
    target = q * total
    cum = np.cumsum(hist)
    k = int(np.searchsorted(cum, target, side="left"))
    k = min(k, _N_BINS - 1)
    return float(10.0 ** (_LOG_LO + (k + 0.5) / _BINS_PER_DECADE))


def _ints(column: Any) -> np.ndarray:
    """Integer column as int64 (a null reads as 0)."""
    return pc.fill_null(column, 0).to_numpy(zero_copy_only=False).astype(np.int64)


def _keys(frame: pd.DataFrame, cols: list[str]) -> list[tuple]:
    """The rows of *cols* as tuples of int."""
    return list(zip(*(frame[c].tolist() for c in cols)))


def _group_cols(names: list[str]) -> list[str]:
    return [c for c in ("scenario", "stage") if c in names]


def _cell_at(batch: Any, row: int, uid: int) -> tuple:
    """``(uid, scenario, stage, block)`` of *row* (absent columns -> None)."""
    names = batch.schema.names
    return (uid,) + tuple(
        batch[c][row].as_py() if c in names else None
        for c in ("scenario", "stage", "block")
    )


def _scan_wide(
    dataset: Any,
    durations: dict[int, float],
    small: SmallPrices,
    acc: _Acc,
    exact_cap: int,
) -> None:
    cols = dataset_uid_cols(dataset)
    names = list(dataset.schema.names)
    gcols = _group_cols(names)
    extra = [c for c in ["block", *gcols] if c in names]
    for batch in _scan_batches(dataset, cols + extra):
        nrows = batch.num_rows
        w = (
            map_ints(batch["block"], durations, 1.0)
            if "block" in extra
            else np.ones(nrows, np.float64)
        )
        limit = small.tol.limit(batch)
        row_any = np.zeros(nrows, dtype=bool)
        row_cells = np.zeros(nrows, dtype=np.float64)
        row_neg = np.zeros(nrows, dtype=np.float64)
        for col in cols:
            vals = batch[col].cast(pa.float64()).to_numpy(zero_copy_only=False)
            valid = ~np.isnan(vals)
            neg = valid & (vals < -limit)
            small.add(vals, batch, w)
            row_cells += valid
            row_neg += neg
            row_any |= neg
            bus_uid = int(col.split(":", 1)[1])
            bus = acc.bus(bus_uid)
            bus.cells += int(valid.sum())
            bus.hours += float(w[valid].sum())
            acc.all_sum_w += float((vals[valid] * w[valid]).sum())
            n_neg = int(neg.sum())
            if n_neg:
                neg_vals = vals[neg]
                row = int(np.flatnonzero(neg)[int(np.argmin(neg_vals))])
                acc.note_min(float(vals[row]), _cell_at(batch, row, bus_uid))
                bus.neg_cells += n_neg
                bus.neg_hours += float(w[neg].sum())
                bus.min_dual = min(bus.min_dual, float(neg_vals.min()))
                acc.neg_sum_w += float((neg_vals * w[neg]).sum())
                acc.add_neg_values(neg_vals, exact_cap)
        has_cell = row_cells > 0
        acc.time_cells += int(has_cell.sum())
        acc.time_hours += float(w[has_cell].sum())
        acc.time_neg_cells += int(row_any.sum())
        acc.time_neg_hours += float(w[row_any].sum())
        if gcols:
            sums = (
                pa.table(
                    {
                        **{c: batch[c] for c in gcols},
                        "c": row_cells,
                        "cw": row_cells * w,
                        "n": row_neg,
                        "nw": row_neg * w,
                    }
                )
                .group_by(gcols)
                .aggregate([(k, "sum") for k in ("c", "cw", "n", "nw")])
            )
            keys = zip(*(sums[c].to_pylist() for c in gcols))
            vals4 = zip(*(sums[f"{k}_sum"].to_pylist() for k in ("c", "cw", "n", "nw")))
            for key, v4 in zip(keys, vals4):
                acc.add_group(tuple(key), tuple(v4))


def _scan_long(
    dataset: Any,
    durations: dict[int, float],
    small: SmallPrices,
    acc: _Acc,
    exact_cap: int,
    planning_buses: set[int],
) -> None:
    names = list(dataset.schema.names)
    # ``block`` is always present in the long layout; scenario / stage
    # are optional (they may come from the hive partition path instead).
    tcols = [c for c in ("scenario", "stage") if c in names] + ["block"]
    gcols = _group_cols(names)
    gidx = [tcols.index(c) for c in gcols]
    time_w: dict[tuple, float] = {}
    time_neg: set[tuple] = set()
    for batch in _scan_batches(dataset, [*tcols, "uid", "value"]):
        frame = pd.DataFrame(
            {
                **{c: _ints(batch[c]) for c in [*tcols, "uid"]},
                "v": batch["value"].cast(pa.float64()).to_numpy(zero_copy_only=False),
            }
        )
        frame["w"] = map_ints(frame["block"], durations, 1.0)
        for uid in frame["uid"].unique():
            acc.bus(int(uid))
        distinct = frame.drop_duplicates(subset=tcols)
        for key, wt in zip(_keys(distinct, tcols), distinct["w"]):
            time_w.setdefault(key, float(wt))
        # zero rows may be dropped: they add nothing to the sum
        acc.all_sum_w += float((frame["v"] * frame["w"]).sum())
        neg = frame[frame["v"] < -small.tol.limit(frame)]
        small.add(frame["v"].to_numpy(), frame, frame["w"].to_numpy())
        if neg.empty:
            continue
        acc.neg_sum_w += float((neg["v"] * neg["w"]).sum())
        low = neg.loc[neg["v"].idxmin()]
        acc.note_min(
            float(low["v"]),
            (
                int(low["uid"]),
                *(
                    int(low[c]) if c in tcols else None
                    for c in ("scenario", "stage", "block")
                ),
            ),
        )
        for row in (
            neg.groupby("uid")
            .agg(n=("v", "size"), w=("w", "sum"), low=("v", "min"))
            .itertuples()
        ):
            bus = acc.bus(int(row.Index))
            bus.neg_cells += int(row.n)
            bus.neg_hours += float(row.w)
            bus.min_dual = min(bus.min_dual, float(row.low))
        time_neg.update(_keys(neg.drop_duplicates(subset=tcols), tcols))
        if gcols:
            sums = neg.groupby(gcols, as_index=False).agg(
                n=("v", "size"), w=("w", "sum")
            )
            for key, n_neg, wt in zip(_keys(sums, gcols), sums["n"], sums["w"]):
                acc.add_group(key, (0.0, 0.0, float(n_neg), float(wt)))
        acc.add_neg_values(neg["v"].to_numpy(), exact_cap)
    for uid in planning_buses:
        acc.bus(uid)
    n_bus = len(acc.buses)
    acc.time_cells = len(time_w)
    acc.time_hours = float(sum(time_w.values()))
    acc.time_neg_cells = len(time_neg)
    acc.time_neg_hours = float(sum(time_w[k] for k in time_neg))
    for bus in acc.buses.values():
        bus.cells = acc.time_cells
        bus.hours = acc.time_hours
    for key, wt in time_w.items():
        if gidx:
            acc.add_group(tuple(key[j] for j in gidx), (n_bus, n_bus * wt, 0.0, 0.0))


def _pct(num: float, den: float) -> float:
    return 100.0 * num / den if den > 0 else 0.0


def compute_negative_dual_stats(
    results_dir: Path,
    planning: dict,
    *,
    tol: float | None = None,
    top_n: int = DEFAULT_NEG_DUAL_TOP_N,
    exact_cap: int = DEFAULT_EXACT_CAP,
) -> dict | None:
    """Streaming negative-dual statistics of ``Bus/balance_dual``.

    Returns ``None`` when the dataset is absent or has no cells, else a
    JSON-serialisable dict (see module docstring for the definitions).
    """
    dataset = open_dataset(results_dir, "Bus/balance_dual")
    if dataset is None:
        return None
    small = SmallPrices(PriceTol(planning, tol))
    durations = get_block_durations(planning)
    weighted = bool(durations)
    bus_rows = planning.get("system", {}).get("bus_array", []) or []
    names = {
        int(b["uid"]): str(b.get("name", b["uid"]))
        for b in bus_rows
        if isinstance(b, dict) and "uid" in b
    }
    acc = _Acc()
    layout = dataset_layout(dataset)
    if layout == "long":
        _scan_long(dataset, durations, small, acc, exact_cap, set(names))
    else:
        _scan_wide(dataset, durations, small, acc, exact_cap)

    cells = sum(b.cells for b in acc.buses.values())
    if cells == 0:
        return None
    hours = sum(b.hours for b in acc.buses.values())
    neg_hours = sum(b.neg_hours for b in acc.buses.values())
    n_buses = len(acc.buses)
    n_neg_buses = sum(1 for b in acc.buses.values() if b.neg_cells > 0)

    magnitude: dict[str, Any] = {}
    if acc.neg_count:
        if acc.exact is not None:
            mags = np.abs(np.concatenate(acc.exact))
            p50, p95 = (float(v) for v in np.quantile(mags, [0.5, 0.95]))
            method = "exact"
        else:
            p50 = _hist_quantile(acc.hist, 0.5)
            p95 = _hist_quantile(acc.hist, 0.95)
            method = "histogram"
        where = acc.min_where or (None, None, None, None)
        magnitude = {
            "min": acc.neg_min,
            "min_at": {
                "uid": where[0],
                "name": names.get(where[0], str(where[0])),
                "scenario": where[1],
                "stage": where[2],
                "block": where[3],
            },
            "mean": acc.neg_sum / acc.neg_count,
            "p50": -p50,
            "p95": -p95,
            "quantile_method": method,
        }

    ranked = sorted(
        ((uid, b) for uid, b in acc.buses.items() if b.neg_cells > 0),
        key=lambda ub: (-_pct(ub[1].neg_hours, ub[1].hours), ub[1].min_dual, ub[0]),
    )
    top = [
        {
            "uid": uid,
            "name": names.get(uid, str(uid)),
            "pct_hours": _pct(b.neg_hours, b.hours),
            "neg_cells": b.neg_cells,
            "min_dual": b.min_dual,
        }
        for uid, b in ranked[:top_n]
    ]
    groups = [
        {
            "key": [str(k) for k in key],
            "cells": int(g[0]),
            "neg_cells": int(g[2]),
            "pct_cells": _pct(g[2], g[0]),
            "pct_hours": _pct(g[3], g[1]),
        }
        for key, g in sorted(
            acc.groups.items(),
            key=lambda kg: (-_pct(kg[1][3], kg[1][1]), [str(k) for k in kg[0]]),
        )
    ]

    return {
        "layout": layout,
        "tol": tol,
        "limit": small.tol.text,
        "small_prices": small.summary(),
        "weighted": weighted,
        "mean_lmp": acc.all_sum_w / hours if hours > 0 else 0.0,
        "neg_mean_lmp": acc.neg_sum_w / neg_hours if neg_hours > 0 else None,
        "cells": cells,
        "neg_cells": acc.neg_count,
        "pct_cells": _pct(acc.neg_count, cells),
        "hours": hours,
        "neg_hours": neg_hours,
        "pct_hours": _pct(neg_hours, hours),
        "buses": n_buses,
        "neg_buses": n_neg_buses,
        "pct_buses": _pct(n_neg_buses, n_buses),
        "time_cells": acc.time_cells,
        "neg_time_cells": acc.time_neg_cells,
        "pct_time_cells": _pct(acc.time_neg_cells, acc.time_cells),
        "pct_time_hours": _pct(acc.time_neg_hours, acc.time_hours),
        "magnitude": magnitude,
        "top_buses": top,
        "group_by": _group_cols(list(dataset.schema.names)),
        "groups": groups,
    }


def averages_text(stats: dict) -> str:
    """``mean LMP over negative bus-hours X $/MWh; system mean LMP Y``."""
    neg = stats.get("neg_mean_lmp")
    head = (
        f"mean LMP over negative bus-hours {neg:.4g} $/MWh; " if neg is not None else ""
    )
    return f"{head}system mean LMP {stats.get('mean_lmp', 0.0):.4g} $/MWh"


def format_negative_dual_lines(
    stats: dict, *, top_n: int, aggregate_only: bool = False
) -> list[str]:
    """Human-readable detail lines (no status line) for *stats*.

    ``aggregate_only`` (``encrypt_outputs``): averages, counts and shares
    only; no per-bus LMP, minimum or quantile."""
    unit = "h" if stats["weighted"] else "cells"
    basis = "duration-weighted" if stats["weighted"] else "unweighted"
    lines = [
        f"cells: {stats['neg_cells']}/{stats['cells']} bus-blocks "
        f"({stats['pct_cells']:.2f}%); bus-hours "
        f"{stats['neg_hours']:.1f}/{stats['hours']:.1f} {unit} "
        f"({stats['pct_hours']:.2f}%, {basis})",
        f"buses with a negative dual: {stats['neg_buses']}/{stats['buses']} "
        f"({stats['pct_buses']:.2f}%); time cells with a negative bus: "
        f"{stats['neg_time_cells']}/{stats['time_cells']} "
        f"({stats['pct_time_cells']:.2f}%)",
    ]
    mag = stats["magnitude"]
    if aggregate_only:
        lines.append(f"averages: {averages_text(stats)}")
    elif mag:
        lines.append(
            f"magnitude: min={mag['min']:.4g}, mean={mag['mean']:.4g}, "
            f"p50={mag['p50']:.4g}, p95={mag['p95']:.4g} $/MWh "
            f"({mag['quantile_method']} quantiles of |dual|)"
        )
    if stats.get("small_prices"):
        lines.append(small_prices_line(stats["small_prices"], aggregate_only))
    if stats["top_buses"]:
        lines.append(f"top {len(stats['top_buses'])} bus(es) by % of hours negative:")
        for bus in stats["top_buses"]:
            low = "" if aggregate_only else f", min={bus['min_dual']:.4g}"
            lines.append(
                f"  {bus['name']} (uid {bus['uid']}): {bus['pct_hours']:.2f}% "
                f"of hours, {bus['neg_cells']} cell(s){low}"
            )
    groups = [g for g in stats["groups"] if g["neg_cells"] > 0]
    if groups:
        label = "/".join(stats["group_by"])
        lines.append(f"by {label} (% of bus-hours negative):")
        for grp in groups[:top_n]:
            lines.append(
                f"  {'/'.join(grp['key'])}: {grp['pct_hours']:.2f}% "
                f"({grp['neg_cells']}/{grp['cells']} cells)"
            )
        if len(groups) > top_n:
            lines.append(f"  ... {len(groups) - top_n} more {label} group(s)")
    return lines


def _where_text(mag: dict) -> str:
    """``b3 (uid 3) s1/t1/b2`` of the most negative dual (``""`` if unknown)."""
    at = mag.get("min_at") or {}
    if at.get("uid") is None:
        return ""
    time = "/".join(
        f"{tag}{at[key]}"
        for tag, key in (("s", "scenario"), ("t", "stage"), ("b", "block"))
        if at.get(key) is not None
    )
    text = f" at {at['name']} (uid {at['uid']})"
    return f"{text} {time}" if time else text


def is_warning(stats: dict | None, warn_share: float) -> bool:
    """True when *stats* has a negative bus-hour and its share exceeds
    *warn_share* -- or ANY negative bus-hour when ``warn_share <= 0``."""
    if stats is None or stats["neg_cells"] == 0:
        return False
    return warn_share <= 0.0 or stats["pct_hours"] > 100.0 * warn_share


def status_line(
    stats: dict | None, warn_share: float, aggregate_only: bool = False
) -> tuple[str, str]:
    """``(severity, message)`` of the one-line OK/WARN status.

    WARN carries the share, the count of negative bus-blocks and buses,
    and the most negative LMP with its bus and ``s/t/b`` time cell --
    or, ``aggregate_only``, the mean LMP over the negative bus-hours and
    the system mean instead (no per-bus value).
    """
    if stats is None:
        return "INFO", "negative duals: n/a (Bus/balance_dual absent or empty)"
    thr = 100.0 * warn_share
    share = stats["pct_hours"]
    basis = "bus-hours" if stats["weighted"] else "bus-blocks (unweighted)"
    limit = stats["limit"]
    if stats["neg_cells"] == 0:
        return "INFO", f"negative duals: OK (none below {limit} in {basis})"
    if is_warning(stats, warn_share):
        mag = stats.get("magnitude") or {}
        if aggregate_only:
            low = f"; {averages_text(stats)}"
        else:
            low = f"; min LMP {mag['min']:.4g} $/MWh{_where_text(mag)}" if mag else ""
        return (
            "WARNING",
            f"negative duals: WARN ({share:.2f}% of {basis} below {limit}; "
            f"{stats['neg_cells']} bus-block(s) at {stats['neg_buses']} "
            f"bus(es){low}; threshold {thr:g}%)",
        )
    return (
        "INFO",
        f"negative duals: OK ({share:.2f}% of {basis} below {limit}, "
        f"threshold {thr:g}%)",
    )


def top_buses_line(stats: dict, aggregate_only: bool = False) -> str:
    """One-line ``top N buses`` summary for the WARN finding (with
    ``aggregate_only`` the share of negative hours only, no LMP)."""
    parts = [
        f"{b['name']} {b['pct_hours']:.2f}%"
        + ("" if aggregate_only else f" (min {b['min_dual']:.4g})")
        for b in stats["top_buses"]
    ]
    return f"negative duals: top {len(parts)} bus(es): {', '.join(parts)}"


LOSS_ARBITRAGE_HINT = (
    "negative LMPs make fictitious losses profitable (loss arbitrage / "
    "phantom flows): see the loss_arbitrage and loss_thermal_cost checks; never "
    "clip negative duals to 0"
)
