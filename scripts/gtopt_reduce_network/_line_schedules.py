# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Aggregate per-line parquet schedules under the corridor reduction.

When a case schedules a Line field over time (e.g. ``Line/tmax_ab.parquet``
for capacity derating, ``Line/active.parquet`` for maintenance), the
reducer needs to fold those per-original schedules into per-corridor
schedules, written as **new parquet files alongside the originals**.

Naming convention (per user request 2026-05-14): the original parquet
``Line/<field>.parquet`` is **untouched**, and the reducer emits a new
sibling ``Line/<field>_<tag>.parquet`` for the corridor-equivalent
uids, in gtopt's long layout ``[<index cols>, uid, value]`` (the
aggregation works on the wide ``uid:<eq_uid>`` shape and is reshaped on
write: gtopt rejects wide input tables).  The reduced JSON's per-line field value is
set to the new stem (e.g. ``"tmax_ab_red40"``) so gtopt's loader
resolves to the right file.

v1 scope (locked):
  * Aggregated: ``active`` (OR), ``tmax_ab`` / ``tmax_ba`` (gated sum),
    ``reactance`` (parallel in per-unit), ``resistance`` (loss-energy
    preserving in per-unit).  ``voltage`` is an input only: equivalent
    lines carry the scalar ``voltage = √MVA_base`` (10), so their X/R
    schedules are written in that convention and no voltage schedule
    is emitted.  ``tmax_ab`` and ``tmax_ba`` are written together when
    either is scheduled (a member written B→A feeds the equivalent's
    A→B from its ``tmax_ba``).
  * Members merged by local simplify (synthetic uids) are folded through
    their :class:`~gtopt_reduce_network._local_simplify.MergeNode` tree:
    series = all active, minimum capacity per direction, X and R add;
    parallel = any active, the exact DC susceptance-share capacity
    ``min_i tmax_i · x_i / x_eq`` over the active members (per stage
    reactance), X / R as below.  The equivalent itself is a
    ``"corridor"`` node over its members: any active, parallel X / R,
    capacity SUM over the active members (the cluster equivalent's
    capacity rule, as in ``_aggregate``).
  * A schedule is a ``Line/<field>.parquet`` column or an inline list in
    the JSON (``active: [0, 1]``, ``tmax_ab: [[..], ..]``; positional on
    the case's stages and blocks).
  * A line that is expanded changes the whole equivalent, not only the
    field that is scheduled: a circuit commissioned by ``active`` alone
    changes the parallel X / R and the capacity of the corridor, and a
    new reactance changes the susceptance shares behind its capacity.
    X / R are therefore written per stage when ``active``, ``voltage``,
    ``tap_ratio`` or ``reactance`` changes them, and ``tmax_ab`` /
    ``tmax_ba`` per (stage, block) when any of those changes the
    capacity.  The rows come from the tmax schedule, else from the
    case's ``simulation``.
  * Missing data is an error, never a silent 0 (see :class:`_Leaves`).
  * Unhandled (warned and skipped — reduced JSON keeps scalar):
    ``tcost``, ``lossfactor``, ``phase_shift_deg``,
    expansion fields, bool flags.
  * Unknown fields (no rule defined): warned and skipped.

Per-unit pipeline (for X/R, gated by ``active``; V defaults to 1.0, the
gtopt default, when neither JSON nor parquet sets it):

    X_pu[i](s)  = τ[i](s) · X[i](s) · MVA_base / V[i](s)²   (τ: tap_ratio)
    X_pu_eq(s)  = 1 / Σ (act[i] / X_pu[i](s))     (parallel over active)
    R_pu_eq(s)  = X_pu_eq(s)² · Σ act·R_pu / X_pu² (loss-energy)
    X_eq(s)     = X_pu_eq(s) · V_eq² / MVA_base = X_pu_eq(s)   (V_eq = 10)
    R_eq(s)     = R_pu_eq(s)

so gtopt's ``X_eq/V_eq²`` is the parallel combination of the originals'
``X[i]/V[i]²`` whatever convention each original uses (PLEXOS p.u. with
V = 10, PLP / SDDP Ω with V in kV, bare V = 1).  A scheduled ``voltage``
or ``reactance`` triggers a reactance schedule (and a resistance one
when any member is lossy).
"""

from __future__ import annotations

import logging
import math
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Mapping

import numpy as np
import pandas as pd
import pyarrow.parquet as pq

from gtopt_shared.dataframe import to_long_layout

from gtopt_reduce_network._aggregate import AggregatedLine
from gtopt_reduce_network._local_simplify import MergeNode
from gtopt_reduce_network._topology import MVA_BASE, PU_LINE_VOLTAGE, flat_numbers

logger = logging.getLogger(__name__)


# ---------------------------------------------------------------------------
# Rule registry
# ---------------------------------------------------------------------------

# Default V when neither JSON nor parquet specifies one — interpreted as
# pure-per-unit mode (X, R already in p.u.).  In that mode the per-unit
# pipeline collapses to the simple parallel-X math.
_DEFAULT_V = 1.0

# axis: "stage" (rows indexed by stage) or "stage-block" (rows indexed
# by (stage, block) tuple).  kind: dispatch key for _apply_rule.
_RULES: dict[str, dict[str, str]] = {
    "active": {"axis": "stage", "kind": "or"},
    "voltage": {"axis": "stage", "kind": "input-only"},
    "tap_ratio": {"axis": "stage", "kind": "input-only"},
    "reactance": {"axis": "stage", "kind": "parallel-x-pu"},
    "resistance": {"axis": "stage", "kind": "r-pu"},
    "tmax_ab": {"axis": "stage-block", "kind": "gated-sum"},
    "tmax_ba": {"axis": "stage-block", "kind": "gated-sum"},
}

# Schedulable Line fields the v1 reducer recognises but does not aggregate.
# Warn-and-skip so unmodelled time variation is at least visible.
_UNHANDLED_FIELDS: frozenset[str] = frozenset(
    {
        "tcost",
        "lossfactor",
        "phase_shift_deg",
        "capacity",
        "expcap",
        "expmod",
        "capmax",
        "annual_capcost",
        "annual_derating",
        "use_line_losses",
        "integer_expmod",
    }
)


# ---------------------------------------------------------------------------
# Data structures
# ---------------------------------------------------------------------------


@dataclass(slots=True)
class _ScheduleTable:
    """Wraps a per-line parquet schedule with scalar-fallback semantics."""

    field: str
    axis: str  # "stage" or "stage-block"
    df: pd.DataFrame  # original frame as read from parquet
    uid_cols: list[int]  # uids that have parquet overrides
    stage_col: str | None  # "stage" if axis includes stage
    block_col: str | None  # "block" if axis = "stage-block"

    @classmethod
    def from_parquet(cls, field: str, axis: str, path: Path) -> _ScheduleTable:
        df = pq.read_table(path).to_pandas()
        # gtopt's I/O is long-only: schedule files arrive as
        # ``[<index cols...>, uid, value]``.  Pivot to the wide ``uid:<N>``
        # shape this reducer operates on (older fixtures shipped wide and
        # skip this branch).  Index cols are everything but ``uid``/``value``.
        if "uid" in df.columns and "value" in df.columns:
            index_cols = [c for c in df.columns if c not in ("uid", "value")]
            df = df.pivot_table(
                index=index_cols, columns="uid", values="value", aggfunc="first"
            ).reset_index()
            df.columns = pd.Index(
                [
                    col if isinstance(col, str) else f"uid:{int(col)}"
                    for col in df.columns
                ]
            )
            df.columns.name = None
        uids: list[int] = []
        for col in df.columns:
            if col.startswith("uid:"):
                try:
                    uids.append(int(col[4:]))
                except ValueError:
                    continue
        stage_col = "stage" if "stage" in df.columns else None
        block_col = "block" if "block" in df.columns else None
        return cls(
            field=field,
            axis=axis,
            df=df,
            uid_cols=sorted(uids),
            stage_col=stage_col,
            block_col=block_col,
        )

    def value_for(self, uid: int) -> np.ndarray | None:
        """Return the per-row series for ``uid:<uid>`` or None if absent."""
        col = f"uid:{uid}"
        if col in self.df.columns:
            return self.df[col].to_numpy()
        return None


@dataclass(slots=True)
class _ScalarsFor:
    """Per-line scalar fallback values from the JSON line_array."""

    active: float
    voltage: float
    tap_ratio: float
    reactance: float
    resistance: float
    tmax_ab: float
    tmax_ba: float
    capacity: float  # used as weight in V_eq; falls back to tmax_ab


@dataclass(slots=True)
class _AggResult:
    field: str
    df: pd.DataFrame
    output_stem: str


def _scalars_from_line_array(
    line_array: list[dict[str, Any]],
    default_voltage: float = _DEFAULT_V,
) -> dict[int, _ScalarsFor]:
    out: dict[int, _ScalarsFor] = {}
    for ln in line_array:
        if "uid" not in ln:
            continue
        uid = int(ln["uid"])
        v_active = _coerce_bool_or_int(ln.get("active"), default=1)
        v_volt = _coerce_float(ln.get("voltage"), default=default_voltage)
        v_tap = _coerce_float(ln.get("tap_ratio"), default=1.0)
        v_react = _coerce_float(ln.get("reactance"), default=1.0)
        v_res = _coerce_float(ln.get("resistance"), default=0.0)
        # A missing (or null) tmax is gtopt's unlimited line (inf).  A
        # string (parquet stem) never reaches these scalars: ``_Leaves``
        # rejects a stem whose column is absent.
        v_tab = _coerce_float(_or_inf(ln.get("tmax_ab")), default=0.0)
        v_tba = _coerce_float(_or_inf(ln.get("tmax_ba")), default=0.0)
        cap = _coerce_float(ln.get("capacity"), default=v_tab) or v_tab
        cap = cap if math.isfinite(cap) else 1.0
        out[uid] = _ScalarsFor(
            active=float(v_active),
            voltage=float(v_volt) if v_volt > 0 else default_voltage,
            tap_ratio=float(v_tap) if v_tap > 0 else 1.0,
            reactance=float(v_react) if v_react > 0 else 1.0,
            resistance=float(v_res),
            tmax_ab=float(v_tab),
            tmax_ba=float(v_tba),
            capacity=float(cap) if cap > 0 else 1.0,
        )
    return out


def _or_inf(v: Any) -> Any:
    return math.inf if v is None else v


def _coerce_bool_or_int(v: Any, *, default: int) -> int:
    if isinstance(v, bool):
        return int(v)
    if isinstance(v, (int, float)):
        return int(v)
    return default


def _coerce_float(v: Any, *, default: float) -> float:
    if isinstance(v, bool):
        return default
    if isinstance(v, (int, float)):
        return float(v)
    return default


# ---------------------------------------------------------------------------
# Per-original-line values
# ---------------------------------------------------------------------------


@dataclass(slots=True)
class _TimeAxis:
    """The case's stage uids and (stage uid, block uid) pairs, in order."""

    stages: list[int]
    stage_blocks: list[tuple[int, int]]

    @classmethod
    def from_simulation(cls, simulation: Mapping[str, Any] | None) -> _TimeAxis | None:
        """None when the simulation has no usable stage / block arrays."""
        sim = simulation or {}
        stage_array = sim.get("stage_array")
        block_array = sim.get("block_array")
        if not isinstance(stage_array, list) or not stage_array:
            return None
        blocks = [int(b["uid"]) for b in block_array or []]
        stages = [int(s["uid"]) for s in stage_array]
        pairs: list[tuple[int, int]] = []
        for uid, st in zip(stages, stage_array):
            first = int(st.get("first_block") or 0)
            count = st.get("count_block")
            last = len(blocks) if count is None else first + int(count)
            pairs.extend((uid, b) for b in blocks[first:last])
        return cls(stages=stages, stage_blocks=pairs)


class _Leaves:
    """Values of the rule fields for each ORIGINAL line, on the stage axis
    (``active``, ``voltage``, ``reactance``, ``resistance``) or on the
    (stage, block) rows of the tmax schedules (``tmax_ab``, ``tmax_ba``).

    A line's ``uid:<N>`` column wins; else its JSON scalar (or the gtopt
    default when the field is absent).  Missing data is an error, never a
    silent 0: an unknown uid (e.g. a synthetic local-simplify uid without
    its merge tree), a JSON stem with no column, a stem other than the
    field name (a file this reducer does not read), or a stage / block row
    the uid's schedule does not cover.
    """

    def __init__(
        self,
        tables: dict[str, _ScheduleTable],
        line_array: list[dict[str, Any]],
        stage_axis: np.ndarray,
        sb_keys: list[tuple[int, int]],
        time_axis: _TimeAxis | None = None,
        default_voltage: float = _DEFAULT_V,
    ) -> None:
        self.tables = tables
        self.time_axis = time_axis
        self.lines = {int(ln["uid"]): ln for ln in line_array if "uid" in ln}
        self.scalars = _scalars_from_line_array(line_array, default_voltage)
        self.stage_axis = stage_axis
        self.sb_keys = sb_keys
        stage_idx = {int(s): i for i, s in enumerate(stage_axis)}
        self._sb_stage = np.asarray([stage_idx[s] for s, _ in sb_keys], dtype=np.int64)
        self._rows: dict[str, dict[Any, int]] = {}
        self._cache: dict[tuple[str, int], np.ndarray] = {}

    @property
    def sb_stage(self) -> np.ndarray:
        """Stage-axis index of each (stage, block) row."""
        return self._sb_stage

    def _line(self, field: str, uid: int) -> dict[str, Any]:
        ln = self.lines.get(uid)
        if ln is None:
            raise ValueError(
                f"Line schedule '{field}': line uid {uid} is not in the "
                "original line_array (a merged line without its merge "
                "tree?); refusing to fall back to 0"
            )
        stem = ln.get(field)
        if isinstance(stem, str) and stem != field:
            raise ValueError(
                f"line uid {uid}: {field} references schedule '{stem}', but "
                f"only Line/{field}.parquet is aggregated by the reducer"
            )
        return ln

    def _scalar(self, field: str, uid: int, ln: dict[str, Any]) -> float:
        if isinstance(ln.get(field), str):
            raise ValueError(
                f"line uid {uid}: {field} = '{field}', but "
                f"Line/{field}.parquet has no column uid:{uid}"
            )
        return float(getattr(self.scalars[uid], field))

    def _row_index(self, field: str, table: _ScheduleTable) -> dict[Any, int]:
        """Row of each stage (stage-axis tables) or (stage, block) key."""
        if field not in self._rows:
            if table.axis == "stage":
                keys: list[Any] = [int(s) for s in table.df[str(table.stage_col)]]
            else:
                keys = _sb_keys_of(table)
            index = {k: i for i, k in enumerate(keys)}
            if len(index) != len(keys):
                raise ValueError(
                    f"Line/{field}.parquet repeats a stage/block row (an "
                    "extra index such as scenario is not supported)"
                )
            self._rows[field] = index
        return self._rows[field]

    def _aligned(
        self, field: str, uid: int, table: _ScheduleTable, keys: list[Any]
    ) -> np.ndarray:
        col = np.asarray(table.value_for(uid), dtype=float)
        index = self._row_index(field, table)
        missing = [k for k in keys if k not in index]
        if missing:
            raise ValueError(
                f"Line/{field}.parquet has no row {missing[0]} for uid:{uid}"
            )
        out = col[[index[k] for k in keys]]
        if np.isnan(out).any():
            raise ValueError(f"Line/{field}.parquet: uid:{uid} has missing values")
        return out

    def _inline(self, field: str, uid: int, raw: list[Any], keys: list[Any]):
        """An inline list on ``keys``: positional on the case's stages
        (stage fields) or on its (stage, block) pairs (tmax)."""
        flat = flat_numbers(raw)
        axis = self.time_axis
        if flat is None or axis is None:
            raise ValueError(
                f"line uid {uid}: inline {field} schedule cannot be read "
                + ("(non-numeric entry)" if flat is None else "without stage_array")
            )
        if _RULES[field]["axis"] == "stage":
            where: dict[Any, int] = {s: i for i, s in enumerate(axis.stages)}
        else:
            where = {k: i for i, k in enumerate(axis.stage_blocks)}
        if len(flat) != len(where):
            raise ValueError(
                f"line uid {uid}: inline {field} schedule has {len(flat)} "
                f"entries, the case has {len(where)}"
            )
        missing = [k for k in keys if k not in where]
        if missing:
            raise ValueError(
                f"line uid {uid}: inline {field} schedule has no entry for {missing[0]}"
            )
        return flat[[where[k] for k in keys]]

    def value(self, field: str, uid: int) -> np.ndarray:
        """``field`` of original line ``uid`` on its axis."""
        key = (field, uid)
        if key in self._cache:
            return self._cache[key]
        ln = self._line(field, uid)
        table = self.tables.get(field)
        has_col = table is not None and table.value_for(uid) is not None
        if _RULES[field]["axis"] == "stage":
            keys: list[Any] = [int(s) for s in self.stage_axis]
        else:
            keys = list(self.sb_keys)
        if table is not None and has_col:
            if table.stage_col is None:
                raise ValueError(f"Line/{field}.parquet has no stage column")
            out = self._aligned(field, uid, table, keys)
        elif isinstance(ln.get(field), list):
            out = self._inline(field, uid, ln[field], keys)
        else:
            out = np.full(len(keys), self._scalar(field, uid, ln), dtype=float)
        self._cache[key] = out
        return out

    def active_sb(self, uid: int) -> np.ndarray:
        """``active`` of ``uid`` broadcast to the (stage, block) rows."""
        return self.value("active", uid)[self._sb_stage]


def _sb_keys_of(table: _ScheduleTable) -> list[tuple[int, int]]:
    if table.stage_col is None:
        raise ValueError(f"Line/{table.field}.parquet has no stage column")
    stages = table.df[str(table.stage_col)].to_numpy()
    blocks = (
        table.df[table.block_col].to_numpy()
        if table.block_col is not None
        else np.zeros(len(stages), dtype=np.int64)
    )
    return [(int(s), int(b)) for s, b in zip(stages, blocks)]


def _build_stage_axis(tables: dict[str, _ScheduleTable]) -> np.ndarray:
    """Canonical stage list: unique sorted stages from any table that
    carries a ``stage`` column (stage-only OR stage-block)."""
    seen: set[int] = set()
    for t in tables.values():
        if t.stage_col is None:
            continue
        for s in t.df[t.stage_col].to_numpy():
            seen.add(int(s))
    return np.asarray(sorted(seen), dtype=np.int64)


# ---------------------------------------------------------------------------
# Folding the per-original values through the merge trees
# ---------------------------------------------------------------------------


def _corridor_tree(
    eq: AggregatedLine, merge_trees: Mapping[int, MergeNode]
) -> MergeNode:
    """The equivalent as a ``"corridor"`` node over its (oriented)
    members (impedance in parallel, capacity by the ``corridor_capacity``
    rule); a member made by local simplify expands into its merge tree."""
    forward = eq.absorbed_forward or [True] * len(eq.absorbed)
    children = tuple(
        (
            merge_trees.get(u)
            or MergeNode(kind="line", uid=u, a_uid=eq.bus_a_uid, b_uid=eq.bus_b_uid),
            bool(fwd),
        )
        for u, fwd in zip(eq.absorbed, forward, strict=True)
    )
    return MergeNode(
        kind="corridor",
        uid=eq.uid,
        a_uid=eq.bus_a_uid,
        b_uid=eq.bus_b_uid,
        children=children,
    )


def _fold_active(node: MergeNode, leaves: _Leaves, n: int) -> np.ndarray:
    """Active (bool per stage): series = all members, parallel / corridor
    = any."""
    if node.kind == "line":
        return leaves.value("active", node.uid) > 0
    if not node.children:
        return np.zeros(n, dtype=bool)
    stack = np.vstack([_fold_active(c, leaves, n) for c, _ in node.children])
    return np.asarray(stack.all(axis=0) if node.kind == "series" else stack.any(axis=0))


def _fold_impedance(
    node: MergeNode, leaves: _Leaves, n: int
) -> tuple[np.ndarray, np.ndarray]:
    """``(b, r)`` per stage: conductance-like ``b = 1 / X_pu`` (0 when the
    node is open: inactive) and the loss-preserving ``R_pu``.

    series:             X = Σ X_i, R = Σ R_i  (open if any member is open)
    parallel, corridor: b = Σ b_i, R = X² · Σ R_i b_i²  (closed members)
    """
    if node.kind == "line":
        act = leaves.value("active", node.uid) > 0
        v = leaves.value("voltage", node.uid)
        x = leaves.value("reactance", node.uid)
        r = leaves.value("resistance", node.uid)
        tap = leaves.value("tap_ratio", node.uid)
        v_safe = np.where(v > 0, v, _DEFAULT_V)
        # gtopt's x_τ = τ · X / V² (the tap scales the susceptance only)
        x_pu = (
            np.where(tap > 0, tap, 1.0)
            * np.where(x > 0, x, 1.0)
            * MVA_BASE
            / (v_safe**2)
        )
        r_pu = r * MVA_BASE / (v_safe**2)
        return np.where(act, 1.0 / x_pu, 0.0), np.where(act, r_pu, 0.0)
    if not node.children:
        return np.zeros(n), np.zeros(n)
    parts = [_fold_impedance(c, leaves, n) for c, _ in node.children]
    bs = np.vstack([b for b, _ in parts])
    rs = np.vstack([r for _, r in parts])
    if node.kind == "series":
        closed = (bs > 0).all(axis=0)
        x_sum = np.where(bs > 0, 1.0 / np.where(bs > 0, bs, 1.0), 0.0).sum(axis=0)
        b = np.where(closed, 1.0 / np.where(closed, x_sum, 1.0), 0.0)
        return b, np.where(closed, rs.sum(axis=0), 0.0)
    b = bs.sum(axis=0)
    b_safe = np.where(b > 0, b, 1.0)
    r = np.where(b > 0, (rs * bs**2).sum(axis=0) / b_safe**2, 0.0)
    return b, r


def _fold_tmax(
    node: MergeNode, leaves: _Leaves, n: int, *, share: bool = True
) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """``(active, tmax A→B, tmax B→A)`` per (stage, block) row along the
    node's own orientation.

    series:   min of the members' capacities in that direction
    parallel: exact DC susceptance share over the ACTIVE members:
              ``min_i tmax_i · b / b_i`` (``b_i = 1 / X_pu`` of the stage
              of the row, ``b = Σ b_i``); a closed member with the
              smallest ``tmax_i / b_i`` binds the whole group first
    corridor: as parallel (``share``) or the sum over the ACTIVE members
              (``share = False``: ``corridor_capacity = "sum"``)

    Inactive members are excluded with ``where``, not a product: an
    unlimited inactive member must not give inf · 0 = nan.
    """
    if node.kind == "line":
        return (
            leaves.active_sb(node.uid) > 0,
            leaves.value("tmax_ab", node.uid),
            leaves.value("tmax_ba", node.uid),
        )
    if not node.children:
        return np.zeros(n, dtype=bool), np.zeros(n), np.zeros(n)
    acts, abs_, bas = [], [], []
    for child, forward in node.children:
        act, ab, ba = _fold_tmax(child, leaves, n, share=share)
        acts.append(act)
        abs_.append(ab if forward else ba)
        bas.append(ba if forward else ab)
    act_m = np.vstack(acts)
    ab_m = np.vstack(abs_)
    ba_m = np.vstack(bas)
    if node.kind == "series":
        return np.asarray(act_m.all(axis=0)), ab_m.min(axis=0), ba_m.min(axis=0)
    any_act = np.asarray(act_m.any(axis=0))
    if node.kind == "parallel" or share:
        return (
            any_act,
            _share_cap(node, leaves, act_m, ab_m),
            _share_cap(node, leaves, act_m, ba_m),
        )
    return (
        any_act,
        np.where(act_m, ab_m, 0.0).sum(axis=0),
        np.where(act_m, ba_m, 0.0).sum(axis=0),
    )


def _share_cap(
    node: MergeNode, leaves: _Leaves, act_m: np.ndarray, cap_m: np.ndarray
) -> np.ndarray:
    """Exact DC capacity of a local-simplify parallel node per (stage,
    block) row: ``min_i cap_i · b / b_i`` over the active members with a
    closed impedance path (``b_i > 0``); 0 where no member is active."""
    n_stages = len(leaves.stage_axis)
    b_rows = np.vstack(
        [
            _fold_impedance(c, leaves, n_stages)[0][leaves.sb_stage]
            for c, _ in node.children
        ]
    )
    use = act_m & (b_rows > 0)
    b_sum = np.where(use, b_rows, 0.0).sum(axis=0)
    ratio = np.where(use, cap_m / np.where(use, b_rows, 1.0), np.inf)
    closed = use.any(axis=0)
    # rows without a closed member: 0 (never inf · 0)
    return np.where(closed, ratio.min(axis=0), 0.0) * b_sum


# ---------------------------------------------------------------------------
# Entry point
# ---------------------------------------------------------------------------


def aggregate_line_schedules(
    case_dir: Path,
    input_directory: str,
    reduced_tag: str,
    aggregated_lines: list[AggregatedLine],
    original_line_array: list[dict[str, Any]],
    merge_trees: Mapping[int, MergeNode] | None = None,
    corridor_capacity: str = "share",
    simulation: Mapping[str, Any] | None = None,
    default_voltage: float = _DEFAULT_V,
) -> dict[str, str]:
    """Discover ``Line/*.parquet`` schedules in the original case,
    aggregate per corridor, and write ``Line/<field>_<tag>.parquet``
    sibling files.

    ``merge_trees`` maps each synthetic local-simplify uid that an
    equivalent may list in ``absorbed`` to its :class:`MergeNode`
    (``SimplifyResult.surviving_trees``); any other member uid must be an
    original line of ``original_line_array``.

    ``simulation`` (the case's ``simulation`` object) gives the stages and
    blocks of inline schedules, and of the capacities when no tmax
    schedule exists; ``default_voltage`` is the ``V`` of a line without
    ``voltage`` (:func:`~gtopt_reduce_network._topology.default_line_voltage`).

    Returns a ``{field_name: new_stem}`` map so the caller can rewrite
    the reduced JSON's per-line field references.  Empty dict if
    nothing was aggregated.
    """
    if not reduced_tag:
        return {}
    line_dir = (case_dir / input_directory / "Line").resolve()
    discovered = _discover(line_dir, f"_{reduced_tag}") if line_dir.is_dir() else {}
    if not aggregated_lines:
        return {}
    members = {
        u
        for eq in aggregated_lines
        for u in _corridor_tree(eq, merge_trees or {}).leaf_uids()
    }
    inline = {
        f
        for ln in original_line_array
        if ln.get("uid") in members
        for f in _RULES
        if isinstance(ln.get(f), list)
    }
    scheduled = inline | discovered.keys()
    if not scheduled:
        logger.info("no line schedule to aggregate (Line/ dir '%s')", line_dir)
        return {}

    time_axis = _TimeAxis.from_simulation(simulation)
    stage_axis = _build_stage_axis(discovered)
    if stage_axis.size == 0 and time_axis is not None:
        stage_axis = np.asarray(time_axis.stages, dtype=np.int64)
    n_stages = len(stage_axis)
    tmax_fields = [f for f in ("tmax_ab", "tmax_ba") if f in discovered]
    sb_frame: pd.DataFrame | None = None
    sb_keys: list[tuple[int, int]] = []
    if tmax_fields:
        sb_table = discovered[tmax_fields[0]]
        sb_frame = sb_table.df
        sb_keys = _sb_keys_of(sb_table)
    elif time_axis is not None:
        on_axis = {int(s) for s in stage_axis}
        sb_keys = [k for k in time_axis.stage_blocks if k[0] in on_axis]
        sb_frame = pd.DataFrame(sb_keys, columns=["stage", "block"])
    leaves = _Leaves(
        discovered,
        original_line_array,
        stage_axis,
        sb_keys,
        time_axis,
        default_voltage,
    )
    trees = [_corridor_tree(eq, merge_trees or {}) for eq in aggregated_lines]
    eq_uids = [eq.uid for eq in aggregated_lines]

    results: dict[str, _AggResult] = {}

    def _emit_stage(field: str, mat: np.ndarray, rows: list[int]) -> None:
        if not rows:
            return
        df = _stage_df_from_matrix(
            stage_axis,
            [eq_uids[i] for i in rows],
            mat[rows],
            dtype_int=(field == "active"),
        )
        results[field] = _AggResult(
            field=field, df=df, output_stem=f"{field}_{reduced_tag}"
        )

    # ``active`` is emitted only when scheduled.
    if "active" in scheduled:
        act = np.vstack([_fold_active(t, leaves, n_stages) for t in trees])
        _emit_stage("active", act.astype(int), list(range(len(trees))))

    # Equivalent lines carry V = √MVA_BASE (``PU_LINE_VOLTAGE``, set as a
    # scalar by ``_reduce._build_line_array``): X_eq / R_eq are written in
    # that convention, so gtopt's X/V² equals the per-unit equivalent no
    # matter how the originals mix V = 10 p.u., kV + Ω or V = 1.  A
    # scheduled voltage therefore changes X_pu / R_pu per stage (it is an
    # INPUT here) but is never emitted.  DC equivalents carry no impedance.
    # ``active`` alone also moves the parallel X / R of a corridor whose
    # members enter or leave at different stages.
    impedance_scheduled = bool({"voltage", "reactance", "tap_ratio"} & scheduled)
    if impedance_scheduled or {"active", "resistance"} & scheduled:
        ac_rows = [
            i
            for i, eq in enumerate(aggregated_lines)
            if not getattr(eq, "is_dc", False)
        ]
        folded = [_fold_impedance(t, leaves, n_stages) for t in trees]
        b = np.vstack([f[0] for f in folded])
        x_pu_eq = np.where(b > 0, 1.0 / np.where(b > 0, b, 1.0), 1.0)
        to_eq = PU_LINE_VOLTAGE**2 / MVA_BASE
        if impedance_scheduled or any(_varies(x_pu_eq[i], b[i] > 0) for i in ac_rows):
            _emit_stage("reactance", x_pu_eq * to_eq, ac_rows)
        has_r = "resistance" in discovered or any(
            np.any(leaves.value("resistance", u) > 0)
            for t in trees
            for u in t.leaf_uids()
        )
        if has_r:
            r_eq = np.vstack([f[1] for f in folded]) * to_eq
            if (
                impedance_scheduled
                or "resistance" in scheduled
                or any(_varies(r_eq[i], b[i] > 0) for i in ac_rows)
            ):
                _emit_stage("resistance", r_eq, ac_rows)

    # Stage-block outputs: both directions whenever either is scheduled —
    # a member written B→A feeds the equivalent's A→B from its tmax_ba,
    # and the active gating changes both.
    tmax_scheduled = bool({"tmax_ab", "tmax_ba"} & scheduled)
    moves_tmax = {"active", "voltage", "reactance", "tap_ratio"} & scheduled
    if sb_frame is None and (tmax_scheduled or moves_tmax):
        if tmax_scheduled:
            raise ValueError("inline tmax schedules need stage_array / block_array")
        _require_constant_capacity(trees, leaves, n_stages, eq_uids)
    elif sb_frame is not None and (tmax_scheduled or moves_tmax):
        n_sb = len(sb_keys)
        # DC (controllable) equivalents always add their members' capacity
        share = corridor_capacity == "share"
        folded_t = [
            _fold_tmax(t, leaves, n_sb, share=share and not eq.is_dc)
            for t, eq in zip(trees, aggregated_lines, strict=True)
        ]
        if not tmax_scheduled and not any(
            _varies(f[k], f[0]) for f in folded_t for k in (1, 2)
        ):
            folded_t = []
        for k, field in ((1, "tmax_ab"), (2, "tmax_ba")) if folded_t else ():
            eq_sb = np.vstack([f[k] for f in folded_t])
            # An equivalent with an unlimited member stays unlimited.
            finite = [j for j in range(len(eq_uids)) if np.all(np.isfinite(eq_sb[j]))]
            df = _stage_block_df_from_matrix(
                sb_frame, [eq_uids[j] for j in finite], eq_sb[finite]
            )
            results[field] = _AggResult(
                field=field, df=df, output_stem=f"{field}_{reduced_tag}"
            )

    # Write parquets to disk + return field→stem map.
    out_map: dict[str, str] = {}
    for field, res in results.items():
        out_path = line_dir / f"{res.output_stem}.parquet"
        long_df = to_long_layout(res.df)
        if long_df is None:
            raise ValueError(
                f"line-schedule {res.output_stem}: aggregated table has no "
                "uid:<N> columns to write"
            )
        long_df.to_parquet(out_path, index=False, compression="snappy")
        n_corr = sum(1 for c in res.df.columns if c.startswith("uid:"))
        logger.info(
            "line-schedule: wrote %s (%d rows, %d corridor cols)",
            out_path.name,
            len(res.df),
            n_corr,
        )
        out_map[field] = res.output_stem
    return out_map


def _varies(values: np.ndarray, closed: np.ndarray) -> bool:
    """True when ``values`` differ between the rows where the equivalent
    is in service."""
    used = values[closed]
    return bool(used.size) and not bool(
        np.all(np.isclose(used, used[0], rtol=1e-9, atol=0.0))
    )


def _require_constant_capacity(
    trees: list[MergeNode], leaves: _Leaves, n: int, eq_uids: list[int]
) -> None:
    """Without stages and blocks to write a capacity schedule on, refuse a
    corridor of several members that changes over time."""
    for uid, tree in zip(eq_uids, trees, strict=True):
        if len(tree.leaf_uids()) < 2:
            continue
        b, _ = _fold_impedance(tree, leaves, n)
        if _varies(b, b > 0):
            raise ValueError(
                f"equivalent line {uid}: its members change over time, but the "
                "case has no stage_array / block_array to write the capacity on"
            )


def _discover(line_dir: Path, suffix: str) -> dict[str, _ScheduleTable]:
    """Read every ``Line/<field>.parquet`` that has an aggregation rule."""
    discovered: dict[str, _ScheduleTable] = {}
    skipped_unhandled: list[str] = []
    skipped_unknown: list[str] = []
    for p in sorted(line_dir.glob("*.parquet")):
        stem = p.stem
        if stem.endswith(suffix):
            continue  # re-run safety
        if stem in _UNHANDLED_FIELDS:
            skipped_unhandled.append(stem)
            continue
        if stem not in _RULES:
            skipped_unknown.append(stem)
            continue
        table = _ScheduleTable.from_parquet(
            field=stem, axis=_RULES[stem]["axis"], path=p
        )
        if not table.uid_cols:
            # Column-less / uid-less schedule (e.g. plp2gtopt with an
            # empty plpmanli.dat): nothing to aggregate, scalars apply.
            logger.debug("Line schedule '%s' has no uid columns; skipped", stem)
            continue
        discovered[stem] = table
    if skipped_unhandled:
        logger.warning(
            "Line schedules not aggregated in v1 (reduced JSON uses scalar): %s",
            sorted(skipped_unhandled),
        )
    if skipped_unknown:
        logger.warning(
            "Line schedules with no aggregation rule: %s — skipped",
            sorted(skipped_unknown),
        )
    return discovered


# ---------------------------------------------------------------------------
# Output frame builders
# ---------------------------------------------------------------------------


def _stage_df_from_matrix(
    stage_axis: np.ndarray,
    eq_uids: list[int],
    mat: np.ndarray,
    *,
    dtype_int: bool = False,
) -> pd.DataFrame:
    cols: dict[str, Any] = {"stage": np.asarray(stage_axis, dtype=np.int32)}
    for j, u in enumerate(eq_uids):
        col = mat[j]
        if dtype_int:
            cols[f"uid:{u}"] = col.astype(np.int32)
        else:
            cols[f"uid:{u}"] = col.astype(np.float64)
    return pd.DataFrame(cols)


def _stage_block_df_from_matrix(
    src_df: pd.DataFrame,
    eq_uids: list[int],
    mat: np.ndarray,
) -> pd.DataFrame:
    cols: dict[str, Any] = {}
    if "block" in src_df.columns:
        cols["block"] = src_df["block"].to_numpy(dtype=np.int32)
    for j, u in enumerate(eq_uids):
        cols[f"uid:{u}"] = mat[j].astype(np.float64)
    if "stage" in src_df.columns:
        cols["stage"] = src_df["stage"].to_numpy(dtype=np.int32)
    return pd.DataFrame(cols)
