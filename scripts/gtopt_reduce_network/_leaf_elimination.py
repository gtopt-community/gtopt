# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Exact leaf elimination for radial LinDistFlow networks.

A leaf bus ``l`` hangs off its junction ``j`` by one branch, so the
branch carries exactly the leaf's net withdrawal::

    P_l = sum(demand load) - sum(generation)
    Q_l = sum(ratio_d * load) - sum(Q_g)        (Q_g = qgen or ratio_g * gen)

and the LinDistFlow drop row of the branch gives the leaf voltage::

    w_l = w_j - kr * P_l - kx * Q_l,   kr = 2r/V^2,  kx = 2x/V^2

(``source/line_lindistflow.cpp``; the same form whichever end is the
leaf, because ``P_ab`` changes sign with the orientation).  Moving the
leaf's demands and generators to ``j`` keeps the junction's active and
reactive balances exact; the optimum is unchanged provided the rows the
leaf and its branch imposed are kept:

* leaf voltage limits ``vmin_l^2 <= w_j - kr P_l - kx Q_l <= vmax_l^2``
  (``ldf_vmin_margin`` / ``ldf_vmax_margin`` applied);
* branch flow bounds ``-tmax_ba <= P_ab <= tmax_ab``;
* the branch MVA polygon ``cos(t_k) P_ab + sin(t_k) Q_ab <= S``
  (``mva_polygon_sides``, ``mva_polygon_inscribed``).

Every row is first CERTIFIED by interval arithmetic over the injection
bounds (generator ``[min(0, pmin), min(pmax, capacity * profile)]``,
demand ``[0, lmax]``, ``qgen`` in ``[qmin, qmax]``) and the junction's
own ``w`` bounds; a row whose largest value cannot exceed its limit in
any block is dropped.  The others are kept as user constraints over
``bus.vsq``, ``generator.generation``, ``demand.load`` and
``generator.qgen`` (the pampl-bus-vsq-qgen work).

Elimination iterates: a junction left with one branch is a leaf of the
reduced network (subtree collapse).  Its branch carries the whole
subtree's net withdrawal (the moved elements are now its own), and the
kept rows anchored at its ``w`` are rewritten through
``w_j = w_k - kr P_j - kx Q_j``, so the voltage drop accumulates along
the path.

Losses.  The P-loss modes of ``use_line_losses`` still apply to the
active balance under LinDistFlow, so removing a lossy branch changes
the model.  ``leaf_loss_policy`` decides (no default):

* ``keep_lossy``: eliminate only branches whose loss model resolves to
  ``none`` (exact);
* ``booked_expected``: book the branch loss as a constant withdrawal at
  the junction per block (a forced demand), evaluated with the line's
  own loss model at the leaf's EXPECTED net flow (demand ``lmax`` minus
  the probability-weighted profile output, no curtailment); the
  a-posteriori certificate (``_leaf_recover``) reports the error;
* ``drop``: no losses on the eliminated branches (a MODEL CHANGE).

A bus is never eliminated when it is a reference bus, in the DC zone of
the mixed model, at or above ``hv_kv``, adjacent to a DC-zone bus
(boundary / head), marked by the user, hosts anything but demands and
generators (capacitors, batteries, ...), carries fields or schedules
the pass does not model, or is referenced by a user constraint.
"""

from __future__ import annotations

import copy
import logging
import math
import re
from collections import Counter
from dataclasses import dataclass, field
from typing import Any, Iterable

import numpy as np

from gtopt_reduce_network._io import Case
from gtopt_reduce_network._leaf_losses import (
    LossModel,
    UnsupportedLossModel,
    line_loss_model,
)

logger = logging.getLogger(__name__)

LOSS_POLICIES = ("keep_lossy", "booked_expected", "drop")

#: Bus ``type`` values that mark a structural role (never eliminated).
ROLE_TYPES = frozenset({"boundary", "head", "yard", "sen_eq", "sen", "slack"})

_BUS_KEYS = frozenset(
    {"uid", "name", "voltage", "vmin_pu", "vmax_pu", "lat", "lon", "type"}
    | {"network_model", "description"}
)
_GEN_KEYS = frozenset(
    {"uid", "name", "bus", "pmin", "pmax", "capacity", "gcost", "qmin", "qmax"}
    | {"power_factor", "lat", "lon", "type", "description"}
)
_DEM_KEYS = frozenset(
    {"uid", "name", "bus", "lmax", "power_factor", "fcost", "lat", "lon", "type"}
    | {"description"}
)
_LINE_KEYS = frozenset(
    {"uid", "name", "bus_a", "bus_b", "voltage", "resistance", "reactance"}
    | {"tmax_ab", "tmax_ba", "type", "lat", "lon", "description"}
    | {"use_line_losses", "line_losses_mode", "loss_segments", "lossfactor"}
    | {"loss_pwl_layout", "loss_allocation_mode"}
)
_PROFILE_KEYS = frozenset({"uid", "name", "generator", "profile", "description"})

#: Relative tolerance of the slackness certificate.
_CERT_RTOL = 1e-9

Atom = tuple[str, int, str]  # (class, uid, attribute)


class _Skip(Exception):
    """A leaf candidate that is not eliminated (the message is the reason)."""


# ---------------------------------------------------------------------------
# Configuration / result
# ---------------------------------------------------------------------------


@dataclass(frozen=True, slots=True)
class LeafConfig:
    """Options of the ``leaf_elimination`` pass."""

    loss_policy: str
    protected_buses: frozenset[str] = frozenset()
    hv_kv: float = 60.0
    max_row_terms: int = 32
    max_rounds: int | None = None

    def __post_init__(self) -> None:
        if self.loss_policy not in LOSS_POLICIES:
            raise ValueError(
                f"leaf_loss_policy must be one of {', '.join(LOSS_POLICIES)} "
                f"(got {self.loss_policy!r})"
            )
        if self.max_row_terms < 1:
            raise ValueError("max_row_terms must be >= 1")


@dataclass(slots=True)
class LinRow:
    """``w_coef * w[anchor] + sum(coef * atom) <= rhs`` (rhs per block)."""

    kind: str
    owner: int  # bus uid whose row it is (the eliminated leaf)
    anchor: int | None
    w_coef: float
    atoms: dict[Atom, float]
    rhs: np.ndarray
    #: The owner's mapping entry, updated when a later substitution
    #: certifies the row slack or when the row is emitted.
    record: dict[str, Any] | None = None

    def n_terms(self) -> int:
        """Number of variables in the row."""
        return len(self.atoms) + (1 if self.anchor is not None else 0)


@dataclass(slots=True)
class LeafRecord:
    """One eliminated leaf (mapping file entry)."""

    order: int
    round: int
    bus_uid: int
    bus_name: str
    junction_uid: int
    line_uid: int
    line_name: str
    leaf_is_a: bool
    kr: float
    kx: float
    moved: list[dict[str, Any]]
    children: list[int]  # line uids eliminated into this leaf before
    loss: dict[str, Any]
    rows: list[dict[str, Any]] = field(default_factory=list)


@dataclass(slots=True)
class LeafResult:
    """Output of :func:`eliminate_leaves`."""

    case: Case
    leaves: list[LeafRecord]
    untouchable: dict[int, str]
    skipped: dict[int, str]
    n_rounds: int
    user_constraints: list[dict[str, Any]]
    loss_demands: list[dict[str, Any]]
    block_duration: dict[int, float] = field(default_factory=dict)

    def summary(self) -> dict[str, Any]:
        """Counts for the log / dry run."""
        kept: Counter[str] = Counter()
        dropped: Counter[str] = Counter()
        for leaf in self.leaves:
            for row in leaf.rows:
                (kept if row["status"] == "kept" else dropped)[row["kind"]] += 1
        return {
            "eliminated_buses": len(self.leaves),
            "eliminated_lines": len(self.leaves),
            "rounds": self.n_rounds,
            "user_constraints": len(self.user_constraints),
            "loss_demands": len(self.loss_demands),
            "rows_kept": dict(sorted(kept.items())),
            "rows_dropped": dict(sorted(dropped.items())),
            "untouchable": dict(Counter(self.untouchable.values()).most_common()),
            "skipped": dict(Counter(self.skipped.values()).most_common()),
        }

    def mapping(self, loss_policy: str) -> dict[str, Any]:
        """The JSON mapping file (see :func:`save_mapping`)."""
        return {
            "format": "gtopt_leaf_elimination/1",
            "loss_policy": loss_policy,
            "model_change": loss_policy == "drop",
            "summary": self.summary(),
            "block_duration": {str(k): v for k, v in self.block_duration.items()},
            "leaves": [
                {
                    "order": leaf.order,
                    "round": leaf.round,
                    "bus_uid": leaf.bus_uid,
                    "bus_name": leaf.bus_name,
                    "junction_uid": leaf.junction_uid,
                    "line_uid": leaf.line_uid,
                    "line_name": leaf.line_name,
                    "leaf_is_a": leaf.leaf_is_a,
                    "kr": leaf.kr,
                    "kx": leaf.kx,
                    "moved": leaf.moved,
                    "children": leaf.children,
                    "loss": leaf.loss,
                    "rows": leaf.rows,
                }
                for leaf in self.leaves
            ],
            "untouchable": [
                {"bus_uid": u, "reason": r} for u, r in sorted(self.untouchable.items())
            ],
            "skipped": [
                {"bus_uid": u, "reason": r} for u, r in sorted(self.skipped.items())
            ],
        }


# ---------------------------------------------------------------------------
# Time structure and schedules
# ---------------------------------------------------------------------------


@dataclass(frozen=True, slots=True)
class _Blocks:
    stage_of: tuple[int, ...]  # stage index of each global block
    pos_of: tuple[int, ...]  # position of the block inside its stage
    stage_sizes: tuple[int, ...]
    prob: np.ndarray  # scenario probabilities (sum 1)

    @property
    def n(self) -> int:
        return len(self.stage_of)

    @classmethod
    def from_case(cls, case: Case) -> _Blocks:
        sim = case.simulation
        n_blocks = len(sim.get("block_array", [])) or 1
        stages = sim.get("stage_array") or [{"first_block": 0, "count_block": n_blocks}]
        stage_of: list[int] = []
        pos_of: list[int] = []
        sizes: list[int] = []
        for t, st in enumerate(stages):
            count = int(st.get("count_block", n_blocks))
            sizes.append(count)
            stage_of.extend([t] * count)
            pos_of.extend(range(count))
        probs = np.array(
            [
                float(s.get("probability_factor", 1.0))
                for s in sim.get("scenario_array", [{}])
            ]
            or [1.0]
        )
        probs = (
            probs / probs.sum()
            if probs.sum() > 0
            else np.full(len(probs), 1.0 / len(probs))
        )
        return cls(tuple(stage_of), tuple(pos_of), tuple(sizes), probs)

    def tb(self, value: Any, default: float) -> np.ndarray:
        """Per-block values of a stage x block schedule."""
        if value is None:
            return np.full(self.n, default)
        if isinstance(value, (bool, str)):
            raise _Skip(
                "schedule from a file" if isinstance(value, str) else "bad value"
            )
        if isinstance(value, (int, float)):
            return np.full(self.n, float(value))
        if (
            isinstance(value, list)
            and len(value) == len(self.stage_sizes)
            and all(
                isinstance(row, list) and len(row) == size
                for row, size in zip(value, self.stage_sizes)
            )
        ):
            return np.array(
                [float(value[t][p]) for t, p in zip(self.stage_of, self.pos_of)]
            )
        raise _Skip("schedule shape")

    def t(self, value: Any, default: float) -> np.ndarray:
        """Per-block values of a per-stage schedule."""
        if value is None:
            return np.full(self.n, default)
        if isinstance(value, (int, float)) and not isinstance(value, bool):
            return np.full(self.n, float(value))
        if isinstance(value, list) and len(value) == len(self.stage_sizes):
            return np.array([float(value[t]) for t in self.stage_of])
        raise _Skip("schedule shape")

    def stb(self, value: Any) -> np.ndarray:
        """``(scenario, block)`` values of a scenario x stage x block schedule."""
        n_scen = len(self.prob)
        if isinstance(value, (int, float)) and not isinstance(value, bool):
            return np.full((n_scen, self.n), float(value))
        if isinstance(value, list) and len(value) == n_scen:
            return np.vstack([self.tb(v, 0.0) for v in value])
        raise _Skip("profile shape")

    def to_tb(self, values: np.ndarray) -> list[list[float]]:
        """Inverse of :meth:`tb` (JSON nested list)."""
        out: list[list[float]] = [[0.0] * size for size in self.stage_sizes]
        for g, (t, p) in enumerate(zip(self.stage_of, self.pos_of)):
            out[t][p] = float(values[g])
        return out


# ---------------------------------------------------------------------------
# Network view
# ---------------------------------------------------------------------------


@dataclass(slots=True)
class _Element:
    kind: str  # "generator" | "demand"
    uid: int
    raw: dict[str, Any] | None  # None for a booked loss demand (not yet in case)
    q_mode: str  # "qgen" | "ratio" | "none"
    q_ratio: float
    is_loss: bool = False


@dataclass(slots=True)
class _Bus:
    uid: int
    name: str
    ldf: bool
    w_lo: float
    w_hi: float
    wmin: float  # leaf limit vmin^2 (0 unset)
    wmax: float  # leaf limit vmax^2 (inf unset)
    reason: str | None
    elements: list[_Element] = field(default_factory=list)
    lines: set[int] = field(default_factory=set)
    rows: list[LinRow] = field(default_factory=list)
    children: list[int] = field(default_factory=list)


@dataclass(slots=True)
class _Line:
    uid: int
    name: str
    a: int
    b: int
    raw: dict[str, Any]
    kr: float
    kx: float
    reason: str | None


def reactive_ratio(power_factor: float) -> float:
    """``gtopt::reactive_ratio``: ``sign(pf)·tan(acos|pf|)``, 0 when undefined."""
    a = abs(power_factor)
    if a >= 1.0 or a <= 0.0:
        return 0.0
    t = math.sqrt(1.0 / (a * a) - 1.0)
    return -t if power_factor < 0.0 else t


def _uc_refs(expressions: Iterable[str]) -> tuple[set[str], set[str]]:
    """Bus and line references (names and uids as strings) of UC expressions."""
    buses: set[str] = set()
    lines: set[str] = set()
    pat = re.compile(r"\b(bus|line)\s*\(\s*(?:(['\"])(.*?)\2|(?:uid:)?(\d+))\s*\)")
    for expr in expressions:
        if re.search(r"\b(?:bus|line)\s*\(\s*\)|sum\s*\(\s*(?:bus|line)\b", expr):
            raise ValueError(
                "leaf elimination: a user constraint iterates over buses or "
                "lines; not supported"
            )
        for m in pat.finditer(expr):
            ref = m.group(3) if m.group(3) is not None else m.group(4)
            (buses if m.group(1) == "bus" else lines).add(ref)
    return buses, lines


class _Network:
    """Mutable view of the LinDistFlow network for the pass."""

    def __init__(self, case: Case, cfg: LeafConfig) -> None:
        self.case = case
        self.cfg = cfg
        self.blocks = _Blocks.from_case(case)
        self.mo: dict[str, Any] = dict(case.options.get("model_options", {}))
        self._check_options()
        self.buses: dict[int, _Bus] = {}
        self.lines: dict[int, _Line] = {}
        self.atoms: dict[Atom, tuple[np.ndarray, np.ndarray, np.ndarray | None]] = {}
        self.untouchable: dict[int, str] = {}
        self.loss_models: dict[int, LossModel | str] = {}
        sys_ = case.system
        uc_exprs = [
            str(u.get("expression", "")) for u in sys_.get("user_constraint_array", [])
        ]
        self.uc_buses, self.uc_lines = _uc_refs(uc_exprs)
        self._build_buses()
        self._build_lines()
        self._build_elements()
        self.next_uid = {
            "demand": 1
            + max([int(d["uid"]) for d in case.array("demand_array")] or [0]),
            "user_constraint": 1
            + max(
                [int(u["uid"]) for u in sys_.get("user_constraint_array", [])] or [0]
            ),
        }

    # -- options ----------------------------------------------------------
    def _check_options(self) -> None:
        mo = self.mo
        if mo.get("network_model") != "lindistflow":
            raise ValueError(
                "leaf elimination needs model_options.network_model = lindistflow"
            )
        if mo.get("use_single_bus", False):
            raise ValueError("leaf elimination: use_single_bus is set")
        if mo.get("ldf_radiality", False):
            raise ValueError("leaf elimination: ldf_radiality rows are not supported")
        if int(mo.get("ldf_q_loss_segments", 0)) > 0:
            raise ValueError(
                "leaf elimination: ldf_q_loss_segments > 0 is not supported"
            )
        if mo.get("line_impedance_units", "ohm") == "pu":
            raise ValueError(
                "leaf elimination: per-unit line impedances are not supported"
            )
        sys_ = self.case.system
        if sys_.get("user_constraint_file") or sys_.get("user_constraint_files"):
            raise ValueError(
                "leaf elimination: user_constraint_file(s) are not supported"
            )

    def _ldf_zone(self, bus: dict[str, Any]) -> bool:
        vmax = self.mo.get("ldf_voltage_max")
        if vmax is None:
            return True
        model = bus.get("network_model")
        if model is not None:
            return str(model) == "lindistflow"
        return float(bus.get("voltage", 0.0)) <= float(vmax)

    # -- buses ------------------------------------------------------------
    def _build_buses(self) -> None:
        mu_lo = float(self.mo.get("ldf_vmin_margin", 0.0))
        mu_hi = float(self.mo.get("ldf_vmax_margin", 0.0))
        protected = self.cfg.protected_buses
        for raw in self.case.array("bus_array"):
            uid = int(raw["uid"])
            name = str(raw.get("name", f"bus_{uid}"))
            ldf = self._ldf_zone(raw)
            ref = raw.get("reference_voltage")
            if ref is None and raw.get("reference_theta") is not None:
                ref = 1.0
            wmin = (float(raw["vmin_pu"]) + mu_lo) ** 2 if "vmin_pu" in raw else 0.0
            wmax = (
                (float(raw["vmax_pu"]) - mu_hi) ** 2 if "vmax_pu" in raw else math.inf
            )
            if not ldf:
                v = float(raw.get("reference_voltage", 1.0))
                w_lo = w_hi = v * v
            elif ref is not None:
                w_lo = w_hi = float(ref) ** 2
            else:
                w_lo, w_hi = wmin, wmax
            reason: str | None = None
            extra = sorted(
                set(raw) - _BUS_KEYS - {"reference_theta", "reference_voltage"}
            )
            if ref is not None:
                reason = "reference bus"
            elif not ldf:
                reason = "DC zone"
            elif str(uid) in protected or name in protected:
                reason = "protected"
            elif str(raw.get("type", "")) in ROLE_TYPES:
                reason = f"role {raw['type']}"
            elif float(raw.get("voltage", 0.0)) >= self.cfg.hv_kv:
                reason = "HV bus"
            elif extra:
                reason = f"bus field {extra[0]}"
            elif str(uid) in self.uc_buses or name in self.uc_buses:
                reason = "user constraint"
            self.buses[uid] = _Bus(uid, name, ldf, w_lo, w_hi, wmin, wmax, reason)

    def bus_uid(self, ref: Any) -> int | None:
        if isinstance(ref, bool) or ref is None:
            return None
        if isinstance(ref, int):
            return ref if ref in self.buses else None
        return self.case.bus_uid_by_name.get(str(ref))

    # -- lines ------------------------------------------------------------
    def _build_lines(self) -> None:
        bus_kv = {
            int(bb["uid"]): bb.get("voltage") for bb in self.case.array("bus_array")
        }
        for raw in self.case.array("line_array"):
            uid = int(raw["uid"])
            a = self.bus_uid(raw.get("bus_a"))
            b = self.bus_uid(raw.get("bus_b"))
            if a is None or b is None:
                raise ValueError(f"line {uid}: unknown bus")
            name = str(raw.get("name", f"line_{uid}"))
            reason: str | None = None
            extra = sorted(set(raw) - _LINE_KEYS)
            r = raw.get("resistance", 0.0)
            x = raw.get("reactance", 0.0)
            vkv = raw.get("voltage", bus_kv.get(b))
            if extra:
                reason = f"line field {extra[0]}"
            elif not all(isinstance(v, (int, float)) for v in (r, x)):
                reason = "impedance schedule"
            elif str(uid) in self.uc_lines or name in self.uc_lines:
                reason = "user constraint"
            v2 = float(vkv) ** 2 if isinstance(vkv, (int, float)) and vkv > 0 else 1.0
            kr = 2.0 * float(r) / v2 if isinstance(r, (int, float)) else 0.0
            kx = 2.0 * float(x) / v2 if isinstance(x, (int, float)) else 0.0
            self.lines[uid] = _Line(uid, name, a, b, raw, kr, kx, reason)
            if a != b:
                self.buses[a].lines.add(uid)
                self.buses[b].lines.add(uid)
        for bus in self.buses.values():
            if bus.reason is None and any(
                not self.buses[self.other(ln, bus.uid)].ldf for ln in bus.lines
            ):
                bus.reason = "boundary (adjacent to the DC zone)"

    def other(self, line_uid: int, bus_uid: int) -> int:
        ln = self.lines[line_uid]
        return ln.b if ln.a == bus_uid else ln.a

    # -- elements ---------------------------------------------------------
    def _build_elements(self) -> None:
        sys_ = self.case.system
        gen_refs: dict[str, list[dict[str, Any]]] = {}
        dem_refs: set[str] = set()
        for arr_name, arr in sys_.items():
            if not isinstance(arr, list) or not arr_name.endswith("_array"):
                continue
            for elem in arr:
                if not isinstance(elem, dict):
                    continue
                if arr_name in (
                    "generator_array",
                    "demand_array",
                    "line_array",
                    "bus_array",
                ):
                    continue
                if "generator" in elem:
                    gen_refs.setdefault(str(elem["generator"]), []).append(
                        {"array": arr_name, **elem}
                    )
                if "demand" in elem:
                    dem_refs.add(str(elem["demand"]))
                for key, val in elem.items():
                    if key == "bus" or key.startswith("bus_") or key.endswith("_bus"):
                        uid = self.bus_uid(val)
                        if uid is not None and self.buses[uid].reason is None:
                            self.buses[uid].reason = f"hosts {arr_name}"
        for raw in self.case.array("generator_array"):
            self._add_generator(raw, gen_refs)
        for raw in self.case.array("demand_array"):
            self._add_demand(raw, dem_refs)

    def _bus_of(self, raw: dict[str, Any]) -> _Bus:
        uid = self.bus_uid(raw.get("bus"))
        if uid is None:
            raise ValueError(
                f"element {raw.get('name')}: unknown bus {raw.get('bus')!r}"
            )
        return self.buses[uid]

    def _mark(self, bus: _Bus, reason: str) -> None:
        if bus.reason is None:
            bus.reason = reason

    def _add_generator(
        self, raw: dict[str, Any], refs: dict[str, list[dict[str, Any]]]
    ) -> None:
        bus = self._bus_of(raw)
        uid = int(raw["uid"])
        q_mode = "none"
        ratio = 0.0
        if "qmin" in raw or "qmax" in raw:
            q_mode = "qgen"
        elif raw.get("power_factor") is not None:
            ratio = reactive_ratio(float(raw["power_factor"]))
            q_mode = "ratio" if ratio != 0.0 else "none"
        bus.elements.append(_Element("generator", uid, raw, q_mode, ratio))
        extra = sorted(set(raw) - _GEN_KEYS)
        if extra:
            self._mark(bus, f"generator field {extra[0]}")
            return
        profiles = refs.get(str(uid), []) + refs.get(str(raw.get("name")), [])
        if any(p["array"] != "generator_profile_array" for p in profiles):
            self._mark(bus, "generator referenced by another element")
            return
        if len(profiles) > 1 or any(
            set(p) - _PROFILE_KEYS - {"array"} for p in profiles
        ):
            self._mark(bus, "generator profile fields")
            return
        try:
            bl = self.blocks
            pmax = bl.tb(raw.get("pmax"), math.inf)
            pmin = bl.tb(raw.get("pmin"), 0.0)
            cap = bl.t(raw.get("capacity"), math.inf)
            hi = np.minimum(pmax, cap)
            expected: np.ndarray | None = None
            if profiles:
                if "capacity" not in raw:
                    raise _Skip("profile without capacity")
                prof = bl.stb(profiles[0]["profile"])
                avail = np.minimum(pmax[None, :], cap[None, :] * prof)
                hi = np.minimum(hi, avail.max(axis=0))
                expected = bl.prob @ avail
            lo = np.minimum(pmin, 0.0)
            self.atoms[("generator", uid, "generation")] = (lo, hi, expected)
            if q_mode == "qgen":
                qlo = np.full(bl.n, float(raw.get("qmin", -math.inf)))
                qhi = np.full(bl.n, float(raw.get("qmax", math.inf)))
                self.atoms[("generator", uid, "qgen")] = (qlo, qhi, None)
        except _Skip as exc:
            self._mark(bus, f"generator {exc}")

    def _add_demand(self, raw: dict[str, Any], refs: set[str]) -> None:
        bus = self._bus_of(raw)
        uid = int(raw["uid"])
        ratio = reactive_ratio(float(raw.get("power_factor", 1.0)))
        bus.elements.append(
            _Element("demand", uid, raw, "ratio" if ratio != 0.0 else "none", ratio)
        )
        extra = sorted(set(raw) - _DEM_KEYS)
        if extra:
            self._mark(bus, f"demand field {extra[0]}")
            return
        if str(uid) in refs or str(raw.get("name")) in refs:
            self._mark(bus, "demand referenced by another element")
            return
        try:
            lmax = np.maximum(self.blocks.tb(raw.get("lmax"), 0.0), 0.0)
        except _Skip as exc:
            self._mark(bus, f"demand {exc}")
            return
        self.atoms[("demand", uid, "load")] = (np.zeros(self.blocks.n), lmax, lmax)

    # -- loss model -------------------------------------------------------
    def loss_model(self, line: _Line) -> LossModel | str:
        if line.uid in self.loss_models:
            return self.loss_models[line.uid]
        raw = line.raw
        try:
            ab = self.blocks.tb(raw.get("tmax_ab"), math.inf)
            ba = self.blocks.tb(raw.get("tmax_ba"), math.inf)
            fmax = float(np.max(np.maximum(ab, ba))) if self.blocks.n else math.inf
            model: LossModel | str = line_loss_model(raw, self.mo, fmax)
        except (UnsupportedLossModel, _Skip) as exc:
            model = str(exc)
        self.loss_models[line.uid] = model
        return model


# ---------------------------------------------------------------------------
# The pass
# ---------------------------------------------------------------------------


def _forms(elements: list[_Element]) -> tuple[dict[Atom, float], dict[Atom, float]]:
    """Net withdrawal ``P`` and ``Q`` of @p elements as linear forms."""
    p: dict[Atom, float] = {}
    q: dict[Atom, float] = {}

    def add(d: dict[Atom, float], atom: Atom, c: float) -> None:
        if c != 0.0:
            d[atom] = d.get(atom, 0.0) + c

    for el in elements:
        if el.kind == "demand":
            atom: Atom = ("demand", el.uid, "load")
            add(p, atom, 1.0)
            add(q, atom, el.q_ratio)
        else:
            atom = ("generator", el.uid, "generation")
            add(p, atom, -1.0)
            if el.q_mode == "qgen":
                add(q, ("generator", el.uid, "qgen"), -1.0)
            else:
                add(q, atom, -el.q_ratio)
    return p, q


def _combine(*terms: tuple[float, dict[Atom, float]]) -> dict[Atom, float]:
    out: dict[Atom, float] = {}
    for scale, form in terms:
        for atom, c in form.items():
            out[atom] = out.get(atom, 0.0) + scale * c
    return {a: c for a, c in out.items() if c != 0.0}


class _Pass:
    def __init__(self, net: _Network) -> None:
        self.net = net
        self.cfg = net.cfg
        self.leaves: list[LeafRecord] = []
        self.skipped: dict[int, str] = {}
        self.ucs: list[dict[str, Any]] = []
        self.loss_demands: list[dict[str, Any]] = []
        self.n_rounds = 0

    def upper(self, row: LinRow) -> np.ndarray:
        """Interval upper bound of the row's left-hand side per block."""
        net = self.net
        total = np.zeros(net.blocks.n)
        if row.anchor is not None and row.w_coef != 0.0:
            anchor = net.buses[row.anchor]
            w = anchor.w_hi if row.w_coef > 0 else anchor.w_lo
            total = total + row.w_coef * w
        for atom, c in row.atoms.items():
            lo, hi, _ = net.atoms[atom]
            with np.errstate(invalid="ignore"):
                total = total + np.where(c > 0, c * hi, c * lo)
        return total

    def certify(self, row: LinRow) -> bool:
        """True when the row can never bind (provably slack)."""
        up = self.upper(row)
        tol = _CERT_RTOL * np.maximum(1.0, np.abs(row.rhs))
        return bool(np.all(np.isfinite(up)) and np.all(up <= row.rhs + tol))

    def run(self) -> None:
        net = self.net
        frontier = sorted(
            u for u, b in net.buses.items() if b.reason is None and len(b.lines) == 1
        )
        rnd = 0
        while frontier and (self.cfg.max_rounds is None or rnd < self.cfg.max_rounds):
            rnd += 1
            nxt: list[int] = []
            for uid in frontier:
                bus = net.buses[uid]
                if len(bus.lines) != 1 or bus.reason is not None:
                    continue
                try:
                    junction = self.eliminate(bus, rnd)
                except _Skip as exc:
                    self.skipped[uid] = str(exc)
                    continue
                self.skipped.pop(uid, None)
                j = net.buses[junction]
                if j.reason is None and len(j.lines) == 1:
                    nxt.append(junction)
            frontier = sorted(set(nxt))
            self.n_rounds = rnd

    def eliminate(self, leaf: _Bus, rnd: int) -> int:
        net = self.net
        (line_uid,) = leaf.lines
        line = net.lines[line_uid]
        if line.reason is not None:
            raise _Skip(line.reason)
        j = net.buses[net.other(line_uid, leaf.uid)]
        if not j.ldf:
            raise _Skip("junction in the DC zone")
        if any(
            atom not in net.atoms for el in leaf.elements for atom in self._atoms_of(el)
        ):
            raise _Skip("element without bounds")
        loss_entry, loss_series = self._loss(line, leaf)
        p, q = _forms(leaf.elements)
        drop = _combine((line.kr, p), (line.kx, q))
        rows: list[LinRow] = []
        # descendants' rows anchored at the leaf: w_l = w_j - drop
        for row in leaf.rows:
            atoms = _combine((1.0, row.atoms), (-row.w_coef, drop))
            rows.append(
                LinRow(
                    row.kind, row.owner, j.uid, row.w_coef, atoms, row.rhs, row.record
                )
            )
        n = net.blocks.n
        neg_drop = _combine((-1.0, drop))
        # vmin: w_j - drop >= wmin  <=>  -w_j + drop <= -wmin
        rows.append(
            LinRow("vmin", leaf.uid, j.uid, -1.0, dict(drop), np.full(n, -leaf.wmin))
        )
        if math.isfinite(leaf.wmax):
            rows.append(
                LinRow("vmax", leaf.uid, j.uid, 1.0, neg_drop, np.full(n, leaf.wmax))
            )
        rows.extend(self._rating_rows(line, leaf, p, q))
        kept: list[LinRow] = []
        records: list[dict[str, Any]] = []
        drops: list[LinRow] = []
        for row in rows:
            if self.certify(row):
                drops.append(row)
                continue
            if row.n_terms() > self.cfg.max_row_terms:
                raise _Skip("kept row exceeds max_row_terms")
            if not np.all(row.rhs == row.rhs[0]):
                raise _Skip("per-block limit on a binding row")
            kept.append(row)
        for row in drops:
            if row.record is None:
                records.append(
                    {"kind": row.kind, "status": "dropped", "reason": "slack by bounds"}
                )
            else:
                row.record.update(
                    status="dropped",
                    reason=f"slack by bounds once anchored at bus {j.uid}",
                )
        for row in kept:
            if row.record is None:
                row.record = {"kind": row.kind, "status": "kept", "reason": "can bind"}
                records.append(row.record)
            row.record["anchor"] = row.anchor
        # commit
        self._commit(leaf, line, j, kept, loss_series, rnd, loss_entry, records)
        return j.uid

    @staticmethod
    def _atoms_of(el: _Element) -> set[Atom]:
        if el.kind == "demand":
            return {("demand", el.uid, "load")}
        atoms: set[Atom] = {("generator", el.uid, "generation")}
        if el.q_mode == "qgen":
            atoms.add(("generator", el.uid, "qgen"))
        return atoms

    def _rating_rows(
        self, line: _Line, leaf: _Bus, p: dict[Atom, float], q: dict[Atom, float]
    ) -> list[LinRow]:
        net = self.net
        bl = net.blocks
        try:
            tab = bl.tb(line.raw.get("tmax_ab"), math.inf)
            tba = bl.tb(line.raw.get("tmax_ba"), math.inf)
        except _Skip as exc:
            raise _Skip(f"line {exc}") from exc
        sgn = 1.0 if leaf.uid == line.b else -1.0  # P_ab = sgn * P_leaf
        rows: list[LinRow] = []
        if np.all(np.isfinite(tab)):
            rows.append(LinRow("flow_ab", leaf.uid, None, 0.0, _combine((sgn, p)), tab))
        if np.all(np.isfinite(tba)):
            rows.append(
                LinRow("flow_ba", leaf.uid, None, 0.0, _combine((-sgn, p)), tba)
            )
        nsides = int(net.mo.get("mva_polygon_sides", 8))
        if nsides < 3:
            return rows
        rating = np.where(
            np.isfinite(tba), np.maximum(tab, tba), np.where(tab > 0, tab, tba)
        )
        if not np.all(np.isfinite(rating)):
            return rows
        inscribe = (
            math.cos(math.pi / nsides)
            if net.mo.get("mva_polygon_inscribed", False)
            else 1.0
        )
        for k in range(nsides):
            th = 2.0 * math.pi * k / nsides
            c = math.cos(th) if abs(math.cos(th)) > 1e-12 else 0.0
            s = math.sin(th) if abs(math.sin(th)) > 1e-12 else 0.0
            atoms = _combine((sgn * c, p), (sgn * s, q))
            rows.append(
                LinRow(f"mva_{k}", leaf.uid, None, 0.0, atoms, inscribe * rating)
            )
        return rows

    def _loss(
        self, line: _Line, leaf: _Bus
    ) -> tuple[dict[str, Any], np.ndarray | None]:
        model = self.net.loss_model(line)
        policy = self.cfg.loss_policy
        if isinstance(model, str):
            if policy != "drop":
                raise _Skip(f"loss model: {model}")
            return {"model": None, "unsupported": model, "booked": None}, None
        entry: dict[str, Any] = {"model": model.as_dict(), "booked": None}
        if model.kind == "none":
            return entry, None
        if policy == "keep_lossy":
            raise _Skip("lossy branch")
        if policy == "drop":
            return entry, None
        p, _ = _forms(leaf.elements)
        expected = np.zeros(self.net.blocks.n)
        for atom, c in p.items():
            exp = self.net.atoms[atom][2]
            if exp is None:
                raise _Skip("no expected flow (dispatchable generator)")
            expected = expected + c * exp
        series = np.array([model.branch_loss(f) for f in expected])
        entry["expected_flow"] = expected.tolist()
        return entry, series

    def _commit(
        self,
        leaf: _Bus,
        line: _Line,
        j: _Bus,
        kept: list[LinRow],
        loss_series: np.ndarray | None,
        rnd: int,
        loss_entry: dict[str, Any],
        records: list[dict[str, Any]],
    ) -> None:
        net = self.net
        moved = [
            {
                "kind": el.kind,
                "uid": el.uid,
                "q_mode": el.q_mode,
                "q_ratio": el.q_ratio,
                "is_loss": el.is_loss,
            }
            for el in leaf.elements
        ]
        if loss_series is not None:
            uid = net.next_uid["demand"]
            net.next_uid["demand"] += 1
            raw = {
                "uid": uid,
                "name": f"leafloss:{line.name}",
                "bus": j.uid,
                "lmax": net.blocks.to_tb(loss_series),
                "forced": True,
                "description": f"booked loss of eliminated branch {line.name}",
            }
            self.loss_demands.append(raw)
            net.atoms[("demand", uid, "load")] = (loss_series, loss_series, loss_series)
            j.elements.append(_Element("demand", uid, raw, "none", 0.0, is_loss=True))
            loss_entry["booked"] = loss_series.tolist()
            loss_entry["demand_uid"] = uid
        rec = LeafRecord(
            order=len(self.leaves),
            round=rnd,
            bus_uid=leaf.uid,
            bus_name=leaf.name,
            junction_uid=j.uid,
            line_uid=line.uid,
            line_name=line.name,
            leaf_is_a=line.a == leaf.uid,
            kr=line.kr,
            kx=line.kx,
            moved=moved,
            children=list(leaf.children),
            loss=loss_entry,
            rows=records,
        )
        # rows: drop the leaf's anchored rows (rewritten), keep the new ones
        own_kept = [r for r in kept if r.anchor == j.uid]
        free = [r for r in kept if r.anchor is None]
        j.rows.extend(own_kept)
        for row in free:
            self._emit_uc(row)
        j.elements.extend(leaf.elements)
        j.children.append(line.uid)
        leaf.elements = []
        leaf.rows = []
        j.lines.discard(line.uid)
        leaf.lines.clear()
        self.leaves.append(rec)

    def _emit_uc(self, row: LinRow) -> None:
        net = self.net
        uid = net.next_uid["user_constraint"]
        net.next_uid["user_constraint"] += 1
        owner = net.buses[row.owner].name
        if row.record is not None:
            row.record["uc_uid"] = uid
        self.ucs.append(
            {
                "uid": uid,
                "name": f"leaf:{owner}:{row.kind}",
                "expression": row_expression(row),
                "description": f"leaf elimination: {row.kind} row of bus {owner}",
            }
        )

    def finish(self) -> None:
        """Emit the rows still anchored at surviving buses."""
        gone = {leaf.bus_uid for leaf in self.leaves}
        for bus in self.net.buses.values():
            if bus.uid not in gone:
                for row in bus.rows:
                    self._emit_uc(row)
                bus.rows = []


def _fmt(x: float) -> str:
    return repr(float(x))


def row_expression(row: LinRow) -> str:
    """PAMPL text of @p row (``... <= rhs``)."""
    parts: list[tuple[float, str]] = []
    if row.anchor is not None and row.w_coef != 0.0:
        parts.append((row.w_coef, f"bus({row.anchor}).vsq"))
    for (cls, uid, attr), c in sorted(row.atoms.items()):
        parts.append((c, f"{cls}({uid}).{attr}"))
    text = ""
    for i, (c, ref) in enumerate(parts):
        mag = abs(c)
        term = ref if mag == 1.0 else f"{_fmt(mag)} * {ref}"
        if i == 0:
            text = term if c > 0 else f"-{term}"
        else:
            text += f" + {term}" if c > 0 else f" - {term}"
    return f"{text} <= {_fmt(row.rhs[0])}"


# ---------------------------------------------------------------------------
# Public API
# ---------------------------------------------------------------------------


def eliminate_leaves(
    case: Case, cfg: LeafConfig, *, dry_run: bool = False
) -> LeafResult:
    """Run the ``leaf_elimination`` pass on @p case.

    Returns the reduced case (a deep copy; the input is not modified)
    and the per-leaf mapping.  With @p dry_run the returned case is the
    input itself, unchanged (only the counts and the mapping are built).
    """
    net = _Network(case, cfg)
    untouchable = {u: b.reason for u, b in net.buses.items() if b.reason is not None}
    algo = _Pass(net)
    algo.run()
    algo.finish()
    result = LeafResult(
        case=case,
        leaves=algo.leaves,
        untouchable={u: r for u, r in untouchable.items() if r is not None},
        skipped=algo.skipped,
        n_rounds=algo.n_rounds,
        user_constraints=algo.ucs,
        loss_demands=algo.loss_demands,
        block_duration={
            int(b["uid"]): float(b.get("duration", 1.0))
            for b in case.simulation.get("block_array", [])
            if "uid" in b
        },
    )
    if not dry_run:
        result.case = _apply(case, net, algo)
    logger.info("leaf elimination: %s", result.summary())
    return result


def _apply(case: Case, net: _Network, algo: _Pass) -> Case:
    out = case.deepcopy()
    sys_ = out.system
    gone_buses = {leaf.bus_uid for leaf in algo.leaves}
    gone_lines = {leaf.line_uid for leaf in algo.leaves}
    host: dict[tuple[str, int], int] = {}
    for bus in net.buses.values():
        for el in bus.elements:
            host[el.kind, el.uid] = bus.uid
    sys_["bus_array"] = [
        b for b in sys_["bus_array"] if int(b["uid"]) not in gone_buses
    ]
    sys_["line_array"] = [
        ln for ln in sys_["line_array"] if int(ln["uid"]) not in gone_lines
    ]
    for arr, kind in (("generator_array", "generator"), ("demand_array", "demand")):
        for elem in sys_.get(arr, []):
            new = host.get((kind, int(elem["uid"])))
            if new is None or net.bus_uid(elem["bus"]) == new:
                continue
            elem["bus"] = new if isinstance(elem["bus"], int) else net.buses[new].name
    for raw in algo.loss_demands:
        dem = copy.deepcopy(raw)
        new = host.get(("demand", int(dem["uid"])), dem["bus"])
        dem["bus"] = net.buses[new].name
        sys_.setdefault("demand_array", []).append(dem)
    if algo.ucs:
        sys_.setdefault("user_constraint_array", []).extend(algo.ucs)
    out.bus_name_by_uid = {
        u: n for u, n in out.bus_name_by_uid.items() if u not in gone_buses
    }
    out.bus_uid_by_name = {
        n: u for n, u in out.bus_uid_by_name.items() if u not in gone_buses
    }
    return out
