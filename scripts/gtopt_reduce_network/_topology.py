# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Topology helpers: admittance matrix, line graph, parallel-line dedup.

Operates on numpy arrays / dicts derived from a Case to keep the topology
math independent of the JSON serialisation.

DC lines: gtopt models an HVDC line as a line WITHOUT a reactance — the
KVL emitter skips it (``kirchhoff_node_angle.cpp``) and only its capacity
bounds apply — optionally tagged ``type: "dc"``.  (An explicit ``X = 0``
or a tiny ``X`` is NOT DC in gtopt: under the default
``model_options.tiny_reactance_mode = "tie"`` it is a zero-impedance tie
forcing equal bus angles.)  The line graph keeps DC lines, flags them in
``line_is_dc``, gives them ``line_x = inf`` internally (so ``1/x``
contributes 0 susceptance), and excludes them from every reactance-based
computation while keeping their transfer capability for clustering and
corridor aggregation.  As a REDUCTION choice, lines with
``X <= dc_reactance_threshold`` (near-jumpers whose huge ``1/X`` would
wreck KVL conditioning) are reclassified DC as well; their aggregated
equivalents are emitted without reactance, so gtopt sees them as DC.
"""

from __future__ import annotations

import logging
import math
import re
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
from scipy.sparse import csr_matrix

from gtopt_reduce_network._io import Case, resolve_bus_ref

logger = logging.getLogger(__name__)


class LineScheduleResolver:
    """Resolve string-valued (parquet-stem) Line fields to per-line arrays.

    A Line field given as a string ``"<stem>"`` refers to
    ``<line_dir>/<stem>.parquet``.  Both layouts gtopt reads are accepted:
    long (``stage[, block], uid, value``) and wide (one ``uid:<N>``
    column per line).  Tables are read once and cached.
    """

    def __init__(self, line_dir: Path) -> None:
        self.line_dir = line_dir
        self._long: dict[str, dict[int, np.ndarray]] = {}
        self._missing: set[str] = set()

    def values(self, stem: str, uid: int) -> np.ndarray | None:
        """All scheduled values of line ``uid`` in ``stem`` (None if absent)."""
        if stem in self._missing:
            return None
        if stem not in self._long:
            path = self.line_dir / f"{stem}.parquet"
            if not path.is_file():
                logger.warning("line schedule %s not found", path)
                self._missing.add(stem)
                return None
            import pyarrow.parquet as pq  # pylint: disable=import-outside-toplevel

            df = pq.read_table(path).to_pandas()
            per_uid: dict[int, np.ndarray] = {}
            if "uid" in df.columns and "value" in df.columns:
                for u, grp in df.groupby("uid"):
                    per_uid[int(u)] = grp["value"].to_numpy(dtype=float)
            else:
                for col in df.columns:
                    m = re.fullmatch(r"uid:(\d+)", str(col))
                    if m:
                        per_uid[int(m.group(1))] = df[col].to_numpy(dtype=float)
            self._long[stem] = per_uid
        return self._long[stem].get(int(uid))


def _resolved(
    line: dict[str, Any],
    key: str,
    schedules: LineScheduleResolver | None,
) -> Any:
    """Line field value with schedules (a parquet stem or an inline list)
    expanded to a numpy array."""
    value = line.get(key)
    if isinstance(value, str) and schedules is not None:
        arr = schedules.values(value, int(line["uid"]))
        if arr is not None and arr.size:
            return arr
    if isinstance(value, list):
        flat = flat_numbers(value)
        if flat is not None and flat.size:
            return flat
    return value


def flat_numbers(value: list[Any]) -> np.ndarray | None:
    """An inline (nested) schedule as one flat float array in reading
    order; None when an entry is not a number or a bool."""
    out: list[float] = []
    for item in value:
        if isinstance(item, list):
            sub = flat_numbers(item)
            if sub is None:
                return None
            out.extend(sub.tolist())
        elif isinstance(item, (bool, int, float)):
            out.append(float(item))
        else:
            return None
    return np.asarray(out, dtype=float)


@dataclass(slots=True)
class LineGraph:
    """Sparse representation of the line graph derived from a Case.

    All buses appear in ``bus_uids`` even if they have no incident line.
    DC lines (``type: "dc"`` or missing/below-threshold reactance) are
    kept with ``line_is_dc`` set and ``line_x = inf``; lines with
    unresolvable bus endpoints are *excluded* and reported via
    ``skipped_line_uids``.
    """

    bus_uids: list[int]
    bus_index: dict[int, int]
    line_uids: list[int]
    line_a: np.ndarray  # shape (n_lines,), local bus index of endpoint A
    line_b: np.ndarray
    line_x: np.ndarray  # τ·X·100/V²: p.u. on MVA_BASE with the tap; inf on DC
    line_r: np.ndarray  # resistance, p.u. on MVA_BASE (R·100/V²); 0 if absent
    line_fab: np.ndarray  # tmax_ab (MW)
    line_fba: np.ndarray  # tmax_ba (MW)
    skipped_line_uids: list[int] = field(default_factory=list)
    line_is_dc: np.ndarray | None = None  # bool mask; None → all AC

    def __post_init__(self) -> None:
        if self.line_is_dc is None:
            self.line_is_dc = np.zeros(len(self.line_uids), dtype=bool)

    @property
    def n_buses(self) -> int:
        return len(self.bus_uids)

    @property
    def n_lines(self) -> int:
        return len(self.line_uids)

    @property
    def dc_line_uids(self) -> list[int]:
        mask = self.line_is_dc
        assert mask is not None  # noqa: S101 - invariant / type narrowing
        return [u for u, dc in zip(self.line_uids, mask) if dc]


def build_line_graph(
    case: Case,
    *,
    dc_reactance_threshold: float = 1e-4,
    dc_voltage_threshold: float = 0.0,
    dc_power_threshold: float = 0.0,
    schedules: LineScheduleResolver | None = None,
) -> LineGraph:
    """Extract the line-graph view from a Case.

    With ``schedules``, string-valued (parquet-stem) fields are resolved
    to a relaxation-oriented static value: a line is active when it is
    active in ANY stage, ``tmax_ab`` / ``tmax_ba`` take their maximum,
    and ``reactance`` / ``resistance`` the mean of their positive values.
    Without it a stem-valued capacity reads as 0 and a stem-valued
    reactance makes the line DC.

    A line is classified DC when ANY of:

    * it carries ``type: "dc"``;
    * its ``reactance`` is missing / non-scalar (a DC line in gtopt, whose
      KVL emitter skips it) or ``X <= dc_reactance_threshold`` (per-unit) —
      a reduction choice: gtopt itself turns such lines into zero-impedance
      ties (``model_options.tiny_reactance_mode = "tie"``) unless
      ``tiny_reactance_mode = "dc"``; the reduced case emits them without
      reactance, i.e. as DC.  With the threshold at ``0.0`` only
      ``X <= 0`` lines qualify; the default
      ``1e-4`` is the PSS/E ``THRSHZ`` closed-switch standard, capturing
      near-jumper lines whose huge ``1/X`` susceptance would wreck KVL
      conditioning without pulling real backbone segments out of KVL;
    * its VOLTAGE LEVEL ``min(kV(bus_a), kV(bus_b)) <=
      dc_voltage_threshold`` [kV] — the small / low-voltage
      (sub-transmission) lines that should not carry the transmission KVL
      network.  The kV is derived from the endpoint BUS NAMES (e.g.
      ``Salar110`` → 110), NOT the ``line.voltage`` field (which is the
      √S_base loss constant in PLEXOS-CEN cases, not physical kV).  ``0.0``
      (default) disables the rule; ≤ 66 recommended for the SEN.  A line
      whose kV cannot be parsed never triggers the rule;
    * its capacity ``max(tmax_ab, tmax_ba) <= dc_power_threshold`` [MW],
      schedule-flattened — small / low-capacity lines that only add KVL
      rows.  ``0.0`` (default) disables the rule.

    DC lines keep their capacity for clustering/aggregation but contribute
    no susceptance (``line_x = inf``).
    """
    if dc_reactance_threshold < 0.0:
        raise ValueError(
            f"dc_reactance_threshold must be >= 0, got {dc_reactance_threshold}"
        )
    if dc_voltage_threshold < 0.0:
        raise ValueError(
            f"dc_voltage_threshold must be >= 0, got {dc_voltage_threshold}"
        )
    if dc_power_threshold < 0.0:
        raise ValueError(f"dc_power_threshold must be >= 0, got {dc_power_threshold}")
    bus_uids = sorted(case.bus_name_by_uid)
    bus_index = {u: i for i, u in enumerate(bus_uids)}

    line_uids: list[int] = []
    a_idx: list[int] = []
    b_idx: list[int] = []
    xs: list[float] = []
    rs: list[float] = []
    fabs: list[float] = []
    fbas: list[float] = []
    dcs: list[bool] = []
    skipped: list[int] = []

    v_default = default_line_voltage(case)
    for line in case.array("line_array"):
        if not _line_active(line, schedules):
            continue
        uid = int(line["uid"])
        try:
            ua = resolve_bus_ref(case, line.get("bus_a"))
            ub = resolve_bus_ref(case, line.get("bus_b"))
        except (KeyError, TypeError) as exc:
            logger.warning("skip line uid=%s: %s", uid, exc)
            skipped.append(uid)
            continue
        if ua is None or ub is None or ua == ub:
            skipped.append(uid)
            continue
        # Normalise to per-unit on the MVA_BASE (100 MVA) system base:
        # gtopt's KVL uses x = X/V² with f in MW (V defaults to 1), so
        # x_pu = X·S_base/V² whatever the source convention — PLEXOS p.u.
        # with V = √S_base = 10, PLP/SDDP Ω with V in kV, or bare V = 1.
        v_line = _line_voltage(line, schedules, default=v_default)
        x_raw = _scalar_or_none(_resolved(line, "reactance", schedules))
        # gtopt's KVL flow coefficient is x_τ = τ · X / V²
        # (kirchhoff_node_angle.cpp): the off-nominal tap ratio scales the
        # effective susceptance B_eff = V² / (τ · X).
        tap = line_tap_ratio(line, schedules)
        x = None if x_raw is None else tap * x_raw * MVA_BASE / (v_line * v_line)
        # A missing tmax is gtopt's unlimited line: infinite capacity.
        fab = _line_cap(line, "tmax_ab", schedules)
        fba = _line_cap(line, "tmax_ba", schedules)
        # Voltage level from endpoint bus names (see docstring).
        kv_a = _bus_kv(case.bus_name_by_uid.get(ua))
        kv_b = _bus_kv(case.bus_name_by_uid.get(ub))
        kvs = [k for k in (kv_a, kv_b) if k is not None]
        line_kv = min(kvs) if kvs else None
        is_dc = (
            _line_type_is_dc(line)
            or x is None
            or x <= dc_reactance_threshold
            or (
                dc_voltage_threshold > 0.0
                and line_kv is not None
                and line_kv <= dc_voltage_threshold
            )
            or (dc_power_threshold > 0.0 and max(fab, fba) <= dc_power_threshold)
        )
        line_uids.append(uid)
        a_idx.append(bus_index[ua])
        b_idx.append(bus_index[ub])
        xs.append(np.inf if is_dc else float(x))  # type: ignore[arg-type]
        r_raw = float(_scalar_or_none(_resolved(line, "resistance", schedules)) or 0.0)
        rs.append(r_raw * MVA_BASE / (v_line * v_line))
        fabs.append(fab)
        fbas.append(fba)
        dcs.append(is_dc)

    n_dc = sum(dcs)
    if n_dc:
        logger.info(
            "modelled %d DC lines (type 'dc', X <= %.3g, V <= %.3g, or "
            "tmax <= %.3g): uids %s",
            n_dc,
            dc_reactance_threshold,
            dc_voltage_threshold,
            dc_power_threshold,
            [u for u, dc in zip(line_uids, dcs) if dc][:20],
        )

    return LineGraph(
        bus_uids=bus_uids,
        bus_index=bus_index,
        line_uids=line_uids,
        line_a=np.asarray(a_idx, dtype=np.int64),
        line_b=np.asarray(b_idx, dtype=np.int64),
        line_x=np.asarray(xs, dtype=float),
        line_r=np.asarray(rs, dtype=float),
        line_fab=np.asarray(fabs, dtype=float),
        line_fba=np.asarray(fbas, dtype=float),
        skipped_line_uids=skipped,
        line_is_dc=np.asarray(dcs, dtype=bool),
    )


#: System base [MVA] of the reducer's internal per-unit impedances.
MVA_BASE = 100.0

#: ``Line.voltage`` written on equivalent lines: √MVA_BASE, so a p.u.
#: impedance ``z`` gives gtopt ``z/V² = z/MVA_BASE`` (the same convention
#: plexos2gtopt uses).
PU_LINE_VOLTAGE = 10.0


def line_tap_ratio(
    line: dict[str, Any], schedules: LineScheduleResolver | None = None
) -> float:
    """Off-nominal tap ratio τ of ``line`` (gtopt default 1.0; a schedule
    reads as the mean of its positive values, a non-positive or
    unresolvable value as 1.0, as gtopt's ``tap > 0 ? tap : 1``)."""
    tap = _scalar_or_none(_resolved(line, "tap_ratio", schedules))
    return tap if tap is not None and tap > 0.0 else 1.0


def _line_cap(
    line: dict[str, Any], field: str, schedules: LineScheduleResolver | None
) -> float:
    """Capacity [MW] of one direction: ``inf`` when ``field`` is unset."""
    if line.get(field) is None:
        return float("inf")
    return _max_scalar(_resolved(line, field, schedules)) or 0.0


def default_line_voltage(case: Case) -> float:
    """``V`` of a line without ``voltage``, as gtopt's KVL reads it: under
    ``model_options.line_impedance_units = "pu"`` the impedance is per-unit
    on the system base (``V² = ac_check_base_mva``, default 100 MVA,
    ), else ``V = 1``."""
    mo = case.options.get("model_options") or {}
    units = mo.get("line_impedance_units", case.options.get("line_impedance_units"))
    if units != "pu":
        return 1.0
    base = mo.get("ac_check_base_mva", case.options.get("ac_check_base_mva", 100.0))
    base = float(base) if isinstance(base, (int, float)) and base > 0 else 100.0
    return math.sqrt(base)


def _line_voltage(
    line: dict[str, Any],
    schedules: LineScheduleResolver | None = None,
    *,
    default: float = 1.0,
) -> float:
    """Scalar ``Line.voltage`` (``default`` when unset: gtopt's 1.0, or
    ``default_line_voltage`` of the case).

    A parquet-stem voltage is resolved through ``schedules`` (mean of its
    positive values).  A voltage that still cannot be resolved (list, or
    a stem without ``schedules``) falls back to the gtopt default and a
    warning is logged.
    """
    raw = _resolved(line, "voltage", schedules)
    v = _scalar_or_none(raw)
    if v is None:
        if raw is not None:
            logger.warning(
                "line uid=%s: non-scalar voltage %r; impedances read with V = 1",
                line.get("uid"),
                raw,
            )
        return default
    return v if v > 0.0 else default


def _line_type_is_dc(line: dict[str, Any]) -> bool:
    """True when the line's optional ``type`` tag marks it as DC."""
    t = line.get("type")
    return isinstance(t, str) and t.strip().lower() == "dc"


def build_admittance(graph: LineGraph) -> csr_matrix:
    """Sparse DC bus-susceptance matrix B = A diag(1/x) Aᵀ.

    Sign convention: B is positive semidefinite; the diagonal carries
    Σ(1/x) over incident lines, off-diagonal carries -Σ(1/x) over
    parallel lines connecting the bus pair.
    """
    n = graph.n_buses
    inv_x = 1.0 / graph.line_x
    rows = np.concatenate([graph.line_a, graph.line_b, graph.line_a, graph.line_b])
    cols = np.concatenate([graph.line_a, graph.line_b, graph.line_b, graph.line_a])
    data = np.concatenate([inv_x, inv_x, -inv_x, -inv_x])
    return csr_matrix((data, (rows, cols)), shape=(n, n))


def build_undirected_adjacency(graph: LineGraph) -> csr_matrix:
    """Sparse undirected adjacency weighted by ``|x|`` (for shortest-path).

    Parallel lines are aggregated using the parallel-reactance rule
    ``X_par = (Σ 1/X)⁻¹`` so dijkstra sees the equivalent edge weight.
    """
    n = graph.n_buses
    if graph.n_lines == 0:
        return csr_matrix((n, n))
    pair_inv: dict[tuple[int, int], float] = {}
    for a, b, x in zip(graph.line_a, graph.line_b, graph.line_x):
        a_i, b_i = int(a), int(b)
        if a_i > b_i:
            a_i, b_i = b_i, a_i
        pair_inv[a_i, b_i] = pair_inv.get((a_i, b_i), 0.0) + 1.0 / float(x)

    rows: list[int] = []
    cols: list[int] = []
    data: list[float] = []
    for (a_i, b_i), inv_x in pair_inv.items():
        if inv_x <= 0.0:
            continue  # pure-DC pair: no susceptance coupling
        x_eq = 1.0 / inv_x
        rows.extend((a_i, b_i))
        cols.extend((b_i, a_i))
        data.extend((x_eq, x_eq))
    return csr_matrix((data, (rows, cols)), shape=(n, n))


def _line_active(
    line: dict[str, Any], schedules: LineScheduleResolver | None = None
) -> bool:
    if "active" not in line:
        return True
    value = _resolved(line, "active", schedules)
    if isinstance(value, np.ndarray):
        return bool(np.any(value > 0))
    return bool(value)


def _scalar_or_none(value: Any) -> float | None:
    if value is None:
        return None
    if isinstance(value, bool):
        return None
    if isinstance(value, (int, float)):
        return float(value)
    if isinstance(value, np.ndarray):
        pos = value[np.isfinite(value) & (value > 0)]
        return float(pos.mean()) if pos.size else None
    return None


def _max_scalar(value: Any) -> float | None:
    """Flatten a scalar or (nested) schedule list to its max; None if empty.

    ``tmax_ab``/``tmax_ba`` may be schedule-valued (nested lists) — a plain
    scalar coercion returns None and mis-reads the capacity as 0, which
    would wrongly DC-classify a big backbone line under a power threshold.
    ``inf`` is an unlimited stage and wins the max (an all-``inf``
    schedule is an unbounded line, not 0 MW); NaN entries are ignored.
    """
    if isinstance(value, bool):
        return None
    if isinstance(value, (int, float)):
        return float(value)
    if isinstance(value, np.ndarray):
        vals = np.asarray(value, dtype=float).ravel()
        vals = vals[~np.isnan(vals)]
        return float(vals.max()) if vals.size else None
    if isinstance(value, list):
        flat: list[float] = []
        stack: list[Any] = list(value)
        while stack:
            x = stack.pop()
            if isinstance(x, list):
                stack.extend(x)
            elif isinstance(x, (int, float)) and not isinstance(x, bool):
                if not math.isnan(x):
                    flat.append(float(x))
        return max(flat) if flat else None
    return None


# Chilean SEN nominal voltage levels (kV) for bus-name parsing.
_SEN_KV_LEVELS = frozenset({23, 33, 66, 100, 110, 154, 220, 345, 500})
_KV_NUM = re.compile(r"\d+")


def _bus_kv(name: str | None) -> float | None:
    """Recover a bus's kV level from its name (e.g. ``Salar110`` → 110).

    PLEXOS-CEN encodes the real voltage in the bus name, not the line
    ``voltage`` field (which is the √S_base loss constant).  Prefers a
    trailing digit group matching a known SEN level; falls back to any
    matching embedded level, then to a trailing 2–3-digit group.
    """
    if not name:
        return None
    nums = [int(g) for g in _KV_NUM.findall(name)]
    for n in reversed(nums):  # trailing first
        if n in _SEN_KV_LEVELS:
            return float(n)
    m = re.search(r"(\d{2,3})\D*$", name)
    return float(m.group(1)) if m else None
