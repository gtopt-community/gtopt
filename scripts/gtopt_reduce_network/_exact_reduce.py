# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Exact network reduction of a DC (Kirchhoff) or transport gtopt case.

Unlike ``reduce`` (k-bus clustering, an approximation), every rule here
leaves the LP's optimal dispatch, objective and the prices of the kept
buses unchanged; it only removes buses and lines.  Four rules, iterated
to a fixed point:

``parallel-merge``
    Lines between the same two buses become one.  Under Kirchhoff the
    members share the angle difference, so member ``i`` carries the share
    ``s_i = (1/x_i) / Σ_j (1/x_j)`` of the corridor flow: ``x_eq =
    1/Σ(1/x_i)`` and the capacity per direction is ``min_i tmax_i / s_i``
    (the first member to saturate).  Under transport (no KVL) the members
    are independent: the capacities add.  A case solved both ways (a
    cascade with transport and Kirchhoff levels: the settings of every
    level are read) merges a group only when both limits coincide.

``series-merge``
    A bus with exactly two lines and nothing else (no generator, demand,
    battery, converter, ...; not referenced by any constraint, reserve
    zone, contingency or bus field) passes the same flow through both
    lines: ``x = Σ x_i``, capacity = the members' minimum per direction.

``dead-end``
    A bare bus with one line carries no flow (KCL): bus and line go.

``antenna``
    A bus with one line whose components are only generators and
    demands moves those components to the other end and drops the line —
    exact only when the line can never bind: the leaf's largest export
    (``Σ pmax``) fits ``tmax`` toward the parent and its largest import
    (``Σ lmax + Σ max(0, -pmin)``) fits ``tmax`` back.  Otherwise the
    antenna stays (``model_options.line_direction_mode = "structural"``
    then handles it inside gtopt).

What never merges (the line keeps its identity; a bus touching it keeps
the line in its degree, so it is never eliminated through it):

* lines referenced by user constraints (inline / ``uc_*.pampl``), line
  commitments, contingencies (``lines`` / ``monitored``), any other
  element, or ``--protect-line``;
* lines with any field beyond the plain DC data (``uid``, ``name``,
  ``type``, ``description``, ``bus_a/b``, scalar ``reactance`` /
  ``voltage`` / ``tmax_ab`` / ``tmax_ba``, a neutral ``tap_ratio`` /
  ``phase_shift_deg``, an always-on ``active``): expansion (``expcap`` /
  ``expmod`` / ``capacity``), schedules, costs, ratings, DLR, ...;
* lines with losses (``resistance`` / ``lossfactor`` > 0 while line
  losses are on): a lossy chain has no exact single-line equivalent
  under gtopt's PWL loss models, so lossy lines are always kept;
* under Kirchhoff: DC links (no ``reactance``) and zero-impedance ties
  (``X = 0`` or ``|X/V²|`` below gtopt's tie floor).  The tie floor of
  gtopt follows the median ``|X/V²|`` per voltage level
  (``tiny_reactance_rel_threshold``), which a reduction moves; the
  reduced case therefore pins it: ``tiny_reactance_rel_threshold = 0``
  and every tie of the full case written with ``reactance = 0`` (a
  declared tie), so exactly the same lines are ties in both cases;
* transformers never merge in series (and never across two known
  voltage levels), as in ``simplify_local``.

The reduction writes, besides the reduced case, the usual artefacts
(busmap, linemap, aggregator, reducer_config) and a mapping JSON with the
share of every original line in its equivalent, from which
:func:`recover_line_flows` rebuilds the per-circuit flows of a solved
reduced run (under transport, parallel members get the capacity-share
split: one optimal split among the equivalent ones).
"""

from __future__ import annotations

import json
import logging
import math
import re
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Iterable

from gtopt_reduce_network._busmap import AggregatorRow, BusmapRow, LinemapRow
from gtopt_reduce_network._io import Case, resolve_bus_ref
from gtopt_reduce_network._protected_lines import collect_protected_lines
from gtopt_reduce_network._reduce import (
    _line_merge_flags,
    is_lindistflow_case,
)

logger = logging.getLogger(__name__)

MAPPING_FORMAT = "gtopt_exact_reduction/1"

#: gtopt defaults (share/gtopt/gtopt-defaults.conf)
DEFAULT_ABS_TIE_FLOOR = 1e-6
DEFAULT_REL_TIE_FLOOR = 0.01

#: Line fields an equivalent can carry (anything else freezes the line).
_PLAIN_LINE_FIELDS = frozenset(
    {
        "uid",
        "name",
        "type",
        "description",
        "bus_a",
        "bus_b",
        "voltage",
        "reactance",
        "resistance",
        "lossfactor",
        "tmax_ab",
        "tmax_ba",
        "tap_ratio",
        "phase_shift_deg",
        "active",
    }
)

#: Bus fields that do not pin a bus.
_PLAIN_BUS_FIELDS = frozenset(
    {"uid", "name", "type", "description", "voltage", "lat", "lon", "active"}
)

#: Arrays whose ``bus`` elements an antenna may move.
_MOVABLE_ARRAYS = ("generator_array", "demand_array")

#: Expansion / capacity fields: a component with one of them has no
#: static upper bound, so it blocks an antenna collapse.
_EXPANSION_FIELDS = ("expcap", "expmod", "capmax", "annual_capcost")

_BUS_REF = re.compile(r'\bbus\s*\(\s*["\']?([^"\')]+)')
_LINE_KEYS = frozenset({"line", "lines", "flow_lines", "monitored", "line_coefs"})


# ---------------------------------------------------------------------------
# Public API
# ---------------------------------------------------------------------------


@dataclass(frozen=True, slots=True)
class ExactConfig:
    """Which exact rules run, and what to protect."""

    parallel: bool = True
    series: bool = True
    dead_ends: bool = True
    antennas: bool = True
    protected_line_uids: tuple[int, ...] = ()
    protected_buses: tuple[str, ...] = ()  # names or uids (as text)
    input_dir: str | None = None  # where the uc_*.pampl files live

    def as_dict(self) -> dict[str, Any]:
        return {
            "mode": "exact",
            "parallel": self.parallel,
            "series": self.series,
            "dead_ends": self.dead_ends,
            "antennas": self.antennas,
            "protected_line_uids": list(self.protected_line_uids),
            "protected_buses": list(self.protected_buses),
        }


@dataclass(slots=True)
class ExactResult:
    case: Case
    busmap: list[BusmapRow]
    linemap: list[LinemapRow]
    aggregator: list[AggregatorRow]
    mapping: dict[str, Any]
    summary: dict[str, Any]


@dataclass(slots=True)
class _Share:
    """Original-line flow = ``sign · (pos if F >= 0 else neg) · F``."""

    sign: int
    pos: float
    neg: float

    def flipped(self) -> _Share:
        return _Share(sign=-self.sign, pos=self.neg, neg=self.pos)

    def scaled(self, pos: float, neg: float) -> _Share:
        return _Share(sign=self.sign, pos=self.pos * pos, neg=self.neg * neg)


@dataclass(slots=True)
class _Edge:
    uid: int
    a: int
    b: int
    x: float  # x_tau = X / V² (inf: no reactance)
    fab: float
    fba: float
    frozen: bool
    barrier: bool = False  # transformer: no series merge
    kv: float | None = None
    src: dict[str, Any] | None = None  # the original line (unmerged)
    voltage: Any = None  # emitted voltage (first member's), None: unset
    members: dict[int, _Share] = field(default_factory=dict)
    rules: list[str] = field(default_factory=list)

    def other(self, bus: int) -> int:
        return self.b if self.a == bus else self.a

    def cap_from(self, bus: int) -> float:
        """Capacity of the direction leaving ``bus``."""
        return self.fab if self.a == bus else self.fba

    def oriented(self, a: int) -> tuple[float, float, dict[int, _Share]]:
        """``(cap a→other, cap other→a, members)`` seen from ``a``."""
        if self.a == a:
            return self.fab, self.fba, dict(self.members)
        return (
            self.fba,
            self.fab,
            {u: s.flipped() for u, s in self.members.items()},
        )


def exact_reduce(case: Case, config: ExactConfig | None = None) -> ExactResult:
    """Reduce ``case`` exactly (the input is not mutated)."""
    cfg = config or ExactConfig()
    if is_lindistflow_case(case):
        raise ValueError(
            "exact-reduce supports the DC (Kirchhoff) and transport models "
            "only; use leaf-eliminate for a LinDistFlow case"
        )
    red = _Reducer(case.deepcopy(), cfg)
    red.run()
    return red.result()


def recover_line_flows(
    mapping: dict[str, Any],
    eq_flows: dict[int, Any],
    injections: dict[int, Any] | None = None,
) -> dict[int, Any]:
    """Per original line, its flow from the reduced run.

    ``eq_flows``: reduced line uid -> flow (scalar or numpy array, one
    entry per block).  ``injections``: leaf bus uid -> net injection
    (generation - load) of the components the antenna moved, needed for
    ``antenna`` lines; a ``dead-end`` line carries 0.
    """
    import numpy as np  # pylint: disable=import-outside-toplevel

    out: dict[int, Any] = {}
    for row in mapping["lines"]:
        uid = int(row["uid"])
        rule = row["rule"]
        if rule == "dead-end":
            out[uid] = 0.0
            continue
        if rule == "antenna":
            source = injections or {}
            key = int(row["leaf_bus"])
        else:
            source = eq_flows
            key = int(row["equivalent"])
        if key not in source:
            continue
        flow = np.asarray(source[key], dtype=float)
        share = np.where(flow >= 0.0, float(row["share_pos"]), float(row["share_neg"]))
        out[uid] = int(row["sign"]) * share * flow
    return out


def load_mapping(path: str | Path) -> dict[str, Any]:
    """Read an exact-reduction mapping JSON."""
    with Path(path).open(encoding="utf-8") as f:
        data = json.load(f)
    if not isinstance(data, dict) or data.get("format") != MAPPING_FORMAT:
        raise ValueError(f"{path}: not a gtopt exact-reduction mapping")
    return data


def save_mapping(mapping: dict[str, Any], path: str | Path) -> None:
    """Write an exact-reduction mapping JSON."""
    p = Path(path)
    p.parent.mkdir(parents=True, exist_ok=True)
    with p.open("w", encoding="utf-8") as f:
        json.dump(mapping, f, indent=1)
        f.write("\n")


# ---------------------------------------------------------------------------
# Case inspection helpers
# ---------------------------------------------------------------------------


def _model_opt(case: Case, key: str) -> Any:
    mo = case.options.get("model_options")
    if isinstance(mo, dict) and key in mo:
        return mo[key]
    return case.options.get(key)


_NETWORK_KEYS = (
    "use_single_bus",
    "use_kirchhoff",
    "use_line_losses",
    "line_losses_mode",
)


def model_variants(case: Case) -> list[dict[str, Any]]:
    """The network settings the case is solved with: the case's own, and
    one per cascade level (its ``model_options`` over the case's)."""
    base = {k: _model_opt(case, k) for k in _NETWORK_KEYS}
    cascade = case.options.get("cascade_options")
    levels = cascade.get("level_array") if isinstance(cascade, dict) else None
    if not isinstance(levels, list) or not levels:
        return [base]
    out = []
    for level in levels:
        mo = level.get("model_options") if isinstance(level, dict) else None
        merged = dict(base)
        if isinstance(mo, dict):
            merged.update({k: mo[k] for k in _NETWORK_KEYS if k in mo})
        out.append(merged)
    return out


def _networked(v: dict[str, Any]) -> bool:
    return v.get("use_single_bus") is not True


def uses_kirchhoff(case: Case) -> bool:
    """True when some solve of the case emits KVL rows (``use_kirchhoff``,
    default on, and not ``use_single_bus``)."""
    return any(
        _networked(v) and v.get("use_kirchhoff") is not False
        for v in model_variants(case)
    )


def uses_transport(case: Case) -> bool:
    """True when some solve of the case is a transport model
    (``use_kirchhoff = false`` on a multi-bus network)."""
    return any(
        _networked(v) and v.get("use_kirchhoff") is False for v in model_variants(case)
    )


def losses_globally_off(case: Case) -> bool:
    """True when every multi-bus solve has line losses off for lines
    without own loss fields (``use_line_losses = false`` or
    ``line_losses_mode = none``)."""

    def off(v: dict[str, Any]) -> bool:
        if v.get("use_line_losses") is False:
            return True
        mode = v.get("line_losses_mode")
        return isinstance(mode, str) and mode.strip().lower() == "none"

    return all(off(v) for v in model_variants(case) if _networked(v))


def _is_number(v: Any) -> bool:
    return isinstance(v, (int, float)) and not isinstance(v, bool)


def _num(v: Any) -> float | None:
    """``v`` as a float when it is a JSON number, else None."""
    return float(v) if _is_number(v) else None


def _sched_extreme(value: Any, *, upper: bool) -> float | None:
    """Max (``upper``) / min of a scalar or inline schedule; None for a
    file-backed or empty value."""
    if _is_number(value):
        return float(value)
    if isinstance(value, list):
        flat: list[float] = []
        stack: list[Any] = [value]
        while stack:
            item = stack.pop()
            if isinstance(item, list):
                stack.extend(item)
            elif _is_number(item):
                flat.append(float(item))
            else:
                return None
        if not flat:
            return None
        return max(flat) if upper else min(flat)
    return None


def _cap(value: Any) -> float | None:
    """Scalar flow limit (None: not mergeable); unset = unlimited."""
    if value is None:
        return math.inf
    if _is_number(value):
        return float(value)
    return None


def _repr_voltage(line: dict[str, Any]) -> float | None:
    """gtopt's ``line_repr_voltage``: 1 when unset, the largest entry of
    an inline schedule, None for a file-backed value."""
    v_val = line.get("voltage")
    if v_val is None:
        return 1.0
    if _is_number(v_val):
        return float(v_val)
    if isinstance(v_val, list) and all(_is_number(e) for e in v_val):
        return max((abs(float(e)) for e in v_val), default=0.0)
    return None


def line_reactance_pu(line: dict[str, Any]) -> float | None:
    """``|X/V²|`` as gtopt's tie-floor median reads it (None: no value)."""
    x_val = line.get("reactance")
    v = _repr_voltage(line)
    if x_val is None or v is None or v == 0.0:
        return None
    if _is_number(x_val):
        x = float(x_val)
    elif isinstance(x_val, list):
        x = next((float(e) for e in x_val if _is_number(e) and e != 0.0), 0.0)
    else:
        return None
    pu = abs(x / (v * v))
    return pu if pu > 0.0 and math.isfinite(pu) else None


def _level_key(v: float) -> float:
    """The per-level tie floor key: the voltage rounded to 1e-6 kV."""
    return round(abs(v) * 1e6) / 1e6


def _median(xs: list[float]) -> float:
    return sorted(xs)[len(xs) // 2]  # gtopt: nth_element at n/2


@dataclass(frozen=True, slots=True)
class TieFloor:
    """gtopt's zero-impedance floor of a case (see ``planning_lp.cpp``)."""

    abs_floor: float
    rel: float
    levels: dict[float, float]  # level key -> floor (per-level scope)
    global_floor: float

    def floor_of(self, line: dict[str, Any]) -> float:
        v = _repr_voltage(line)
        if self.levels and v is not None:
            return self.levels.get(_level_key(v), self.abs_floor)
        if self.levels:
            return self.abs_floor
        return self.global_floor

    def is_tie(self, line: dict[str, Any]) -> bool:
        x_val = line.get("reactance")
        if x_val is None:
            return False
        if _is_number(x_val) and float(x_val) == 0.0:
            return True
        pu = line_reactance_pu(line)
        if pu is None:
            return False
        return pu < self.floor_of(line)

    @property
    def max_floor(self) -> float:
        return max([self.abs_floor, self.global_floor, *self.levels.values()])


def tie_floor(case: Case) -> TieFloor:
    """Mirror of gtopt's tie floor: ``max(abs, rel · median |X/V²|)``, the
    median per line voltage level (default scope) or global."""
    abs_raw = _model_opt(case, "dc_line_reactance_threshold")
    rel_raw = _model_opt(case, "tiny_reactance_rel_threshold")
    abs_floor = float(abs_raw) if _is_number(abs_raw) else DEFAULT_ABS_TIE_FLOOR
    rel = float(rel_raw) if _is_number(rel_raw) else DEFAULT_REL_TIE_FLOOR
    scope = _model_opt(case, "tiny_reactance_rel_scope")
    per_level = not (isinstance(scope, str) and scope.strip().lower() == "global")
    if not rel > 0.0:
        return TieFloor(abs_floor, rel, {}, abs_floor)
    by_level: dict[float, list[float]] = {}
    pooled: list[float] = []
    for ln in case.array("line_array"):
        pu = line_reactance_pu(ln)
        if pu is None:
            continue
        pooled.append(pu)
        # a pu value implies a resolved voltage
        by_level.setdefault(_level_key(_repr_voltage(ln) or 1.0), []).append(pu)
    if per_level and len(by_level) > 1:
        levels = {k: max(abs_floor, rel * _median(v)) for k, v in by_level.items()}
        return TieFloor(abs_floor, rel, levels, abs_floor)
    glob = max(abs_floor, rel * _median(pooled)) if pooled else abs_floor
    return TieFloor(abs_floor, rel, {}, glob)


def _collect_refs(value: Any, out: set[str]) -> None:
    """Every scalar under a JSON value (ids, names; bools / nulls skipped)."""
    if isinstance(value, dict):
        value = list(value.values())
    if isinstance(value, list):
        for item in value:
            _collect_refs(item, out)
    elif value is not None and not isinstance(value, bool):
        out.add(str(value).strip())


def element_references(case: Case) -> tuple[set[str], set[str]]:
    """``(line refs, bus refs)`` held by every system element other than
    buses, lines and the movable ``bus`` of generators / demands."""
    line_refs: set[str] = set()
    bus_refs: set[str] = set()
    for arr_name, arr in case.system.items():
        if arr_name in ("bus_array", "line_array") or not isinstance(arr, list):
            continue
        for elem in arr:
            if not isinstance(elem, dict):
                continue
            for key, value in elem.items():
                if key in _LINE_KEYS or key.endswith(("_line", "_lines")):
                    _collect_refs(value, line_refs)
                elif "bus" in key:
                    if key == "bus" and arr_name in _MOVABLE_ARRAYS:
                        continue
                    _collect_refs(value, bus_refs)
    return line_refs, bus_refs


def constraint_bus_refs(case: Case, input_dir: Path | None) -> set[str]:
    """Bus names referenced as ``bus("...")`` by user constraints."""
    refs: set[str] = set()
    for uc in case.array("user_constraint_array"):
        refs.update(_BUS_REF.findall(str(uc.get("expression", ""))))
    files = case.system.get("user_constraint_files")
    if input_dir is not None:
        paths: Iterable[Path]
        if isinstance(files, list):
            paths = [input_dir / str(f) for f in files]
        else:
            paths = sorted(input_dir.glob("uc_*.pampl"))
        for p in paths:
            if p.is_file():
                refs.update(_BUS_REF.findall(p.read_text(encoding="utf-8")))
    return {r.strip() for r in refs}


def _resolve_refs(
    refs: Iterable[str], by_name: dict[str, int], uids: set[int]
) -> set[int]:
    out: set[int] = set()
    for ref in refs:
        if ref in by_name:
            out.add(by_name[ref])
        elif ref.lstrip("-").isdigit() and int(ref) in uids:
            out.add(int(ref))
    return out


# ---------------------------------------------------------------------------
# The reducer
# ---------------------------------------------------------------------------


class _Reducer:  # pylint: disable=too-many-instance-attributes
    def __init__(self, case: Case, cfg: ExactConfig) -> None:
        self.case = case
        self.cfg = cfg
        self.kirchhoff = uses_kirchhoff(case)
        self.transport = uses_transport(case)
        self.lossless_global = losses_globally_off(case)
        self.floor = tie_floor(case)
        self.edges: dict[int, _Edge] = {}
        self.buses: set[int] = set(case.bus_name_by_uid)
        self.pinned: set[int] = set()
        self.frozen_reason: dict[int, str] = {}
        self.protected_lines: set[int] = set()
        self.ties: set[int] = set()
        self.no_kvl_buses: set[int] = set()
        self.kept_antennas: set[int] = set()
        # (array, component uid) -> original bus uid
        self.comp_bus: dict[tuple[str, int], int] = {}
        # bus uid -> [(array, element)] of the movable components it hosts
        self.comps: dict[int, list[tuple[str, dict[str, Any]]]] = {}
        self.parent: dict[int, int] = {}  # removed bus -> neighbour
        self.dropped_rows: list[dict[str, Any]] = []
        self.counts = {
            "parallel-merge": 0,
            "series-merge": 0,
            "dead-end": 0,
            "antenna": 0,
            "antenna-kept": 0,
            "parallel-kept-mixed": 0,
        }
        self.next_uid = 0
        self.n_buses0 = len(self.buses)
        self.n_lines0 = len(case.array("line_array"))

    # -- setup ------------------------------------------------------------

    def _bus_uid(self, ref: Any) -> int | None:
        try:
            return resolve_bus_ref(self.case, ref)
        except (KeyError, TypeError):
            return None

    def _protect(self) -> None:
        case = self.case
        input_dir = Path(self.cfg.input_dir) if self.cfg.input_dir else None
        uc_lines, _ = collect_protected_lines(case, input_dir=input_dir)
        line_by_name = {
            str(ln["name"]): int(ln["uid"])
            for ln in case.array("line_array")
            if "name" in ln
        }
        line_uids = {int(ln["uid"]) for ln in case.array("line_array")}
        line_refs, bus_refs = element_references(case)
        bus_refs |= constraint_bus_refs(case, input_dir)
        bus_refs |= set(self.cfg.protected_buses)
        self.protected_lines = (
            uc_lines
            | _resolve_refs(line_refs, line_by_name, line_uids)
            | {int(u) for u in self.cfg.protected_line_uids}
        )
        missing = set(self.cfg.protected_line_uids) - line_uids
        if missing:
            raise ValueError(
                f"protected line uid(s) {sorted(missing)} not in line_array"
            )
        self.pinned = _resolve_refs(bus_refs, case.bus_uid_by_name, self.buses)
        for bus in case.array("bus_array"):
            uid = int(bus["uid"])
            extra = {k for k, v in bus.items() if v is not None} - _PLAIN_BUS_FIELDS
            if extra or not _always_active(bus.get("active")):
                self.pinned.add(uid)
        kth = _num(_model_opt(case, "kirchhoff_threshold"))
        if self.kirchhoff:
            # Bus.needs_kirchhoff: use_kirchhoff (default on) and V > threshold
            for bus in case.array("bus_array"):
                v = _num(bus.get("voltage"))
                low = kth is not None and v is not None and v <= kth
                if low or bus.get("use_kirchhoff") is False:
                    self.no_kvl_buses.add(int(bus["uid"]))
            self.pinned |= self.no_kvl_buses
        for arr_name in _MOVABLE_ARRAYS:
            for elem in case.array(arr_name):
                b = self._bus_uid(elem.get("bus"))
                if b is not None:
                    self.comps.setdefault(b, []).append((arr_name, elem))
                    self.comp_bus[(arr_name, int(elem.get("uid", 0)))] = b

    def _freeze_reason(self, ln: dict[str, Any]) -> str | None:
        uid = int(ln["uid"])
        if uid in self.protected_lines:
            return "protected"
        extra = {k for k, v in ln.items() if v is not None} - _PLAIN_LINE_FIELDS
        if extra:
            return "fields " + ",".join(sorted(extra))
        if not _always_active(ln.get("active")):
            return "active schedule"
        for key, neutral in (("tap_ratio", 1.0), ("phase_shift_deg", 0.0)):
            v = ln.get(key)
            if v is not None and not (_is_number(v) and float(v) == neutral):
                return key
        for key in ("tmax_ab", "tmax_ba"):
            if _cap(ln.get(key)) is None:
                return f"{key} schedule"
        r = ln.get("resistance")
        lf = ln.get("lossfactor")
        for key, v in (("resistance", r), ("lossfactor", lf)):
            if v is not None and not _is_number(v):
                return f"{key} schedule"
        lossy = (_num(r) or 0.0) > 0.0 or (_num(lf) or 0.0) > 0.0
        if lossy and not self.lossless_global:
            return "losses"
        v = ln.get("voltage")
        if v is not None and not _is_number(v):
            return "voltage schedule"
        x = ln.get("reactance")
        if x is not None and not _is_number(x):
            return "reactance schedule"
        if self.kirchhoff:
            kind = ln.get("type")
            if x is None or (isinstance(kind, str) and kind.strip().lower() == "dc"):
                return "dc link"
            if uid in self.ties:
                return "tie"
            ends = {self._bus_uid(ln.get(k)) for k in ("bus_a", "bus_b")}
            if ends & self.no_kvl_buses:
                return "bus without kirchhoff"
        return None

    def _build(self) -> None:
        case = self.case
        if self.kirchhoff:
            self.ties = {
                int(ln["uid"])
                for ln in case.array("line_array")
                if self.floor.is_tie(ln)
            }
            if self.floor.rel > 0.0:
                for ln in case.array("line_array"):
                    pu = line_reactance_pu(ln)
                    scalar = _is_number(ln.get("reactance")) and (
                        ln.get("voltage") is None or _is_number(ln.get("voltage"))
                    )
                    if not scalar and pu is not None and pu < self.floor.max_floor:
                        raise ValueError(
                            f"line uid={ln['uid']}: scheduled reactance/voltage "
                            "near the tie floor; set model_options."
                            "tiny_reactance_rel_threshold = 0 in the input to "
                            "reduce it exactly"
                        )
        xfmr, _, kv = _line_merge_flags(case)
        max_uid = 0
        for ln in case.array("line_array"):
            uid = int(ln["uid"])
            max_uid = max(max_uid, uid)
            a = self._bus_uid(ln.get("bus_a"))
            b = self._bus_uid(ln.get("bus_b"))
            reason = self._freeze_reason(ln)
            if a is None or b is None or a == b:
                reason = reason or "unresolved endpoints"
            if reason is not None:
                self.frozen_reason[uid] = reason
            x_pu = line_reactance_pu(ln) if self.kirchhoff else None
            fab = _cap(ln.get("tmax_ab"))
            fba = _cap(ln.get("tmax_ba"))
            self.edges[uid] = _Edge(
                uid=uid,
                a=a if a is not None else -1,
                b=b if b is not None else -1,
                x=(x_pu if x_pu is not None else math.inf) if self.kirchhoff else 0.0,
                fab=fab if fab is not None else math.inf,
                fba=fba if fba is not None else math.inf,
                frozen=reason is not None,
                barrier=uid in xfmr,
                kv=kv.get(uid),
                src=ln,
                voltage=ln.get("voltage"),
                members={uid: _Share(sign=1, pos=1.0, neg=1.0)},
            )
        self.next_uid = max_uid + 1_000_001

    # -- incidence ----------------------------------------------------------

    def _incident(self) -> dict[int, list[_Edge]]:
        inc: dict[int, list[_Edge]] = {u: [] for u in self.buses}
        for e in self.edges.values():
            for end in (e.a, e.b):
                if end in inc:
                    inc[end].append(e)
        return inc

    def _alloc(self) -> int:
        u = self.next_uid
        self.next_uid += 1
        return u

    # -- rules --------------------------------------------------------------

    def _parallel_pass(self) -> int:
        groups: dict[tuple[int, int], list[_Edge]] = {}
        for e in self.edges.values():
            if not e.frozen:
                groups.setdefault((min(e.a, e.b), max(e.a, e.b)), []).append(e)
        merged = 0
        for (a, b), group in groups.items():
            for sub in _by_voltage_class(group) if self.kirchhoff else [group]:
                if len(sub) >= 2 and self._merge_parallel(a, b, sub):
                    merged += 1
        return merged

    def _merge_parallel(self, a: int, b: int, group: list[_Edge]) -> bool:
        oriented = [e.oriented(a) for e in group]
        sum_ab = sum(o[0] for o in oriented)
        sum_ba = sum(o[1] for o in oriented)
        if self.kirchhoff:
            susc = [1.0 / e.x for e in group]
            total = sum(susc)
            x_eq = 1.0 / total
            if x_eq < self.floor.abs_floor:
                return False  # would become a tie in the reduced case
            shares = [(s / total, s / total) for s in susc]
            fab = min(o[0] / s[0] for o, s in zip(oriented, shares))
            fba = min(o[1] / s[1] for o, s in zip(oriented, shares))
            if self.transport and not (
                _same_cap(fab, sum_ab) and _same_cap(fba, sum_ba)
            ):
                # Kirchhoff and transport solves share this network: the
                # share capacity is exact only for the KVL ones, the sum
                # only for the transport ones.
                self.counts["parallel-kept-mixed"] += 1
                return False
        else:
            x_eq = 0.0
            fab = sum_ab
            fba = sum_ba
            shares = list(
                zip(
                    _cap_shares([o[0] for o in oriented]),
                    _cap_shares([o[1] for o in oriented]),
                )
            )
        members: dict[int, _Share] = {}
        for (_, _, mem), (s_pos, s_neg) in zip(oriented, shares):
            for u, sh in mem.items():
                members[u] = sh.scaled(s_pos, s_neg)
        new = _Edge(
            uid=self._alloc(),
            a=a,
            b=b,
            x=x_eq,
            fab=fab,
            fba=fba,
            frozen=False,
            barrier=any(e.barrier for e in group)
            or len({e.kv for e in group if e.kv is not None}) > 1,
            kv=next((e.kv for e in group if e.kv is not None), None),
            voltage=group[0].voltage,
            members=members,
            rules=sorted({r for e in group for r in e.rules} | {"parallel-merge"}),
        )
        for e in group:
            del self.edges[e.uid]
        self.edges[new.uid] = new
        self.counts["parallel-merge"] += 1
        return True

    def _leaf_pass(self) -> int:
        removed = 0
        inc = self._incident()
        for bus in sorted(self.buses):
            if bus in self.pinned or bus not in self.buses:
                continue
            edges = inc.get(bus, [])
            if len(edges) != 1 or edges[0].frozen:
                continue
            e = edges[0]
            parent = e.other(bus)
            comps = self.comps.get(bus, [])
            if not comps:
                if not self.cfg.dead_ends:
                    continue
                self._drop_leaf(bus, parent, e, "dead-end")
            else:
                if not self.cfg.antennas:
                    continue
                if not self._antenna_never_binds(bus, e, comps):
                    self.kept_antennas.add(bus)
                    continue
                self.kept_antennas.discard(bus)
                self._drop_leaf(bus, parent, e, "antenna")
                self.comps.setdefault(parent, []).extend(comps)
            self.comps.pop(bus, None)
            removed += 1
            inc = self._incident()
        return removed

    def _antenna_never_binds(
        self, bus: int, e: _Edge, comps: list[tuple[str, dict[str, Any]]]
    ) -> bool:
        export = 0.0
        imp = 0.0
        for arr_name, elem in comps:
            if any(elem.get(k) is not None for k in _EXPANSION_FIELDS):
                return False
            if arr_name == "generator_array":
                up_raw = elem.get("pmax")
                if up_raw is None:
                    up_raw = elem.get("capacity")
                up = _sched_extreme(up_raw, upper=True)
                low_raw = elem.get("pmin")
                low = 0.0 if low_raw is None else _sched_extreme(low_raw, upper=False)
                if up is None or low is None:
                    return False
                export += max(up, 0.0)
                imp += max(-low, 0.0)
            else:
                up = _sched_extreme(elem.get("lmax"), upper=True)
                if up is None:
                    return False
                imp += max(up, 0.0)
        out_cap = e.cap_from(bus)
        in_cap = e.cap_from(e.other(bus))
        return export <= out_cap and imp <= in_cap

    def _drop_leaf(self, bus: int, parent: int, e: _Edge, rule: str) -> None:
        # Flow leaf→parent of the line = net injection of the leaf (antenna)
        _, _, members = e.oriented(bus)
        for u, sh in members.items():
            self.dropped_rows.append(
                {
                    "uid": u,
                    "rule": rule,
                    "leaf_bus": bus,
                    "parent_bus": parent,
                    # orig flow = sign·share·F(leaf→parent); shares of a
                    # merged antenna are kept for the record
                    "sign": sh.sign,
                    "share_pos": sh.pos,
                    "share_neg": sh.neg,
                }
            )
        del self.edges[e.uid]
        self.buses.discard(bus)
        self.parent[bus] = parent
        self.counts[rule] += 1

    def _series_pass(self) -> int:
        removed = 0
        inc = self._incident()
        for bus in sorted(self.buses):
            if bus in self.pinned or self.comps.get(bus):
                continue
            edges = inc.get(bus, [])
            if len(edges) != 2 or any(e.frozen for e in edges):
                continue
            e1, e2 = edges
            o1, o2 = e1.other(bus), e2.other(bus)
            if o1 == o2:
                continue  # a loop through the bus: parallel pass first
            if e1.barrier or e2.barrier:
                continue
            if self.kirchhoff and (e1.voltage is None) != (e2.voltage is None):
                continue  # p.u. and Ω/kV members: no common X / V² base
            if (
                e1.kv is not None
                and e2.kv is not None
                and abs(e1.kv - e2.kv) > 0.05 * max(e1.kv, e2.kv)
            ):
                continue
            self._merge_series(bus, e1, e2, o1, o2)
            removed += 1
            inc = self._incident()
        return removed

    def _merge_series(self, bus: int, e1: _Edge, e2: _Edge, o1: int, o2: int) -> None:
        f1_ab, f1_ba, m1 = e1.oriented(o1)  # o1 → bus
        f2_ab, f2_ba, m2 = e2.oriented(bus)  # bus → o2
        members = {**m1, **m2}
        new = _Edge(
            uid=self._alloc(),
            a=o1,
            b=o2,
            x=e1.x + e2.x,
            fab=min(f1_ab, f2_ab),
            fba=min(f1_ba, f2_ba),
            frozen=False,
            kv=e1.kv if e1.kv is not None else e2.kv,
            voltage=e1.voltage,
            members=members,
            rules=sorted(set(e1.rules) | set(e2.rules) | {"series-merge"}),
        )
        del self.edges[e1.uid]
        del self.edges[e2.uid]
        self.edges[new.uid] = new
        self.buses.discard(bus)
        self.parent[bus] = o1
        self.counts["series-merge"] += 1

    # -- driver -------------------------------------------------------------

    def run(self) -> None:
        self._protect()
        self._build()
        changed = True
        while changed:
            changed = False
            if self.cfg.parallel and self._parallel_pass():
                changed = True
            if (self.cfg.dead_ends or self.cfg.antennas) and self._leaf_pass():
                changed = True
            if self.cfg.series and self._series_pass():
                changed = True

    # -- output -------------------------------------------------------------

    def _rep(self, bus: int) -> int:
        # parents always point at a bus alive at removal time: a forest
        while bus in self.parent:
            bus = self.parent[bus]
        return bus

    def _emit_line(self, e: _Edge) -> dict[str, Any]:
        if e.src is not None:
            kept = dict(e.src)
            if e.uid in self.ties and self.floor.rel > 0.0:
                kept["reactance"] = 0.0  # declared tie (floor pinned)
            return kept
        name_of = self.case.bus_name_by_uid
        entry: dict[str, Any] = {
            "uid": e.uid,
            "name": f"exact_{e.uid}",
            "bus_a": name_of.get(e.a, e.a),
            "bus_b": name_of.get(e.b, e.b),
        }
        if self.kirchhoff:
            v = float(e.voltage) if _is_number(e.voltage) else 1.0
            if e.voltage is not None:
                entry["voltage"] = e.voltage
            entry["reactance"] = e.x * v * v
        else:
            # transport: no KVL, the reactance is informative only
            pass
        if math.isfinite(e.fab):
            entry["tmax_ab"] = e.fab
        if math.isfinite(e.fba):
            entry["tmax_ba"] = e.fba
        return entry

    def result(self) -> ExactResult:  # pylint: disable=too-many-locals
        case = self.case
        name_of = dict(case.bus_name_by_uid)
        kept_buses = sorted(self.buses)
        busmap = [
            BusmapRow(original_bus_uid=u, cluster_bus_uid=self._rep(u))
            for u in sorted(name_of)
        ]
        # Components: move to the representative (antennas only move them).
        aggregator: list[AggregatorRow] = []
        for arr_name in _MOVABLE_ARRAYS:
            for elem in case.array(arr_name):
                ref = elem.get("bus")
                orig = self._bus_uid(ref)
                if orig is None:
                    continue
                rep = self._rep(orig)
                if rep != orig:
                    elem["bus"] = name_of[rep] if isinstance(ref, str) else rep
                aggregator.append(
                    AggregatorRow(
                        component_kind=arr_name.removesuffix("_array"),
                        component_uid=int(elem.get("uid", 0)),
                        original_bus_uid=orig,
                        cluster_bus_uid=rep,
                        share=1.0,
                    )
                )
        by_uid = {int(b["uid"]): b for b in case.array("bus_array")}
        case.system["bus_array"] = [by_uid[u] for u in kept_buses]
        surviving = sorted(self.edges.values(), key=lambda e: e.uid)
        case.system["line_array"] = [self._emit_line(e) for e in surviving]
        if self.kirchhoff and self.floor.rel > 0.0:
            mo = case.options.setdefault("model_options", {})
            mo["tiny_reactance_rel_threshold"] = 0.0
        case.bus_uid_by_name = {name_of[u]: u for u in kept_buses if u in name_of}
        case.bus_name_by_uid = {u: name_of[u] for u in kept_buses}

        linemap: list[LinemapRow] = []
        rows: list[dict[str, Any]] = []
        for e in surviving:
            for u, sh in sorted(e.members.items()):
                rule = "+".join(e.rules) if e.rules else "kept"
                linemap.append(LinemapRow(u, e.uid, rule))
                rows.append(
                    {
                        "uid": u,
                        "rule": rule,
                        "equivalent": e.uid,
                        "sign": sh.sign,
                        "share_pos": sh.pos,
                        "share_neg": sh.neg,
                    }
                )
        for row in self.dropped_rows:
            linemap.append(LinemapRow(int(row["uid"]), None, str(row["rule"])))
            rows.append(row)
        linemap.sort(key=lambda r: r.original_line_uid)
        rows.sort(key=lambda r: int(r["uid"]))
        self.counts["antenna-kept"] = len(self.kept_antennas & self.buses)
        frozen_counts: dict[str, int] = {}
        for reason in self.frozen_reason.values():
            keys = (
                [f"field:{f}" for f in reason.removeprefix("fields ").split(",")]
                if reason.startswith("fields ")
                else [reason]
            )
            for key in keys:
                frozen_counts[key] = frozen_counts.get(key, 0) + 1
        summary = {
            "model": "+".join(
                m
                for m, on in (
                    ("kirchhoff", self.kirchhoff),
                    ("transport", self.transport),
                )
                if on
            )
            or "single_bus",
            "buses": f"{self.n_buses0} -> {len(kept_buses)}",
            "lines": f"{self.n_lines0} -> {len(surviving)}",
            "rules": dict(self.counts),
            "frozen_lines": dict(sorted(frozen_counts.items())),
            "pinned_buses": len(self.pinned),
            "ties_pinned": len(self.ties) if self.floor.rel > 0.0 else 0,
        }
        mapping = {
            "format": MAPPING_FORMAT,
            "model": summary["model"],
            "lines": rows,
            "buses": [
                {"uid": r.original_bus_uid, "representative": r.cluster_bus_uid}
                for r in busmap
            ],
            "leaf_components": self._leaf_components(),
        }
        return ExactResult(case, busmap, linemap, aggregator, mapping, summary)

    def _leaf_components(self) -> dict[str, dict[str, list[int]]]:
        """Per removed antenna leaf: the generators / demands of the whole
        subtree it fed (their net injection is the antenna flow)."""
        out: dict[str, dict[str, list[int]]] = {}
        antenna_leaves = {
            int(r["leaf_bus"]) for r in self.dropped_rows if r["rule"] == "antenna"
        }
        if not antenna_leaves:
            return out
        for leaf in sorted(antenna_leaves):
            gens: list[int] = []
            dems: list[int] = []
            for (arr_name, uid), b in self.comp_bus.items():
                if self._under(b, leaf):
                    (gens if arr_name == "generator_array" else dems).append(uid)
            out[str(leaf)] = {"generators": sorted(gens), "demands": sorted(dems)}
        return out

    def _under(self, bus: int, leaf: int) -> bool:
        """True when ``bus`` was merged into ``leaf`` (or is ``leaf``)
        before ``leaf`` itself was removed."""
        while True:
            if bus == leaf:
                return True
            if bus not in self.parent:
                return False
            bus = self.parent[bus]


def _always_active(value: Any) -> bool:
    if value is None:
        return True
    if isinstance(value, bool):
        return value
    if _is_number(value):
        return float(value) != 0.0
    return False


def _by_voltage_class(group: list[_Edge]) -> list[list[_Edge]]:
    """``group`` split into members with / without a line voltage (a
    p.u. and an Ω/kV impedance share no X / V² base)."""
    with_v = [e for e in group if e.voltage is not None]
    without = [e for e in group if e.voltage is None]
    return [g for g in (with_v, without) if g]


def _same_cap(c1: float, c2: float) -> bool:
    """Equal capacities (both unlimited, or within 1e-12 relative)."""
    if math.isinf(c1) or math.isinf(c2):
        return math.isinf(c1) and math.isinf(c2)
    return abs(c1 - c2) <= 1e-12 * max(abs(c1), abs(c2), 1.0)


def _cap_shares(caps: list[float]) -> list[float]:
    """Capacity shares of a transport parallel group (one optimal split)."""
    inf = [math.isinf(c) for c in caps]
    if any(inf):
        n = sum(inf)
        return [1.0 / n if i else 0.0 for i in inf]
    total = sum(caps)
    if total <= 0.0:
        return [1.0 / len(caps)] * len(caps)
    return [c / total for c in caps]
