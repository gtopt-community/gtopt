# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Directed water graph of a gtopt case (the hydro counterpart of the bus graph).

Nodes are the junctions; every column gtopt builds that moves water from
one junction to another (or out of the modelled system) is an :class:`Arc`:

``waterway``
    ``junction_a -> junction_b``; without ``junction_b`` the waterway is
    an outflow of the system.
``turbine``
    a turbine in built-in waterway mode (``junction_a`` [-> ``junction_b``],
    to the sea when ``junction_b`` is unset).  A turbine on a waterway
    (``Turbine.waterway``) marks that waterway as generating instead.  A
    turbine fed by a ``Flow`` (pasada) moves no junction water.
``drain``
    ``Junction.drain``: water leaves the system at the junction.
``storage_drain``
    the reservoir's storage drain (spillway column, built when
    ``spillway_cost`` is set and ``spillway_capacity`` is not 0), to
    ``spill_junction`` or out.
``flow_right``
    a non-consumptive ``FlowRight`` return ``junction_a -> junction_b``,
    or a withdrawal (consumptive / no ``junction_b``) out of the system.
``bypass``
    the opt-in ``FlowRight.use_bypass`` arc.
``flow_out``
    a ``Flow`` with ``direction = -1`` (forced outflow; with ``fcost``
    a priced, optional outflow ``[0, discharge]``).

Costs follow the LP: ``Waterway.fcost``, ``Flow.fcost``,
``Junction.drain_cost`` and ``Reservoir.spillway_cost`` plus the
reservoir's spill O&M cost (``spill_om_cost.hpp``) on the reservoir's
own spill columns: its storage
drain, the drain of its junction and the spill waterways (``_ver`` /
``Vert_`` / ``type = "spill"``) leaving its junction.  Scheduled fields
(inline arrays or ``<input_directory>/<Class>/<name>`` tables) are reduced
over every stage / block to their extreme (``min`` for costs and floors,
``max`` for capacities) by :class:`gtopt_shared.field_sched.StageSchedResolver`.

The module only reads the case; the checks and transformations live in
``gtopt_reduce_network._hydro_*`` (``gtopt-net hydro-check`` /
``hydro-reduce`` / ``hydro-recover``).
"""

from __future__ import annotations

import re
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Iterable, Mapping

from gtopt_shared.field_sched import StageSchedResolver

#: Reservoir spill modes (``SpillMode``): only ``free`` lets the reservoir
#: spill below its crest.
SPILL_MODES = ("free", "overflow")
#: Default of ``model_options.spill_om_cost`` when the bundled defaults
#: file is unreadable (``share/gtopt/gtopt-defaults.conf``: 1 USD/hm³).
FALLBACK_SPILL_OM_COST = 1.0

_SPILL_TYPE = "spill"
_GEN_NAME = re.compile(r"(_gen$|_gen_|^gen_)", re.IGNORECASE)
_FILT_NAME = re.compile(r"(^filt_|_filt$|_filt_|filtration|seepage)", re.IGNORECASE)
_EXTRAC_NAME = re.compile(r"(_extrac$|_extrac_|^extrac_)", re.IGNORECASE)
#: Waterway ``type`` values whose direction is physically fixed.
ONE_WAY_TYPES = frozenset(
    {
        "spill",
        "gen",
        "generation",
        "penstock",
        "filtration",
        "seepage",
        "extraction",
        "river",
        "tailrace",
    }
)


def is_spill_waterway(ww: Mapping[str, Any]) -> bool:
    """Same rule as the C++ ``is_spill_waterway`` (spill_om_cost.cpp).

    ``type = "spill"``, or a name ending in ``_ver``, containing
    ``_ver_`` or starting with ``vert_`` (case-insensitive).
    """
    if str(ww.get("type") or "").lower() == _SPILL_TYPE:
        return True
    name = str(ww.get("name") or "").lower()
    return name.endswith("_ver") or "_ver_" in name or name.startswith("vert_")


def waterway_role(ww: Mapping[str, Any]) -> str:
    """``spill`` / ``gen`` / ``filtration`` / ``extraction`` / ``canal``.

    From ``type`` first, then the converter naming (plp2gtopt
    ``<x>_gen_<a>_<b>`` / ``<x>_ver_<a>_<b>`` / ``filt_<x>`` /
    ``<x>_extrac_<k>``, plexos2gtopt ``Vert_<x>``).
    """
    wtype = str(ww.get("type") or "").lower()
    if wtype in ("spill",):
        return "spill"
    if wtype in ("gen", "generation", "penstock"):
        return "gen"
    if wtype in ("filtration", "seepage"):
        return "filtration"
    if wtype == "extraction":
        return "extraction"
    if is_spill_waterway(ww):
        return "spill"
    name = str(ww.get("name") or "")
    if _FILT_NAME.search(name):
        return "filtration"
    if _EXTRAC_NAME.search(name):
        return "extraction"
    if _GEN_NAME.search(name):
        return "gen"
    return "canal"


@dataclass
class Arc:
    """One water column between junctions (``dst = None``: out of the system)."""

    kind: str
    name: str
    src: str
    dst: str | None
    #: Smallest unit cost over the horizon [$/(m³/s)·h], spill O&M included.
    cost: float = 0.0
    #: The column drives a turbine with an equality conversion row.
    generates: bool = False
    #: The flow is fixed by another row (seepage waterway, forced Flow).
    forced: bool = False
    #: A spill column of a reservoir (``reservoir`` set).
    spill: bool = False
    reservoir: str | None = None
    lossfactor: float = 0.0
    #: Lowest ``fmin`` over the horizon (None: unset = 0).
    fmin_min: float | None = None
    #: Highest ``fmin`` over the horizon.
    fmin_max: float | None = None
    #: Highest upper bound over the horizon (None: unbounded or unknown).
    fmax_max: float | None = None
    role: str = ""
    element: dict[str, Any] = field(default_factory=dict, repr=False)

    @property
    def closed(self) -> bool:
        """Upper bound 0 in every stage: the column does not exist."""
        return self.fmax_max is not None and self.fmax_max <= 0.0

    @property
    def free(self) -> bool:
        """Water moves at no cost and generates nothing."""
        return self.cost <= 0.0 and not self.generates and not self.forced

    @property
    def label(self) -> str:
        return f"{self.kind}:{self.name}"


@dataclass
class JunctionInfo:
    """Per-junction facts of the water graph."""

    name: str
    uid: Any
    element: dict[str, Any] = field(repr=False)
    reservoir: str | None = None
    inflows: list[str] = field(default_factory=list)
    out_arcs: list[Arc] = field(default_factory=list)
    in_arcs: list[Arc] = field(default_factory=list)


@dataclass
class HydroGraph:
    """The water graph of one case."""

    junctions: dict[str, JunctionInfo]
    arcs: list[Arc]
    reservoirs: dict[str, dict[str, Any]]
    turbines: dict[str, dict[str, Any]]
    generators: dict[str, dict[str, Any]]
    #: ``model_options.spill_om_cost`` in effect [USD/hm³].
    global_spill_om_cost: float
    #: ``model_options.reservoir_spill_mode`` in effect.
    global_spill_mode: str
    #: Junction / waterway / turbine / generator / reservoir names a user
    #: constraint references (class -> names).
    uc_refs: dict[str, set[str]]
    #: References to junctions that do not exist: (element, field, ref).
    bad_refs: list[tuple[str, str, Any]]
    #: Arcs by element name.
    by_name: dict[str, Arc] = field(default_factory=dict)

    def out_arcs(self, junction: str) -> list[Arc]:
        info = self.junctions.get(junction)
        return [a for a in info.out_arcs if not a.closed] if info else []

    def in_arcs(self, junction: str) -> list[Arc]:
        info = self.junctions.get(junction)
        return [a for a in info.in_arcs if not a.closed] if info else []

    def spill_mode(self, reservoir: str) -> str:
        rsv = self.reservoirs.get(reservoir, {})
        mode = rsv.get("spill_mode") or self.global_spill_mode
        return str(mode).lower()

    def spill_om_cost(self, reservoir: str) -> float:
        """Effective spill O&M cost [USD/hm³] of @p reservoir (cap ignored:
        it only lowers a positive cost, never to 0)."""
        own = self.reservoirs.get(reservoir, {}).get("spill_om_cost")
        return float(own) if own is not None else self.global_spill_om_cost


# ---------------------------------------------------------------------------
# Building
# ---------------------------------------------------------------------------

_UC_REF = re.compile(
    r"\b(junction|waterway|turbine|generator|reservoir|flow|flow_right)"
    r"\s*\(\s*(['\"]?)([^)'\"]+)\2\s*\)"
)


def user_constraint_refs(system: Mapping[str, Any]) -> dict[str, set[str]]:
    """``{class: {ref, ...}}`` named by the inline user constraints.

    A ``user_constraint_file(s)`` cannot be read here: callers treat its
    presence as "everything may be referenced".
    """
    out: dict[str, set[str]] = defaultdict(set)
    for uc in system.get("user_constraint_array", []) or []:
        for match in _UC_REF.finditer(str(uc.get("expression", ""))):
            out[match.group(1)].add(match.group(3).strip())
    return dict(out)


def _scalar(value: Any) -> float | None:
    if isinstance(value, bool) or value is None:
        return None
    if isinstance(value, (int, float)):
        return float(value)
    return None


def _global_defaults(options: Mapping[str, Any]) -> tuple[float, str]:
    model = options.get("model_options", {}) or {}
    om = model.get("spill_om_cost")
    if om is None:
        try:
            from gtopt_shared.builtin_defaults import (  # pylint: disable=import-outside-toplevel
                builtin_default,
            )

            om = builtin_default("model_options", "spill_om_cost")
        except (KeyError, ValueError, OSError):
            om = FALLBACK_SPILL_OM_COST
    mode = model.get("reservoir_spill_mode") or "free"
    return float(om), str(mode)


class _Extremes:
    """Extreme value of a (possibly scheduled) field over the horizon."""

    def __init__(self, resolver: StageSchedResolver | None) -> None:
        self.resolver = resolver

    def get(self, cls: str, elem: Mapping[str, Any], key: str, how: str) -> Any:
        """``min`` / ``max`` of ``elem[key]``; None when unset or unknown."""
        value = elem.get(key)
        if value is None:
            return None
        num = _scalar(value)
        if num is not None:
            return num
        if isinstance(value, list):
            leaves = list(_leaves(value))
            if not leaves:
                return None
            return min(leaves) if how == "min" else max(leaves)
        if isinstance(value, str) and self.resolver is not None:
            vals = [
                v
                for v in self.resolver.per_stage(
                    cls,
                    value,
                    elem.get("uid"),
                    reduce=how,  # type: ignore[arg-type]
                )
                if v is not None
            ]
            if vals:
                return min(vals) if how == "min" else max(vals)
        return None


def _leaves(value: Iterable[Any]) -> Iterable[float]:
    for item in value:
        if isinstance(item, list):
            yield from _leaves(item)
        else:
            num = _scalar(item)
            if num is not None:
                yield num


def build_hydro_graph(
    planning: Mapping[str, Any],
    case_dir: str | Path | None = None,
    *,
    read_schedules: bool = True,
) -> HydroGraph:
    """Build the :class:`HydroGraph` of @p planning.

    @p case_dir resolves ``options.input_directory`` for scheduled fields
    (``read_schedules=False`` or no @p case_dir: file-backed fields are
    "unknown", i.e. treated as unset).
    """
    system = planning.get("system", {}) or {}
    options = planning.get("options", {}) or {}
    resolver = (
        StageSchedResolver.from_planning(planning, case_dir)
        if read_schedules and case_dir is not None
        else None
    )
    ext = _Extremes(resolver)
    om_global, mode_global = _global_defaults(options)

    junctions: dict[str, JunctionInfo] = {}
    name_of_uid: dict[Any, str] = {}
    for jun in system.get("junction_array", []) or []:
        name = str(jun.get("name", jun.get("uid")))
        junctions[name] = JunctionInfo(name=name, uid=jun.get("uid"), element=jun)
        if jun.get("uid") is not None:
            name_of_uid[jun.get("uid")] = name
    bad_refs: list[tuple[str, str, Any]] = []

    def resolve(owner: str, key: str, ref: Any) -> str | None:
        if ref is None or isinstance(ref, bool):
            return None
        if isinstance(ref, str) and ref in junctions:
            return ref
        if ref in name_of_uid:
            return name_of_uid[ref]
        bad_refs.append((owner, key, ref))
        return None

    reservoirs: dict[str, dict[str, Any]] = {}
    for rsv in system.get("reservoir_array", []) or []:
        rname = str(rsv.get("name", rsv.get("uid")))
        reservoirs[rname] = rsv
        jun = resolve(f"Reservoir:{rname}", "junction", rsv.get("junction"))
        if jun is not None:
            junctions[jun].reservoir = rname
    rsv_of_junction = {
        j.name: j.reservoir for j in junctions.values() if j.reservoir is not None
    }

    def om_flow_cost(reservoir: str) -> float:
        own = reservoirs[reservoir].get("spill_om_cost")
        cost = float(own) if own is not None else om_global
        return cost * 0.0036  # USD/hm³ -> USD/((m³/s)·h)

    generators = {
        str(g.get("name", g.get("uid"))): g
        for g in system.get("generator_array", []) or []
    }
    turbines = {
        str(t.get("name", t.get("uid"))): t
        for t in system.get("turbine_array", []) or []
    }
    seepage_ww = {
        str(s.get("waterway"))
        for s in system.get("reservoir_seepage_array", []) or []
        if s.get("waterway") is not None
    }
    gen_ww: dict[str, bool] = {}
    for tur in turbines.values():
        if tur.get("waterway") is not None and tur.get("junction_a") is None:
            gen_ww[str(tur["waterway"])] = not tur.get("drain", False)

    arcs: list[Arc] = []
    ww_by_uid = {
        w.get("uid"): str(w.get("name", w.get("uid")))
        for w in system.get("waterway_array", []) or []
    }
    seepage_names = {ww_by_uid.get(_as_uid(s), s) for s in seepage_ww}
    gen_ww_names = {ww_by_uid.get(_as_uid(k), k): v for k, v in gen_ww.items()}
    for ww in system.get("waterway_array", []) or []:
        name = str(ww.get("name", ww.get("uid")))
        src = resolve(f"Waterway:{name}", "junction_a", ww.get("junction_a"))
        if src is None:
            continue
        dst = (
            resolve(f"Waterway:{name}", "junction_b", ww.get("junction_b"))
            if ww.get("junction_b") is not None
            else None
        )
        if ww.get("junction_b") is not None and dst is None:
            continue
        cost = ext.get("Waterway", ww, "fcost", "min") or 0.0
        rsv = rsv_of_junction.get(src)
        spill = rsv is not None and is_spill_waterway(ww)
        if spill and rsv is not None:
            cost += om_flow_cost(rsv)
        fmax = _min_known(
            ext.get("Waterway", ww, "fmax", "max"),
            ext.get("Waterway", ww, "capacity", "max"),
        )
        arcs.append(
            Arc(
                kind="waterway",
                name=name,
                src=src,
                dst=dst,
                cost=cost,
                generates=gen_ww_names.get(name, False),
                forced=name in seepage_names,
                spill=spill,
                reservoir=rsv if spill else None,
                lossfactor=ext.get("Waterway", ww, "lossfactor", "max") or 0.0,
                fmin_min=ext.get("Waterway", ww, "fmin", "min"),
                fmin_max=ext.get("Waterway", ww, "fmin", "max"),
                fmax_max=fmax,
                role=waterway_role(ww),
                element=ww,
            )
        )
    for name, tur in turbines.items():
        if tur.get("junction_a") is None:
            continue
        src = resolve(f"Turbine:{name}", "junction_a", tur.get("junction_a"))
        if src is None:
            continue
        dst = (
            resolve(f"Turbine:{name}", "junction_b", tur.get("junction_b"))
            if tur.get("junction_b") is not None
            else None
        )
        arcs.append(
            Arc(
                kind="turbine",
                name=name,
                src=src,
                dst=dst,
                generates=not tur.get("drain", False),
                fmax_max=ext.get("Turbine", tur, "capacity", "max"),
                role="gen",
                element=tur,
            )
        )
    for jun in junctions.values():
        elem = jun.element
        if not elem.get("drain"):
            continue
        cost = ext.get("Junction", elem, "drain_cost", "min") or 0.0
        if jun.reservoir is not None:
            cost += om_flow_cost(jun.reservoir)
        arcs.append(
            Arc(
                kind="drain",
                name=f"{jun.name}:drain",
                src=jun.name,
                dst=None,
                cost=cost,
                spill=jun.reservoir is not None,
                reservoir=jun.reservoir,
                fmax_max=_scalar(elem.get("drain_capacity")),
                role="spill",
                element=elem,
            )
        )
    for rname, rsv in reservoirs.items():
        cap = _scalar(rsv.get("spillway_capacity"))
        if rsv.get("spillway_cost") is None or (cap is not None and cap <= 0.0):
            continue
        src = resolve(f"Reservoir:{rname}", "junction", rsv.get("junction"))
        if src is None:
            continue
        dst = (
            resolve(f"Reservoir:{rname}", "spill_junction", rsv.get("spill_junction"))
            if rsv.get("spill_junction") is not None
            else None
        )
        arcs.append(
            Arc(
                kind="storage_drain",
                name=f"{rname}:spillway",
                src=src,
                dst=dst,
                cost=float(rsv.get("spillway_cost") or 0.0) + om_flow_cost(rname),
                spill=True,
                reservoir=rname,
                fmax_max=cap,
                role="spill",
                element=rsv,
            )
        )
    for right in system.get("flow_right_array", []) or []:
        name = str(right.get("name", right.get("uid")))
        src = resolve(f"FlowRight:{name}", "junction_a", right.get("junction_a"))
        if src is None:
            continue
        b_ref = right.get("junction_b")
        dst = resolve(f"FlowRight:{name}", "junction_b", b_ref) if b_ref else None
        returns = dst is not None and not right.get("consumptive", False)
        arcs.append(
            Arc(
                kind="flow_right",
                name=name,
                src=src,
                dst=dst if returns else None,
                cost=0.0,
                fmin_min=ext.get("FlowRight", right, "fmin", "min"),
                fmin_max=_max_known(
                    ext.get("FlowRight", right, "fmin", "max"),
                    ext.get("FlowRight", right, "target", "max"),
                ),
                fmax_max=ext.get("FlowRight", right, "fmax", "max"),
                role="return" if returns else "withdrawal",
                element=right,
            )
        )
        if right.get("use_bypass") and dst is not None:
            arcs.append(
                Arc(
                    kind="bypass",
                    name=f"{name}:bypass",
                    src=src,
                    dst=dst,
                    cost=float(right.get("bypass_cost") or 0.0),
                    fmax_max=_scalar(right.get("bypass_fmax")),
                    role="canal",
                    element=right,
                )
            )
    for flow in system.get("flow_array", []) or []:
        name = str(flow.get("name", flow.get("uid")))
        if flow.get("junction") is None:
            continue
        jun = resolve(f"Flow:{name}", "junction", flow.get("junction"))
        if jun is None:
            continue
        if (_scalar(flow.get("direction")) or 1.0) < 0.0:
            # A priced Flow (``fcost``) is the band [0, discharge] at
            # fcost, a decision, not a forced withdrawal (#1161).
            priced = flow.get("fcost") is not None
            arcs.append(
                Arc(
                    kind="flow_out",
                    name=name,
                    src=jun,
                    dst=None,
                    cost=(ext.get("Flow", flow, "fcost", "min") or 0.0)
                    if priced
                    else 0.0,
                    forced=not priced,
                    role="withdrawal",
                    element=flow,
                )
            )
        else:
            junctions[jun].inflows.append(name)

    for arc in arcs:
        junctions[arc.src].out_arcs.append(arc)
        if arc.dst is not None:
            junctions[arc.dst].in_arcs.append(arc)

    graph = HydroGraph(
        junctions=junctions,
        arcs=arcs,
        reservoirs=reservoirs,
        turbines=turbines,
        generators=generators,
        global_spill_om_cost=om_global,
        global_spill_mode=mode_global,
        uc_refs=user_constraint_refs(system),
        bad_refs=bad_refs,
    )
    graph.by_name = {a.name: a for a in arcs}
    if system.get("user_constraint_file") or system.get("user_constraint_files"):
        graph.uc_refs["*"] = {"*"}
    return graph


def _as_uid(ref: Any) -> Any:
    if isinstance(ref, str) and ref.isdigit():
        return int(ref)
    return ref


def _max_known(*values: Any) -> float | None:
    known = [float(v) for v in values if v is not None]
    return max(known) if known else None


def _min_known(*values: Any) -> float | None:
    known = [float(v) for v in values if v is not None]
    return min(known) if known else None
