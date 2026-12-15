# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Ecological minimum flows from ``plpmanqeco.dat``.
Each entry of the file names a central, the natural inflows upstream of
it and a minimum flow ``QMin_t`` [m³/s] per PLP stage.  The minimum
applies to the water the central releases to its river: the turbine
(generation) flow plus the spill that reaches the SAME downstream
junction (the convention of ``rules_policy._min_flow_constraint``).
Spill routed elsewhere (another branch, a drain, the sea) never serves
it.  For ``B_LaMina`` (an intake) the generation arc IS the river arc
(``ser_hid`` = B_M_Isla) and the spill goes to the La Mina plant canal,
so only the river arc counts, as intended.

Topology.  A single waterway bound cannot hold a minimum on a SUM of
arcs, and ``fmin_rule`` takes a scalar cap, so the minimum sits on a
junction in series::

    central --turbine / gen waterway-->  <central>_eco  --<central>_eco_min-->  down
            --spill to the same down-->                 --<central>_eco_free-->

``<central>_eco_min`` carries the floor with ``fmax = QMin_t`` (0 in the
stages the file does not list) and ``<central>_eco_free`` carries the
rest, unbounded.  Water, energy and costs are unchanged; only the
floor is added.

Modes (``--eco-flow-mode``):

* ``cap`` (default): ``flow ≥ min(QMin_t, Q_t)`` with ``Q_t`` the
  same-stage natural inflow of the upstream centrals named in the file
  (``Waterway.fmin_rule``, axis ``inflow``, identity segment, capped by
  ``fmax = QMin_t``; stage duration-weighted mean, ``stage_mean``).  The
  public CEN65 PLP code has no reader for ``plpmanqeco.dat``, so the PLP
  semantics cannot be checked; the cap form is the conservative one and
  matches PLP's own capped ecological flow of the Laja agreement
  (``CEN65/src/plp-laja1.f:419``:
  ``CauRieCCCE = MIN(LajaCPar%CRieCantEcol, CauAflRucue)``).
* ``hard``: ``flow ≥ QMin_t``.
* ``soft``: ``flow + unserved ≥ QMin_t`` with ``unserved`` priced at
  ``--eco-flow-fcost`` (default: the FlowRight fail cost of the case).
* ``volume``: the ``cap`` floor further limited by the storage of a
  reference reservoir upstream: ``min(QMin_t, Q_t, B(V))`` with
  ``B(V) = Q̂ · (V − Vmin) / (Vthr − Vmin)`` clamped to ``[0, Q̂]``,
  ``Q̂ = max_t QMin_t``, ``Vthr = Vmin + θ (Vmax − Vmin)`` (θ =
  ``--eco-flow-vol-threshold``, default 0.2) and ``V`` the stage-start
  volume.  Above ``Vthr`` the full ``QMin_t`` applies; it falls
  linearly to 0 at the minimum volume.  ``volume`` implies the cap.
  The floor arc is then a non-consumptive ``FlowRight`` (``fmin_rule``
  for the inflow cap, ``bound_rule`` with ``axis = reservoir_volume``
  for ``B(V)``, ``fmax = QMin_t``): the Maule / Laja mechanism.  The
  reference reservoir is ``--eco-flow-vol-ref CENTRAL=RESERVOIR``, else
  the largest reservoir among the upstream centrals named in the file,
  else the nearest reservoir upstream of the central.  ``V`` is
  re-read from the solved state before every SDDP solve; a monolithic
  LP evaluates it once at build time from the case ``eini``.
* ``reach``: the ``cap`` floor further capped, per stage, by the water
  that can physically reach the central with the spill routing and the
  topology as they are (nothing is changed to serve the floor):
  ``min(QMin_t, Q_t, R_t)`` with ``R_t = Σ_c K_c,t + Σ_u q_u,t``.  An
  upstream inflow ``u`` whose junction is the central's own, or that has
  an unbounded path to it (a waterway without a numeric ``fmax``, a
  reservoir spill whose ``spill_junction`` leads to it), contributes
  ``q_u,t``, its smallest stage-mean inflow over every hydrology of
  ``plpaflce.dat``.  Any other inflow ``c`` (a reservoir whose release
  can reach the central only through turbines and bounded waterways,
  e.g. RALCO with its spill on the sink) contributes ``K_c,t``, the
  capacity of those first arcs in stage ``t``: ``min(capacity,
  pmax_t / production_factor)`` of a turbine (``pmax_t`` the smallest
  ``plpmance.dat`` Pmax of the stage: 0 during a maintenance outage) and
  the numeric ``fmax`` of a waterway.  ``R_t`` never exceeds the water
  that does reach the central in any hydrology, so the floor never
  needs fictitious spill.  ``R_t`` applies only in the stages where the
  bounded inflows bind (``Σ K_c,t < max QMin``); elsewhere, and for a
  central with no bounded inflow, the floor is the ``cap`` floor.  In a
  binding stage the driest-hydrology ``q_u,t`` makes the floor
  conservative for wetter hydrologies (an exact form needs a per-stage
  offset in ``fmin_rule``, which gtopt does not have).  Volume-dependent discharge limits
  (``plpralco.dat``) and ``fmax`` schedules are not counted.
* ``drop``: the old behaviour; the file is ignored with a warning.

``--eco-flow-fcost`` given with ``cap`` makes the capped floor soft too
(``volume`` is always hard: the FlowRight floor has no shortfall slack
without a target).
"""

from __future__ import annotations

import logging
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable, Mapping, Optional

import pandas as pd

from gtopt_shared.dataframe import write_parquet
from gtopt_shared.element_options import (
    UnknownElementError,
    parse_name_values,
    resolve_values,
)

_logger = logging.getLogger(__name__)

ECO_FLOW_MODES = ("cap", "hard", "soft", "volume", "reach", "drop")
DEFAULT_ECO_FLOW_MODE = "cap"
#: ``--eco-flow-vol-threshold``: fraction of the usable volume below
#: which the ``volume`` floor starts to fall (see module docstring).
DEFAULT_ECO_FLOW_VOL_THRESHOLD = 0.2
#: Long-format ``[stage, block, uid, value]`` table of ``QMin_t``.
ECO_FLOW_TABLE = "eco_flow_qmin"
_ECO_SUFFIX = "_eco"
_MIN_SUFFIX = "_eco_min"
_FREE_SUFFIX = "_eco_free"


def per_central_spec(spec: Any, option: str) -> dict[str, str]:
    """Raw per-central spec -> ``{NAME_or_GLOB: value}`` (not yet resolved).

    *spec* is what :class:`ElementValueAction` stores (a dict), or the
    text of a config file / replayed state (``"A=x,B=y"``, or a list of
    such strings).  Parsed with the shared converter helper
    (``docs/scripts/converter-options-convention.md``).
    """
    if spec is None:
        return {}
    if isinstance(spec, Mapping):
        return {str(k): str(v) for k, v in spec.items()}
    text = spec if isinstance(spec, str) else ",".join(str(x) for x in spec)
    return parse_name_values(text, str, option=option)


@dataclass(frozen=True)
class EcoReachData:
    """PLP data of the ``reach`` mode (see module docstring).

    ``gen_pmax(name)``: ``{block: Pmax}`` of a generator (maintenance
    applied), or ``None`` when unknown.  ``inflow_min(name)``:
    ``{block: smallest inflow over the hydrologies}`` of a natural
    inflow [m³/s], or ``None`` when unknown (counted as 0).
    """

    gen_pmax: Callable[[str], Optional[Mapping[int, float]]]
    inflow_min: Callable[[str], Optional[Mapping[int, float]]]


def _ref(element: Mapping[str, Any], key: str) -> Optional[str]:
    """Junction reference *key* of *element* as a string (``None`` if unset)."""
    value = element.get(key)
    return None if value is None else str(value)


class EcoFlowWriter:
    """Adds the ``plpmanqeco.dat`` minimum flows to a planning dict."""

    def __init__(
        self,
        planning: dict[str, Any],
        entries: list[dict[str, Any]],
        options: Mapping[str, Any],
        fail_cost: Callable[[], float],
        reservoir_bounds: Optional[
            Callable[[str], Optional[tuple[float, float]]]
        ] = None,
        reach: Optional[EcoReachData] = None,
    ) -> None:
        self.planning = planning
        self.system: dict[str, Any] = planning.setdefault("system", {})
        self.entries = entries
        self.options = options
        self.mode = str(options.get("eco_flow_mode") or DEFAULT_ECO_FLOW_MODE)
        fcost = options.get("eco_flow_fcost")
        self.fcost: Optional[float] = None if fcost is None else float(fcost)
        self._fail_cost = fail_cost
        self._reservoir_bounds = reservoir_bounds
        self._reach = reach
        thr_global = options.get("eco_flow_vol_threshold")
        self.vol_threshold = self._fraction(
            DEFAULT_ECO_FLOW_VOL_THRESHOLD if thr_global is None else thr_global
        )
        names = [str(e["name"]) for e in entries]
        self.mode_for = self._resolve(
            options.get("eco_flow_mode_for"), "--eco-flow-mode-for", names
        )
        for mode in [self.mode, *self.mode_for.values()]:
            if mode not in ECO_FLOW_MODES:
                raise ValueError(
                    f"unknown eco_flow_mode {mode!r}; expected {ECO_FLOW_MODES}"
                )
        self.vol_ref = self._resolve(
            options.get("eco_flow_vol_ref"), "--eco-flow-vol-ref", names
        )
        self.vol_threshold_for = {
            k: self._fraction(v)
            for k, v in self._resolve(
                options.get("eco_flow_vol_threshold_for"),
                "--eco-flow-vol-threshold-for",
                names,
            ).items()
        }
        for option, given in (
            ("--eco-flow-vol-ref", self.vol_ref),
            ("--eco-flow-vol-threshold-for", self.vol_threshold_for),
        ):
            for name in given:
                if self.mode_for.get(name, self.mode) != "volume":
                    _logger.warning(
                        "plpmanqeco: %s given for '%s', whose mode is %s, "
                        "not volume: ignored",
                        option,
                        name,
                        self.mode_for.get(name, self.mode),
                    )
        self.output_dir = Path(options.get("output_dir") or ".")
        self.report: list[dict[str, Any]] = []
        self._rows: dict[str, list[tuple[int, int, int, float]]] = {}

    @staticmethod
    def _fraction(value: Any) -> float:
        out = float(value)
        if not 0.0 <= out <= 1.0:
            raise ValueError(f"eco_flow_vol_threshold must be in [0, 1], got {out}")
        return out

    @staticmethod
    def _resolve(spec: Any, option: str, names: list[str]) -> dict[str, str]:
        """Per-central overrides resolved against the plpmanqeco.dat centrals.

        Exact names and globs; a token matching no central is an error
        that lists the centrals of the file.
        """
        raw = per_central_spec(spec, option)
        if not raw:
            return {}
        try:
            values = resolve_values(
                raw,
                names,
                default="",
                option=option,
                kind="plpmanqeco central",
                on_unknown="error",
            )
        except UnknownElementError as exc:
            raise UnknownElementError(
                f"{exc}; the centrals of plpmanqeco.dat are {names}"
            ) from exc
        return values.overrides

    # ------------------------------------------------------------------
    def run(self) -> list[dict[str, Any]]:
        """Map every entry; return one report record per central."""
        if not self.entries or (self.mode == "drop" and not self.mode_for):
            return []
        stage_blocks = self._stage_blocks()
        for entry in self.entries:
            name = str(entry["name"])
            if self.mode_for.get(name, self.mode) == "drop":
                self._skip(name, "--eco-flow-mode drop")
                continue
            self._map_entry(entry, stage_blocks)
        for cls, rows in self._rows.items():
            self._write_table(cls, rows)
        return self.report

    # ------------------------------------------------------------------
    def _stage_blocks(self) -> dict[int, list[int]]:
        """Block uids of every stage uid of the case."""
        sim = self.planning.get("simulation", {}) or {}
        blocks = list(sim.get("block_array", []) or [])
        block_uids = [int(b.get("uid", i + 1)) for i, b in enumerate(blocks)]
        out: dict[int, list[int]] = {}
        for pos, stage in enumerate(sim.get("stage_array", []) or []):
            first = int(stage.get("first_block", 0))
            count = int(stage.get("count_block", 0))
            out[int(stage.get("uid", pos + 1))] = block_uids[first : first + count]
        return out

    def _next_uid(self, array: str) -> int:
        items = self.system.get(array, []) or []
        return max([0] + [int(e.get("uid", 0)) for e in items]) + 1

    def _gen_path(
        self, name: str
    ) -> tuple[Optional[dict[str, Any]], Optional[str], Optional[str]]:
        """(element, upstream junction, downstream junction) of *name*'s gen flow.

        The element is a built-in Turbine (``junction_a`` set) or the
        ``<name>_gen_*`` Waterway (turbine-linked or transit central).
        """
        for turbine in self.system.get("turbine_array", []) or []:
            if turbine.get("name") == name and turbine.get("junction_a"):
                return (
                    turbine,
                    _ref(turbine, "junction_a"),
                    _ref(turbine, "junction_b"),
                )
        for ww in self.system.get("waterway_array", []) or []:
            if str(ww.get("name", "")).startswith(f"{name}_gen") and (
                _ref(ww, "junction_a") == name
            ):
                return ww, name, _ref(ww, "junction_b")
        return None, None, None

    def _skip(self, name: str, why: str) -> None:
        _logger.warning("plpmanqeco: ecological flow of '%s' dropped: %s", name, why)
        self.report.append({"central": name, "action": "dropped", "note": why})

    def _upstream_flows(self, entry: Mapping[str, Any]) -> tuple[list[str], str]:
        """Upstream Flow names usable by an inflow rule, plus a note."""
        flows = {
            str(f.get("name")): f
            for f in self.system.get("flow_array", []) or []
            if isinstance(f, dict)
        }
        names: list[str] = []
        notes: list[str] = []
        for up in entry.get("upstream", []):
            flow = flows.get(up)
            if flow is None:
                notes.append(f"no Flow '{up}' (zero natural inflow)")
            elif flow.get("inflow_model") is not None:
                notes.append(f"Flow '{up}' has an inflow_model")
                return [], "; ".join(notes)
            else:
                names.append(up)
        return names, "; ".join(notes)

    def _reservoir_by_junction(self) -> dict[str, dict[str, Any]]:
        return {
            str(r.get("junction")): r
            for r in self.system.get("reservoir_array", []) or []
            if isinstance(r, dict)
        }

    def _upstream_reservoir(
        self, name: str, entry: Mapping[str, Any], up: str
    ) -> Optional[str]:
        """Reference reservoir of the ``volume`` rule (see module docstring)."""
        names = {
            str(r.get("name"))
            for r in self.system.get("reservoir_array", []) or []
            if isinstance(r, dict)
        }
        ref = self.vol_ref.get(name)
        if ref is not None:
            if ref in names:
                return ref
            _logger.warning(
                "plpmanqeco: --eco-flow-vol-ref %s=%s: no such reservoir; "
                "using the default",
                name,
                ref,
            )
        named = [str(u) for u in entry.get("upstream", []) if u in names]
        if named:
            best: str = max(named, key=lambda r: self._usable_volume(r) or 0.0)
            return best
        by_junction = self._reservoir_by_junction()
        edges: dict[str, list[str]] = {}
        for arc in list(self.system.get("waterway_array", []) or []) + list(
            self.system.get("turbine_array", []) or []
        ):
            a, b = _ref(arc, "junction_a"), _ref(arc, "junction_b")
            if a is not None and b is not None:
                edges.setdefault(b, []).append(a)
        for res in by_junction.values():
            a, b = _ref(res, "junction"), _ref(res, "spill_junction")
            if a is not None and b is not None:
                edges.setdefault(b, []).append(a)
        seen = {up}
        frontier = [up]
        while frontier:
            for junction in frontier:
                if junction in by_junction:
                    return str(by_junction[junction].get("name"))
            nxt: list[str] = []
            for junction in frontier:
                for a in edges.get(junction, []):
                    if a not in seen:
                        seen.add(a)
                        nxt.append(a)
            frontier = nxt
        return None

    def _downstream_edges(self) -> dict[str, list[str]]:
        """``junction -> [junctions it can send water to]`` (spill included)."""
        edges: dict[str, list[str]] = {}
        for arc in list(self.system.get("waterway_array", []) or []) + list(
            self.system.get("turbine_array", []) or []
        ):
            a, b = _ref(arc, "junction_a"), _ref(arc, "junction_b")
            if a is not None and b is not None:
                edges.setdefault(a, []).append(b)
        for res in self.system.get("reservoir_array", []) or []:
            a, b = _ref(res, "junction"), _ref(res, "spill_junction")
            if a is not None and b is not None:
                edges.setdefault(a, []).append(b)
        return edges

    @staticmethod
    def _leads_to(
        start: Optional[str], target: str, edges: dict[str, list[str]]
    ) -> bool:
        if start is None:
            return False
        seen = {start}
        frontier = [start]
        while frontier:
            if target in frontier:
                return True
            nxt = [b for j in frontier for b in edges.get(j, []) if b not in seen]
            seen.update(nxt)
            frontier = nxt
        return False

    def _first_arcs(
        self, junction: str, target: str, edges: dict[str, list[str]]
    ) -> tuple[bool, list[tuple[str, dict[str, Any]]]]:
        """Arcs out of *junction* that lead to *target*.

        Returns ``(unbounded, bounded_arcs)``: ``unbounded`` when a path
        has no bound we can count (a spill reaching *target*, a waterway
        without a numeric ``fmax``).
        """
        bounded: list[tuple[str, dict[str, Any]]] = []
        for res in self.system.get("reservoir_array", []) or []:
            if _ref(res, "junction") == junction and self._leads_to(
                _ref(res, "spill_junction"), target, edges
            ):
                return True, []
        for kind, array in (
            ("turbine", "turbine_array"),
            ("waterway", "waterway_array"),
        ):
            for arc in self.system.get(array, []) or []:
                if _ref(arc, "junction_a") != junction or not self._leads_to(
                    _ref(arc, "junction_b"), target, edges
                ):
                    continue
                if kind == "waterway" and not isinstance(arc.get("fmax"), (int, float)):
                    return True, []
                bounded.append((kind, arc))
        return False, bounded

    def _arc_capacity(
        self, kind: str, arc: Mapping[str, Any], blocks: list[int]
    ) -> float:
        """Flow capacity [m³/s] of a first arc over the blocks of a stage."""
        if kind == "waterway":
            return float(arc["fmax"])
        cap = arc.get("capacity")
        out = float(cap) if isinstance(cap, (int, float)) else float("inf")
        pfac = arc.get("production_factor")
        gen = arc.get("generator")
        pmax = (
            self._reach.gen_pmax(str(gen))
            if self._reach is not None and gen is not None
            else None
        )
        if pmax and isinstance(pfac, (int, float)) and pfac > 0:
            values = [float(pmax[b]) for b in blocks if b in pmax]
            if values:
                out = min(out, max(min(values), 0.0) / float(pfac))
        return out

    def _reach_by_stage(
        self,
        entry: Mapping[str, Any],
        up: str,
        stage_blocks: dict[int, list[int]],
    ) -> dict[int, float]:
        """``R_t`` of the ``reach`` mode, per stage uid (see module docstring).

        Only stages where the bounded inflows bind get a value: with no
        bounded inflow, or with ``Σ K_c,t`` at least the largest minimum,
        every drop of the named inflows reaches the central and the
        ``cap`` floor is already exact.
        """
        flows = {
            str(f.get("name")): f
            for f in self.system.get("flow_array", []) or []
            if isinstance(f, dict)
        }
        edges = self._downstream_edges()
        free = {s: 0.0 for s in stage_blocks}
        bounded = {s: 0.0 for s in stage_blocks}
        has_bounded = False
        for name in entry.get("upstream", []):
            flow = flows.get(str(name))
            if flow is None:
                continue
            junction = _ref(flow, "junction")
            if junction is None:
                continue
            unbounded = junction == up
            arcs: list[tuple[str, dict[str, Any]]] = []
            if not unbounded:
                unbounded, arcs = self._first_arcs(junction, up, edges)
            if unbounded:
                qmin = self._reach.inflow_min(str(name)) if self._reach else None
                for s, blocks in stage_blocks.items():
                    vals = [float(qmin[b]) for b in blocks if qmin and b in qmin]
                    free[s] += min(vals) if vals else 0.0
                continue
            has_bounded = True
            for s, blocks in stage_blocks.items():
                bounded[s] += sum(self._arc_capacity(k, a, blocks) for k, a in arcs)
        if not has_bounded:
            return {}
        top = max((float(q) for q in entry.get("qmin", [])), default=0.0)
        return {s: bounded[s] + free[s] for s in stage_blocks if bounded[s] < top}

    def _volume_bounds(self, reservoir: str) -> Optional[tuple[float, float]]:
        """(Vmin, Vmax) of *reservoir*: the PLP base values, else the JSON."""
        if self._reservoir_bounds is not None:
            bounds = self._reservoir_bounds(reservoir)
            if bounds is not None:
                return bounds
        res = next(
            (
                r
                for r in self.system.get("reservoir_array", []) or []
                if isinstance(r, dict) and r.get("name") == reservoir
            ),
            None,
        )
        if res is None:
            return None
        vmin = res.get("emin", 0.0)
        vmax = res.get("emax", res.get("capacity"))
        if not isinstance(vmin, (int, float)) or not isinstance(vmax, (int, float)):
            return None
        return float(vmin), float(vmax)

    def _usable_volume(self, reservoir: str) -> Optional[float]:
        bounds = self._volume_bounds(reservoir)
        return None if bounds is None else bounds[1] - bounds[0]

    def _volume_rule(
        self, reservoir: str, qcap: float, threshold: float
    ) -> Optional[dict[str, Any]]:
        """``bound_rule`` ``B(V)`` of the ``volume`` mode (None: no volumes)."""
        bounds = self._volume_bounds(reservoir)
        if bounds is None or bounds[1] <= bounds[0]:
            return None
        vmin, vmax = bounds
        vthr = vmin + threshold * (vmax - vmin)
        if vthr <= vmin:
            segments = [{"volume": 0.0, "slope": 0.0, "constant": qcap}]
        else:
            slope = qcap / (vthr - vmin)
            segments = [{"volume": vmin, "slope": slope, "constant": -slope * vmin}]
            if vmin > 0.0:
                segments.insert(0, {"volume": 0.0, "slope": 0.0, "constant": 0.0})
        return {
            "reservoir": reservoir,
            "axis": "reservoir_volume",
            "segments": segments,
            "floor": 0.0,
            "cap": qcap,
        }

    def _map_entry(
        self, entry: Mapping[str, Any], stage_blocks: dict[int, list[int]]
    ) -> None:
        name = str(entry["name"])
        qmin = {
            int(s): float(q)
            for s, q in zip(entry["stage"], entry["qmin"])
            if int(s) in stage_blocks
        }
        if not any(q > 0.0 for q in qmin.values()):
            self._skip(name, "no positive minimum in the stages of the case")
            return
        element, up, down = self._gen_path(name)
        if element is None or up is None:
            self._skip(name, "no turbine or generation waterway for the central")
            return

        mode = self.mode_for.get(name, self.mode)
        flows: list[str] = []
        note = ""
        vol_rule: Optional[dict[str, Any]] = None
        if mode == "volume":
            reservoir = self._upstream_reservoir(name, entry, up)
            if reservoir is not None:
                vol_rule = self._volume_rule(
                    reservoir,
                    max(qmin.values()),
                    self.vol_threshold_for.get(name, self.vol_threshold),
                )
            if vol_rule is None:
                _logger.warning(
                    "plpmanqeco: '%s': no upstream reservoir with volume "
                    "bounds (%s); the volume rule is dropped (cap)",
                    name,
                    reservoir,
                )
                mode = "cap"
        reach_capped: list[int] = []
        if mode == "reach":
            reach = self._reach_by_stage(entry, up, stage_blocks)
            for stage_uid, value in reach.items():
                if stage_uid in qmin and value < qmin[stage_uid]:
                    qmin[stage_uid] = max(value, 0.0)
                    reach_capped.append(stage_uid)
        if mode in ("cap", "volume", "reach"):
            flows, note = self._upstream_flows(entry)
            if not flows:
                _logger.warning(
                    "plpmanqeco: '%s': no usable upstream natural inflow (%s); "
                    "the minimum is applied without the inflow cap",
                    name,
                    note,
                )
                if mode in ("cap", "reach"):
                    mode = "hard"
            elif note:
                _logger.warning("plpmanqeco: '%s': cap inflow skips %s", name, note)

        eco = self._insert_eco_junction(name, element, up, down)
        # ``volume``: the floor arc is a FlowRight (bound_rule on volume)
        cls, array = (
            ("FlowRight", "flow_right_array")
            if mode == "volume"
            else ("Waterway", "waterway_array")
        )
        uid_min = self._next_uid(array)
        eco_min: dict[str, Any] = {
            "uid": uid_min,
            "name": f"{name}{_MIN_SUFFIX}",
            "junction_a": eco["junction"],
            "fmax": ECO_FLOW_TABLE,
        }
        eco_free: dict[str, Any] = {
            "uid": self._next_uid("waterway_array") + (cls == "Waterway"),
            "name": f"{name}{_FREE_SUFFIX}",
            "junction_a": eco["junction"],
        }
        if down is not None:
            eco_min["junction_b"] = down
            eco_free["junction_b"] = down
            if mode == "volume":
                eco_min["consumptive"] = False
        if mode == "volume":
            eco_min["purpose"] = "environmental"
            eco_min["bound_rule"] = vol_rule
        if mode in ("cap", "volume", "reach") and flows:
            eco_min["fmin_rule"] = {
                "axis": "inflow",
                "flows": flows,
                "aggregate": "stage_mean",
                "segments": [{"volume": 0.0, "slope": 1.0, "constant": 0.0}],
            }
        else:
            eco_min["fmin"] = ECO_FLOW_TABLE
        fcost: Optional[float] = None
        if mode == "soft" or (mode in ("cap", "reach") and self.fcost is not None):
            fcost = self.fcost if self.fcost is not None else self._fail_cost()
            eco_min["fmin_fcost"] = fcost
        elif mode == "volume" and self.fcost is not None:
            _logger.warning(
                "plpmanqeco: '%s': --eco-flow-fcost ignored under "
                "--eco-flow-mode volume (hard floor)",
                name,
            )
        eco_min["description"] = (
            f"plpmanqeco.dat ecological minimum flow below {name} ({mode}"
            + (f", inflow of {'+'.join(flows)}" if flows else "")
            + (f", volume of {vol_rule['reservoir']}" if vol_rule else "")
            + ")"
        )
        if cls == "FlowRight":  # FlowRight has no description field
            record_note = eco_min.pop("description")
        else:
            record_note = eco_min["description"]
        eco_free["description"] = f"release of {name} above its ecological minimum"
        self.system.setdefault(array, []).append(eco_min)
        self.system.setdefault("waterway_array", []).append(eco_free)

        rows = self._rows.setdefault(cls, [])
        for stage_uid, block_uids in stage_blocks.items():
            value = qmin.get(stage_uid, 0.0)
            rows.extend((stage_uid, b, uid_min, value) for b in block_uids)

        record: dict[str, Any] = {
            "central": name,
            "action": mode,
            "element": f"{cls} {eco_min['name']}",
            "waterway": eco_min["name"],
            "description": record_note,
            "junction": eco["junction"],
            "redirected": eco["redirected"],
            "qmin_max": max(qmin.values()),
            "stages": sum(1 for q in qmin.values() if q > 0.0),
        }
        if flows:
            record["inflows"] = flows
        if fcost is not None:
            record["fmin_fcost"] = fcost
        if vol_rule is not None:
            record["volume_reservoir"] = vol_rule["reservoir"]
            record["volume_segments"] = vol_rule["segments"]
            record["volume_threshold"] = self.vol_threshold_for.get(
                name, self.vol_threshold
            )
        if note:
            record["note"] = note
        if reach_capped:
            record["reach_capped_stages"] = reach_capped
        self.report.append(record)
        _logger.info(
            "plpmanqeco: ecological flow of '%s' (%s, up to %g m3/s in %d "
            "stage(s)) on %s via %s",
            name,
            mode,
            record["qmin_max"],
            record["stages"],
            eco_min["name"],
            ", ".join(eco["redirected"]),
        )

    def _insert_eco_junction(
        self,
        name: str,
        element: dict[str, Any],
        up: str,
        down: Optional[str],
    ) -> dict[str, Any]:
        """Route the gen flow and the same-river spill through ``<name>_eco``."""
        eco_name = f"{name}{_ECO_SUFFIX}"
        self.system.setdefault("junction_array", []).append(
            {"uid": self._next_uid("junction_array"), "name": eco_name}
        )
        redirected = [str(element.get("name"))]
        for ww in self.system.get("waterway_array", []) or []:
            if (
                ww is not element
                and _ref(ww, "junction_a") == up
                and _ref(ww, "junction_b") == down
            ):
                ww["junction_b"] = eco_name
                redirected.append(str(ww.get("name")))
        for res in self.system.get("reservoir_array", []) or []:
            if (
                down is not None
                and _ref(res, "junction") == up
                and _ref(res, "spill_junction") == down
            ):
                res["spill_junction"] = eco_name
                redirected.append(f"reservoir {res.get('name')} spill")
        element["junction_b"] = eco_name
        return {"junction": eco_name, "redirected": redirected}

    def _write_table(self, cls: str, rows: list[tuple[int, int, int, float]]) -> None:
        out = self.output_dir / cls
        out.mkdir(parents=True, exist_ok=True)
        compression = self.options.get("compression")
        kwargs = (
            {"compression": compression}
            if compression and compression != "uncompressed"
            else {}
        )
        df = pd.DataFrame(rows, columns=["stage", "block", "uid", "value"])
        write_parquet(df, out / f"{ECO_FLOW_TABLE}.parquet", **kwargs)


def apply_eco_flows(
    planning: dict[str, Any],
    manqeco_parser: Any,
    options: Mapping[str, Any],
    fail_cost: Callable[[], float],
    reservoir_bounds: Optional[Callable[[str], Optional[tuple[float, float]]]] = None,
    reach: Optional[EcoReachData] = None,
) -> list[dict[str, Any]]:
    """Entry point from ``GTOptWriter.to_json`` (no-op without the file)."""
    if manqeco_parser is None:
        return []
    return EcoFlowWriter(
        planning,
        list(manqeco_parser.eco_flows),
        options,
        fail_cost,
        reservoir_bounds,
        reach,
    ).run()
