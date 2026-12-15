# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Hydro-network transformations (``gtopt-net hydro-reduce``).

Every transformation is opt-in and either EXACT (same optimum, the
removed columns are recovered from the reduced solution by
``hydro-recover``) or reported as a model change.

``pass_through`` (exact)
    A junction without storage, inflow, drain, flow right or user
    constraint that has one inlet and one outlet, both plain waterways
    (lossless, no travel time, ``fmin = 0``), is a pass-through: its
    balance row says ``q_in = q_out``.  The two waterways become one
    (``fcost`` summed, ``fmax`` = the smaller one); the junction and the
    outlet waterway are removed.  The outlet's flow equals the merged
    flow.

``ror_series`` (exact)
    A junction ``J`` fed only by turbine ``T1`` (built-in waterway mode)
    whose water only drives turbine ``T2`` (``J -> K``): the balance row
    says ``q1 = q2``.  ``T1`` now discharges to ``K``; ``T2`` and ``J``
    are removed.  Mode ``coupled`` (default, exact on any network) keeps
    ``T2``'s generator ``G2`` and ties it to ``G1`` with one user
    constraint per block, ``G2.generation = r * G1.generation`` with
    ``r = pf2 eta2 / (pf1 eta1)``; the flow capacity of ``T1`` becomes
    the smaller of the two.  Mode ``merged`` (exact only when both
    generators sit on the same bus, or under ``use_single_bus``, and carry
    only ``pmax`` / ``pmin`` / ``gcost`` / ``capacity``) collapses the
    pair into ONE turbine with the cumulative production factor
    ``pf1 eta1 + pf2 eta2`` and one generator; the per-plant dispatch is
    ``g_i = (pf_i eta_i / pf_cum) g``.  Chains collapse iteratively.

    Not exact (left alone, listed by ``hydro-check ror_chains``): an
    intermediate spill or inflow at ``J``, a drain turbine, a scheduled
    or head-dependent production factor (``ReservoirProductionFactor``,
    ``main_reservoir``), travel time, or a user constraint naming ``J``,
    ``T2`` or its generator.

``fix_direction`` (model change, reported)
    ``fmin`` of a physically one-way waterway clipped at 0 (inline
    values only; a file-backed ``fmin`` is reported and left alone).
    Exact only if the reverse flow was not used.

``cut_arcs`` (model change, reported)
    remove the named waterways (``--cut-arc``), e.g. to break a cycle.
"""

from __future__ import annotations

import copy
import json
import logging
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Iterable

from gtopt_shared.hydro_graph import Arc, HydroGraph, build_hydro_graph

logger = logging.getLogger(__name__)

ROR_MODES = ("coupled", "merged")
#: Generator fields the ``merged`` mode can combine exactly.
_MERGEABLE_GEN_KEYS = frozenset(
    {"uid", "name", "bus", "pmax", "pmin", "gcost", "capacity", "type", "description"}
)
_TRAVEL_KEYS = ("travel_time", "travel_mode", "travel_buffers", "initial_transit_flow")
MAPPING_VERSION = 1


@dataclass
class SeriesCandidate:
    """A run-of-river series ``head -> junction -> tail``."""

    junction: str
    head: str
    tail: str
    exact: bool
    reason: str = ""


@dataclass
class HydroReduceConfig:
    """Which transformations run."""

    pass_through: bool = False
    ror_series: bool = False
    ror_mode: str = "coupled"
    fix_direction: bool = False
    cut_arcs: tuple[str, ...] = ()
    protect: frozenset[str] = frozenset()
    max_rounds: int = 1000


@dataclass
class HydroReduceResult:
    """The reduced case and the record of every transformation."""

    planning: dict[str, Any]
    actions: list[dict[str, Any]] = field(default_factory=list)
    model_changes: list[dict[str, Any]] = field(default_factory=list)
    skipped: list[dict[str, Any]] = field(default_factory=list)

    def summary(self) -> dict[str, Any]:
        kinds: dict[str, int] = {}
        for act in self.actions:
            kinds[act["kind"]] = kinds.get(act["kind"], 0) + 1
        return {
            "exact_actions": kinds,
            "model_changes": len(self.model_changes),
            "skipped": len(self.skipped),
        }

    def mapping(self) -> dict[str, Any]:
        return {
            "version": MAPPING_VERSION,
            "actions": self.actions,
            "model_changes": self.model_changes,
        }


# ---------------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------------


def _num(value: Any) -> float | None:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return float(value)


def _ref_set(elem: dict[str, Any]) -> set[str]:
    return {str(elem.get("name")), str(elem.get("uid"))}


def _uc_names(graph: HydroGraph, cls: str) -> set[str]:
    return graph.uc_refs.get(cls, set())


def _uc_blocked(graph: HydroGraph, cls: str, elem: dict[str, Any]) -> bool:
    if "*" in graph.uc_refs:
        return True
    return bool(_ref_set(elem) & _uc_names(graph, cls))


def _turbine_rate(tur: dict[str, Any]) -> float | None:
    """``pf * efficiency`` when both are scalars (None otherwise)."""
    pf = _num(tur.get("production_factor"))
    eff = _num(tur.get("efficiency")) if tur.get("efficiency") is not None else 1.0
    if pf is None or eff is None or pf <= 0.0 or eff <= 0.0:
        return None
    return pf * eff


def _rpf_turbines(system: dict[str, Any]) -> set[str]:
    out: set[str] = set()
    for rpf in system.get("reservoir_production_factor_array", []) or []:
        out.add(str(rpf.get("turbine")))
    for rsv in system.get("reservoir_array", []) or []:
        for rpf in rsv.get("production_factor", []) or []:
            out.add(str(rpf.get("turbine")))
    return out


def _junction_blockers(
    graph: HydroGraph,
    junction: str,
    protect: frozenset[str],
    *,
    allow_drain: bool = False,
) -> str:
    """Why @p junction cannot be removed ("" when it can)."""
    info = graph.junctions[junction]
    if junction in protect or str(info.uid) in protect:
        return "protected"
    if info.reservoir is not None:
        return "storage"
    if info.inflows:
        return "inflow"
    drain = info.element.get("drain") and _num(info.element.get("drain_capacity")) != 0
    if drain and not allow_drain:
        return "drain"
    if _uc_blocked(graph, "junction", info.element):
        return "user constraint"
    kinds = {a.kind for a in info.in_arcs + info.out_arcs}
    if kinds - {"waterway", "turbine"} - ({"drain"} if allow_drain else set()):
        return "flow right / flow / spill route"
    if any(a.closed for a in info.in_arcs + info.out_arcs):
        return "closed arc"
    return ""


def _plain_waterway(graph: HydroGraph, name: str) -> str:
    arc = graph.by_name.get(name)
    if arc is None or arc.kind != "waterway":
        return "not a waterway"
    ww = arc.element
    if any(ww.get(k) for k in _TRAVEL_KEYS):
        return "travel time"
    if arc.generates or arc.forced:
        return "turbine / seepage on it"
    if (arc.fmin_max or 0.0) != 0.0 or (arc.fmin_min or 0.0) != 0.0:
        return "fmin"
    if arc.lossfactor != 0.0:
        return "lossfactor"
    for key in ("fcost", "fmax", "capacity", "fmin"):
        value = ww.get(key)
        if value is not None and _num(value) is None:
            return f"scheduled {key}"
    if ww.get("fmin_fcost") is not None:
        return "fmin_fcost"
    if _uc_blocked(graph, "waterway", ww):
        return "user constraint"
    if any(str(t.get("waterway")) in _ref_set(ww) for t in graph.turbines.values()):
        return "turbine on it"
    return ""


def _min_num(*values: Any) -> float | None:
    vals = [v for v in (_num(x) for x in values) if v is not None]
    return min(vals) if vals else None


def _gone_cost_bound(gone: Arc) -> tuple[float, float | None]:
    """Unit cost and upper bound the removed column imposed."""
    elem = gone.element
    if gone.kind == "drain":
        return _num(elem.get("drain_cost")) or 0.0, _num(elem.get("drain_capacity"))
    return (
        _num(elem.get("fcost")) or 0.0,
        _min_num(elem.get("fmax"), elem.get("capacity")),
    )


def _drain_blocker(keep: Arc, drain: Arc) -> str:
    """Why ``keep`` cannot become an outflow carrying the drain's terms."""
    for key in ("drain_cost", "drain_capacity"):
        value = drain.element.get(key)
        if value is not None and _num(value) is None:
            return f"scheduled {key}"
    return _keeper_blocker(keep, drain)


def _keeper_blocker(keep: Arc, gone: Arc) -> str:
    """Why ``keep`` cannot absorb the removed column ``gone``."""
    elem = keep.element
    if any(elem.get(k) for k in _TRAVEL_KEYS):
        return "travel time"
    if keep.lossfactor != 0.0:
        return "lossfactor"
    gone_cost, g_bound = _gone_cost_bound(gone)
    if keep.kind == "turbine" and gone_cost:
        return "cost on a turbine"
    if gone_cost and elem.get("fcost") is not None and _num(elem.get("fcost")) is None:
        return "scheduled fcost"
    keys = ("capacity",) if keep.kind == "turbine" else ("fmax", "capacity")
    if g_bound is not None and any(
        elem.get(k) is not None and _num(elem.get(k)) is None for k in keys
    ):
        return "scheduled bound"
    return ""


def _plain_turbine(graph: HydroGraph, name: str, rpf: set[str]) -> str:
    tur = graph.turbines.get(name)
    if tur is None or tur.get("junction_a") is None:
        return "not a built-in turbine"
    if tur.get("drain"):
        return "drain turbine"
    if _turbine_rate(tur) is None:
        return "scheduled production factor"
    if _ref_set(tur) & rpf or tur.get("main_reservoir") is not None:
        return "head-dependent production factor"
    if any(tur.get(k) for k in _TRAVEL_KEYS):
        return "travel time"
    cap = tur.get("capacity")
    if cap is not None and _num(cap) is None:
        return "scheduled capacity"
    if _uc_blocked(graph, "turbine", tur):
        return "user constraint"
    if tur.get("regulation_volume") is not None:
        return "regulation pond"
    return ""


def series_candidates(graph: HydroGraph) -> list[SeriesCandidate]:
    """Every junction without storage fed by a turbine whose water goes
    on to a turbine."""
    out: list[SeriesCandidate] = []
    for name in graph.junctions:
        ins = graph.in_arcs(name)
        outs = graph.out_arcs(name)
        heads = [a for a in ins if a.kind == "turbine"]
        tails = [a for a in outs if a.kind == "turbine"]
        if not heads or not tails or graph.junctions[name].reservoir is not None:
            continue  # a storage junction is not a run-of-river link
        reasons: list[str] = []
        if len(ins) > 1:
            reasons.append(f"{len(ins)} inlets")
        if len(outs) > 1:
            reasons.append("intermediate spill / outlet")
        info = graph.junctions[name]
        if info.inflows:
            reasons.append("intermediate inflow")
        if info.element.get("drain"):
            reasons.append("drain")
        out.append(
            SeriesCandidate(
                junction=name,
                head=heads[0].name,
                tail=tails[0].name,
                exact=not reasons,
                reason=", ".join(reasons),
            )
        )
    return out


# ---------------------------------------------------------------------------
# the passes
# ---------------------------------------------------------------------------


class _Reducer:
    def __init__(self, planning: dict[str, Any], cfg: HydroReduceConfig) -> None:
        self.planning = planning
        self.cfg = cfg
        self.system = planning.setdefault("system", {})
        self.result = HydroReduceResult(planning=planning)
        self.rpf = _rpf_turbines(self.system)
        self.single_bus = bool(
            (planning.get("options", {}) or {})
            .get("model_options", {})
            .get("use_single_bus", False)
        )
        self._next_uc = 1 + max(
            [int(u.get("uid", 0)) for u in self.system.get("user_constraint_array", [])]
            or [0]
        )
        self._next_tur = 1 + max(
            [int(t.get("uid", 0)) for t in self.system.get("turbine_array", [])] or [0]
        )
        self._next_gen = 1 + max(
            [int(g.get("uid", 0)) for g in self.system.get("generator_array", [])]
            or [0]
        )

    # -- element helpers ---------------------------------------------------

    def graph(self) -> HydroGraph:
        return build_hydro_graph(self.planning, None, read_schedules=False)

    def _remove(self, array: str, elem: dict[str, Any]) -> None:
        arr = self.system.get(array, [])
        self.system[array] = [e for e in arr if e is not elem]

    @staticmethod
    def _set_ref(elem: dict[str, Any], key: str, junction: str | None) -> None:
        if junction is None:
            elem.pop(key, None)
        else:
            elem[key] = junction

    # -- cut arcs ------------------------------------------------------------

    def cut_arcs(self) -> None:
        names = set(self.cfg.cut_arcs)
        if not names:
            return
        kept = []
        for ww in self.system.get("waterway_array", []):
            if _ref_set(ww) & names:
                self.result.model_changes.append(
                    {
                        "kind": "cut_arc",
                        "waterway": ww.get("name"),
                        "junction_a": ww.get("junction_a"),
                        "junction_b": ww.get("junction_b"),
                        "note": "MODEL CHANGE: waterway removed (--cut-arc)",
                    }
                )
                names -= _ref_set(ww)
            else:
                kept.append(ww)
        self.system["waterway_array"] = kept
        if names:
            raise ValueError(f"--cut-arc: no such waterway(s) {sorted(names)}")

    # -- fix direction ---------------------------------------------------------

    def fix_direction(self) -> None:
        from gtopt_reduce_network._hydro_check import (  # pylint: disable=import-outside-toplevel
            is_one_way,
        )

        graph = self.graph()
        for arc in graph.arcs:
            if arc.kind != "waterway":
                continue
            fmin = arc.element.get("fmin")
            if not _has_negative(fmin) or not is_one_way(graph, arc):
                if isinstance(fmin, str) and is_one_way(graph, arc):
                    self.result.skipped.append(
                        {
                            "kind": "fix_direction",
                            "waterway": arc.name,
                            "reason": "file-backed fmin not inspected",
                        }
                    )
                continue
            arc.element["fmin"] = _clip_negative(fmin)
            self.result.model_changes.append(
                {
                    "kind": "fix_direction",
                    "waterway": arc.name,
                    "role": arc.role,
                    "old_fmin": fmin,
                    "note": (
                        "fmin clipped at 0 (one-way waterway); exact only if "
                        "the reverse flow was not used"
                    ),
                }
            )

    # -- pass-through ------------------------------------------------------------

    def pass_through_round(self) -> bool:
        graph = self.graph()
        for name, info in graph.junctions.items():
            if len(info.in_arcs) != 1 or len(info.out_arcs) != 1:
                continue
            x, y = info.in_arcs[0], info.out_arcs[0]
            if y.kind == "drain" and x.kind in ("waterway", "turbine"):
                if _junction_blockers(
                    graph, name, self.cfg.protect, allow_drain=True
                ) or _drain_blocker(x, y):
                    continue
                self._fold(name, info.element, x, y)
                return True
            if {x.kind, y.kind} - {"waterway", "turbine"}:
                continue
            if x.kind == y.kind == "turbine":
                continue
            if _junction_blockers(graph, name, self.cfg.protect):
                continue
            if y.kind == "waterway" and not _plain_waterway(graph, y.name):
                keep, gone = x, y
            elif x.kind == "waterway" and not _plain_waterway(graph, x.name):
                keep, gone = y, x
            else:
                continue
            if _keeper_blocker(keep, gone):
                continue
            self._fold(name, info.element, keep, gone)
            return True
        return False

    def _fold(
        self, junction: str, j_elem: dict[str, Any], keep: Arc, gone: Arc
    ) -> None:
        """Remove ``gone`` and @p junction; ``keep`` takes its far end."""
        elem = keep.element
        bound_key = "capacity" if keep.kind == "turbine" else "fmax"
        old = {
            k: copy.deepcopy(elem.get(k))
            for k in ("junction_a", "junction_b", "fcost", bound_key)
        }
        if gone.kind == "drain":
            elem.pop("junction_b", None)  # keep -> J -> drain: an outflow
        elif gone.src == junction:
            self._set_ref(elem, "junction_b", gone.element.get("junction_b"))
        else:
            elem["junction_a"] = gone.element.get("junction_a")
        cost, g_bound = _gone_cost_bound(gone)
        if cost:
            elem["fcost"] = (_num(elem.get("fcost")) or 0.0) + cost
        if g_bound is not None:
            own = (
                _num(elem.get("capacity"))
                if keep.kind == "turbine"
                else _min_num(elem.get("fmax"), elem.get("capacity"))
            )
            elem[bound_key] = g_bound if own is None else min(own, g_bound)
        if gone.kind == "waterway":
            self._remove("waterway_array", gone.element)
        self._remove("junction_array", j_elem)
        self.result.actions.append(
            {
                "kind": "pass_through",
                "junction": junction,
                "removed": {
                    "class": "Waterway" if gone.kind == "waterway" else "Junction",
                    "name": gone.name if gone.kind == "waterway" else junction,
                    "uid": gone.element.get("uid"),
                    "column": "flow" if gone.kind == "waterway" else "drain",
                },
                "kept": {
                    "class": "Turbine" if keep.kind == "turbine" else "Waterway",
                    "name": keep.name,
                    "uid": elem.get("uid"),
                },
                "old_kept": old,
            }
        )

    # -- run-of-river series ------------------------------------------------------

    def ror_round(self) -> bool:
        graph = self.graph()
        for cand in series_candidates(graph):
            if not cand.exact:
                continue
            why = _junction_blockers(graph, cand.junction, self.cfg.protect)
            why = why or _plain_turbine(graph, cand.head, self.rpf)
            why = why or _plain_turbine(graph, cand.tail, self.rpf)
            t_head = graph.turbines[cand.head]
            t_tail = graph.turbines[cand.tail]
            g_head = graph.generators.get(str(t_head.get("generator")))
            g_tail = graph.generators.get(str(t_tail.get("generator")))
            if g_head is None or g_tail is None:
                self._skip(cand, why or "generator by uid / missing")
                continue
            if (
                not why
                and g_tail is not None
                and _uc_blocked(graph, "generator", g_tail)
            ):
                why = "user constraint on the downstream generator"
            if not why and self.cfg.ror_mode == "merged":
                why = self._merge_blocker(g_head, g_tail, graph)
            if why:
                self._skip(cand, why)
                continue
            self._collapse(cand, graph, t_head, t_tail, g_head, g_tail)
            return True
        return False

    def _skip(self, cand: SeriesCandidate, why: str) -> None:
        rec = {"kind": "ror_series", "junction": cand.junction, "reason": why}
        if rec not in self.result.skipped:
            self.result.skipped.append(rec)

    def _merge_blocker(self, g_head: Any, g_tail: Any, graph: HydroGraph) -> str:
        for gen in (g_head, g_tail):
            extra = set(gen) - _MERGEABLE_GEN_KEYS
            if extra:
                return f"generator fields {sorted(extra)} (merged mode)"
            for key in ("pmax", "pmin", "gcost", "capacity"):
                if gen.get(key) is not None and _num(gen.get(key)) is None:
                    return f"scheduled generator {key} (merged mode)"
            if _uc_blocked(graph, "generator", gen):
                return "user constraint on a generator (merged mode)"
        if not self.single_bus and str(g_head.get("bus")) != str(g_tail.get("bus")):
            return "generators on different buses (merged mode)"
        return ""

    def _collapse(
        self,
        cand: SeriesCandidate,
        graph: HydroGraph,
        t_head: dict[str, Any],
        t_tail: dict[str, Any],
        g_head: dict[str, Any],
        g_tail: dict[str, Any],
    ) -> None:
        rate_h = _turbine_rate(t_head) or 1.0
        rate_t = _turbine_rate(t_tail) or 1.0
        old_head = copy.deepcopy(t_head)
        self._set_ref(t_head, "junction_b", t_tail.get("junction_b"))
        caps = [
            v
            for v in (_num(t_head.get("capacity")), _num(t_tail.get("capacity")))
            if v is not None
        ]
        if caps:
            t_head["capacity"] = min(caps)
        self._remove("turbine_array", t_tail)
        self._remove("junction_array", graph.junctions[cand.junction].element)
        action: dict[str, Any] = {
            "kind": "ror_series",
            "mode": self.cfg.ror_mode,
            "junction": cand.junction,
            "head_turbine": cand.head,
            "removed_turbine": cand.tail,
            "head_rate": rate_h,
            "removed_rate": rate_t,
            "head_generator": g_head.get("name"),
            "removed_generator": g_tail.get("name"),
            "head_turbine_uid": t_head.get("uid"),
            "removed_turbine_uid": t_tail.get("uid"),
            "head_generator_uid": g_head.get("uid"),
            "removed_generator_uid": g_tail.get("uid"),
            "old_head": old_head,
        }
        if self.cfg.ror_mode == "coupled":
            ratio = rate_t / rate_h
            uid = self._next_uc
            self._next_uc += 1
            self.system.setdefault("user_constraint_array", []).append(
                {
                    "uid": uid,
                    "name": f"hydro_series:{cand.junction}",
                    "expression": (
                        f"generator('{g_tail.get('name')}').generation - "
                        f"{ratio!r} * generator('{g_head.get('name')}').generation = 0"
                    ),
                    "description": (
                        f"hydro-reduce: {cand.tail} turbines the water of "
                        f"{cand.head} (junction {cand.junction} removed)"
                    ),
                }
            )
            action.update({"ratio": ratio, "uc_uid": uid})
        else:
            action.update(self._merge(t_head, g_head, g_tail, rate_h, rate_t))
        self.result.actions.append(action)

    def _merge(
        self,
        t_head: dict[str, Any],
        g_head: dict[str, Any],
        g_tail: dict[str, Any],
        rate_h: float,
        rate_t: float,
    ) -> dict[str, Any]:
        """Fold ``g_tail`` into ``g_head``; the head turbine gets the
        cumulative rate.  Bounds and costs per unit of flow are summed."""
        old_gen = copy.deepcopy(g_head)
        cum = rate_h + rate_t
        q_max = [
            v / r
            for v, r in ((_gen_upper(g_head), rate_h), (_gen_upper(g_tail), rate_t))
            if v is not None
        ]
        q_min = max(
            (_num(g_head.get("pmin")) or 0.0) / rate_h,
            (_num(g_tail.get("pmin")) or 0.0) / rate_t,
        )
        cost = (
            (_num(g_head.get("gcost")) or 0.0) * rate_h
            + (_num(g_tail.get("gcost")) or 0.0) * rate_t
        ) / cum
        if q_max:
            g_head["pmax"] = min(q_max) * cum
        g_head.pop("capacity", None)
        if q_min > 0.0:
            g_head["pmin"] = q_min * cum
        else:
            g_head.pop("pmin", None)
        g_head["gcost"] = cost
        t_head["production_factor"] = cum
        t_head.pop("efficiency", None)
        self._remove("generator_array", g_tail)
        return {
            "cumulative_rate": cum,
            "old_head_generator": old_gen,
            "removed_generator_elem": copy.deepcopy(g_tail),
        }


def _gen_upper(gen: dict[str, Any]) -> float | None:
    """Upper output bound [MW]: the smaller of ``pmax`` and ``capacity``."""
    vals = [
        v for v in (_num(gen.get("pmax")), _num(gen.get("capacity"))) if v is not None
    ]
    return min(vals) if vals else None


def _has_negative(value: Any) -> bool:
    if isinstance(value, list):
        return any(_has_negative(v) for v in value)
    num = _num(value)
    return num is not None and num < 0.0


def _clip_negative(value: Any) -> Any:
    if isinstance(value, list):
        return [_clip_negative(v) for v in value]
    num = _num(value)
    return 0.0 if num is not None and num < 0.0 else value


def reduce_hydro(planning: dict[str, Any], cfg: HydroReduceConfig) -> HydroReduceResult:
    """Apply the configured transformations to a deep copy of @p planning."""
    if cfg.ror_mode not in ROR_MODES:
        raise ValueError(f"ror_mode {cfg.ror_mode!r}: expected one of {ROR_MODES}")
    red = _Reducer(copy.deepcopy(planning), cfg)
    red.cut_arcs()
    if cfg.fix_direction:
        red.fix_direction()
    for _ in range(cfg.max_rounds):
        changed = False
        if cfg.pass_through:
            changed |= red.pass_through_round()
        if cfg.ror_series:
            changed |= red.ror_round()
        if not changed:
            break
    return red.result


def save_mapping(mapping: dict[str, Any], path: str | Path) -> None:
    Path(path).write_text(json.dumps(mapping, indent=1), encoding="utf-8")


def load_mapping(path: str | Path) -> dict[str, Any]:
    data = json.loads(Path(path).read_text(encoding="utf-8"))
    if data.get("version") != MAPPING_VERSION:
        raise ValueError(f"{path}: hydro mapping version {data.get('version')!r}")
    return dict(data)


def describe(actions: Iterable[dict[str, Any]]) -> list[str]:
    """One line per action (CLI / logs)."""
    out = []
    for act in actions:
        if act["kind"] == "pass_through":
            gone = act["removed"]
            what = (
                f"waterway {gone['name']}"
                if gone["class"] == "Waterway"
                else f"drain of {gone['name']}"
            )
            out.append(
                f"pass_through: {what} folded into {act['kept']['name']} "
                f"(junction {act['junction']} removed)"
            )
        else:
            out.append(
                f"ror_series[{act['mode']}]: {act['removed_turbine']} folded "
                f"into {act['head_turbine']} (junction {act['junction']} removed)"
            )
    return out


__all__ = [
    "HydroReduceConfig",
    "HydroReduceResult",
    "ROR_MODES",
    "SeriesCandidate",
    "describe",
    "load_mapping",
    "reduce_hydro",
    "save_mapping",
    "series_candidates",
]
