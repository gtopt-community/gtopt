# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Ecological / minimum river flows of a PLEXOS case (``--eco-flow-mode``).

PLEXOS writes the ecological flows of the CEN PCP bundles in two ways:

* flow arcs: ``Caudal_Eco_*`` waterways (``Caudal_Eco_Ralco``: RALCO ->
  PALMUCHO, 27.1 m³/s) and the ``Min Flow`` of a river arc (``B_Maule``,
  ``B_M_Isla``).  The converter writes them as a per-block ``fmin``
  (pinned ``fmax`` on ``Caudal_Eco_*``) with a soft ``fmin_fcost``.
* MW rows: ``<PLANT>eco`` constraints (``ANGOSTURAeco``: Σ gen + 0.43 ·
  spill >= 38.5 MW, i.e. a flow floor through the plant expressed in MW
  with the production factor as the coefficient of the spill arc).

The modes mirror ``plp2gtopt --eco-flow-mode`` (``eco_flow_writer.py``):

* ``plexos`` (default): the arcs and rows exactly as PLEXOS writes them
  (no change to the LP).
* ``hard``: ``flow >= Q_eco`` with no slack (``fmin_fcost`` dropped).
* ``cap``: hard ``flow >= min(Q_eco, Q)``, ``Q`` the same-stage natural
  inflow upstream of the arc (``Waterway.fmin_rule``, axis ``inflow``,
  identity segment, stage duration-weighted mean ``stage_mean``, capped at
  ``Q̂ = max_t Q_eco``; a pinned ``fmax`` keeps its per-block value, which
  the C++ rule also respects).  A dry hydrology carries a reduced floor
  instead of an infeasible one.  This is PLP's own capped ecological flow
  (``CEN65/src/plp-laja1.f:419``: ``MIN(CRieCantEcol, CauAflRucue)``).
* ``volume``: ``cap`` further limited by the storage of the reference
  reservoir (the arc's own, else the nearest upstream):
  ``B(V) = Q̂ · (V - Vmin) / (Vthr - Vmin)`` clamped to ``[0, Q̂]``,
  ``Vthr = Vmin + θ (Vmax - Vmin)`` (θ = ``--eco-flow-vol-threshold``,
  default 0.2).  A monolithic LP evaluates ``V`` once at build time from
  the case ``eini``, so the converter folds ``B(V_ini)`` into the cap.
* ``reach``: ``cap`` further capped by the water that can physically reach
  the arc with the topology as it is: a reservoir at (or with an unbounded
  path to) the arc's junction reaches it fully; otherwise ``R = Σ`` of the
  capacities of the bounded arcs (turbine ``capacity`` or ``pmax /
  production_factor``, waterway ``fmax``) entering the unbounded upstream
  set plus the smallest block inflow of the natural inflows inside it.

``<PLANT>eco`` MW rows: ``hard`` drops their penalty (they are hard when
PLEXOS gives none); ``cap`` / ``volume`` / ``reach`` cap their per-block
RHS at ``c · Q``, with ``c`` the MW/(m³/s) coefficient of the waterway
term of the row and ``Q`` the stage-mean natural inflow upstream of that
waterway's ``junction_a``.  Never any penalty slack on an eco floor.

``--eco-flow-source PLP_DIR`` additionally reads ``plpmanqeco.dat`` of a
PLP case: every entry whose central is a PLEXOS hydro plant (its
``<CENTRAL>_U<k>`` turbines) becomes a hard MW floor on the plant's
turbine generation for the PLP stage of the case
(``--eco-flow-source-stage``, default 1), unless PLEXOS already has a
``<CENTRAL>eco`` row.  A PLP case without the file is a no-op
(logged).
"""

from __future__ import annotations

import logging
import re
from collections import deque
from pathlib import Path
from typing import Any, Iterable, Mapping

logger = logging.getLogger(__name__)

ECO_FLOW_MODES = ("plexos", "hard", "cap", "volume", "reach")
DEFAULT_ECO_FLOW_MODE = "plexos"
DEFAULT_ECO_FLOW_VOL_THRESHOLD = 0.2

_ECO_UC_RE = re.compile(r"^(?P<stem>[A-Z][A-Za-z0-9_]*?)eco$")
_WW_TERM_RE = re.compile(
    r"(?P<coeff>[+-]?\s*\d+(?:\.\d+)?(?:[eE][+-]?\d+)?)\s*\*\s*"
    r'waterway\("(?P<ww>[^"]+)"\)\.flow'
)
_RHS_RE = re.compile(r">=\s*(?P<rhs>[+-]?\d+(?:\.\d+)?(?:[eE][+-]?\d+)?)\s*;?\s*$")


def _flat(value: Any) -> list[float]:
    """All numbers of a scalar / nested-list schedule, in order."""
    if value is None:
        return []
    if isinstance(value, (int, float)):
        return [float(value)]
    if isinstance(value, list):
        out: list[float] = []
        for item in value:
            out.extend(_flat(item))
        return out
    return []


def _block_series(value: Any, n_blocks: int) -> list[float]:
    """Per-block series of a schedule (a scalar is repeated)."""
    vals = _flat(value)
    if not vals:
        return []
    if len(vals) == 1:
        return vals * n_blocks
    return vals[-n_blocks:] if len(vals) >= n_blocks else vals


class _Topology:
    """Upstream graph of the hydro system of a planning dict."""

    def __init__(self, system: Mapping[str, Any]) -> None:
        self.system = system
        self.gens = {g["name"]: g for g in system.get("generator_array", []) or []}
        # arcs: (from, to, capacity or None (unbounded), kind, name)
        self.arcs: list[tuple[str, str, float | None, str, str]] = []
        for w in system.get("waterway_array", []) or []:
            a, b = w.get("junction_a"), w.get("junction_b")
            if a is None or b is None:
                continue
            fmax = _flat(w.get("fmax"))
            cap = max(fmax) if fmax else None
            self.arcs.append((str(a), str(b), cap, "waterway", str(w["name"])))
        for t in system.get("turbine_array", []) or []:
            a, b = t.get("junction_a"), t.get("junction_b")
            if a is None or b is None:
                continue
            self.arcs.append(
                (str(a), str(b), self._turbine_cap(t), "turbine", str(t["name"]))
            )
        self.flows_at: dict[str, list[dict[str, Any]]] = {}
        for f in system.get("flow_array", []) or []:
            j = f.get("junction")
            if j is not None and (f.get("discharge") is not None):
                self.flows_at.setdefault(str(j), []).append(f)
        self.reservoir_at = {
            str(r["junction"]): r
            for r in system.get("reservoir_array", []) or []
            if r.get("junction") is not None
        }

    def _turbine_cap(self, turbine: Mapping[str, Any]) -> float | None:
        cap = turbine.get("capacity")
        if isinstance(cap, (int, float)):
            return float(cap)
        gen = self.gens.get(str(turbine.get("generator")))
        pf = turbine.get("production_factor")
        if gen is not None and isinstance(pf, (int, float)) and pf > 0:
            pmax = _flat(gen.get("pmax"))
            if pmax:
                return max(pmax) / float(pf)
        return None

    def upstream(self, junction: str, *, unbounded_only: bool = False) -> list[str]:
        """Junctions upstream of (and including) ``junction``, BFS order."""
        seen = {junction}
        order = [junction]
        queue = deque([junction])
        while queue:
            j = queue.popleft()
            for a, b, cap, _, _ in self.arcs:
                if b != j or a in seen:
                    continue
                if unbounded_only and cap is not None:
                    continue
                seen.add(a)
                order.append(a)
                queue.append(a)
        return order

    def natural_flows(self, junction: str) -> list[str]:
        """Names of the natural inflows upstream of ``junction``."""
        return [
            str(f["name"])
            for j in self.upstream(junction)
            for f in self.flows_at.get(j, [])
        ]

    def stage_mean_inflow(self, junction: str, durations: list[float]) -> float:
        """Duration-weighted mean of the summed upstream natural inflow."""
        total = 0.0
        n = len(durations)
        hours = sum(durations) or 1.0
        for j in self.upstream(junction):
            for f in self.flows_at.get(j, []):
                series = _block_series(f.get("discharge"), n)
                if len(series) == n:
                    total += sum(q * d for q, d in zip(series, durations)) / hours
                elif series:
                    total += sum(series) / len(series)
        return total

    def reference_reservoir(self, junction: str) -> dict[str, Any] | None:
        """The arc's own reservoir, else the nearest upstream one."""
        for j in self.upstream(junction):
            if j in self.reservoir_at:
                return dict(self.reservoir_at[j])
        return None

    def reach(self, junction: str, n_blocks: int) -> float | None:
        """Water that can reach ``junction`` [m³/s]; ``None`` = unlimited."""
        inner = set(self.upstream(junction, unbounded_only=True))
        if any(j in self.reservoir_at for j in inner):
            return None
        total = 0.0
        for a, b, cap, _, _ in self.arcs:
            if b in inner and a not in inner:
                total += cap or 0.0
        for j in inner:
            for f in self.flows_at.get(j, []):
                series = _block_series(f.get("discharge"), n_blocks)
                total += min(series) if series else 0.0
        return total


def _volume_factor(reservoir: Mapping[str, Any], theta: float) -> float:
    """``B(V_ini) / Q̂`` in [0, 1] (see the module docstring)."""
    vmin = (_flat(reservoir.get("emin")) or [0.0])[0]
    vmax = (_flat(reservoir.get("emax")) or [0.0])[0]
    v0 = (_flat(reservoir.get("eini")) or [vmax])[0]
    vthr = vmin + theta * (vmax - vmin)
    if vthr <= vmin:
        return 1.0
    return max(0.0, min(1.0, (v0 - vmin) / (vthr - vmin)))


def _is_eco_arc(w: Mapping[str, Any]) -> bool:
    """A ``Caudal_Eco_*`` arc or a soft ``Min Flow`` river arc."""
    name = str(w.get("name", ""))
    if name.startswith("Caudal_Eco"):
        return True
    return float(w.get("fmin_fcost") or 0.0) > 0.0 and bool(
        [v for v in _flat(w.get("fmin")) if v > 0.0]
    )


class EcoFlowApplier:
    """Applies one ``--eco-flow-mode`` to a planning dict (in place)."""

    def __init__(self, planning: dict[str, Any], options: Mapping[str, Any]) -> None:
        self.planning = planning
        self.mode = str(options.get("eco_flow_mode") or DEFAULT_ECO_FLOW_MODE)
        if self.mode not in ECO_FLOW_MODES:
            raise ValueError(
                f"eco_flow_mode {self.mode!r}: expected one of {ECO_FLOW_MODES}"
            )
        raw = options.get("eco_flow_vol_threshold")
        self.theta = DEFAULT_ECO_FLOW_VOL_THRESHOLD if raw is None else float(raw)
        self.system = planning.setdefault("system", {})
        sim = planning.get("simulation", {}) or {}
        self.durations = [
            float(b.get("duration", 1.0)) for b in sim.get("block_array", []) or []
        ]
        self.topo = _Topology(self.system)
        self.report: dict[str, Any] = {"mode": self.mode, "arcs": {}, "rows": {}}

    # -- caps -----------------------------------------------------------
    def _extra_cap(self, junction: str) -> tuple[float | None, str]:
        """Volume / reach cap of a floor at ``junction`` (``None`` = none)."""
        if self.mode == "volume":
            res = self.topo.reference_reservoir(junction)
            if res is None:
                return None, "no reservoir upstream"
            return _volume_factor(res, self.theta), f"B(V_ini) of {res['name']}"
        if self.mode == "reach":
            r = self.topo.reach(junction, len(self.durations))
            return r, "reach" if r is not None else "reservoir reaches it"
        return None, ""

    # -- arcs -------------------------------------------------------------
    def _apply_arc(self, w: dict[str, Any]) -> None:
        name = str(w["name"])
        n = len(self.durations)
        qeco = _block_series(w.get("fmin"), n) or _block_series(w.get("fmax"), n)
        if not qeco or max(qeco) <= 0.0:
            return
        w.pop("fmin_fcost", None)
        entry: dict[str, Any] = {"q_eco_max": max(qeco)}
        if self.mode == "hard":
            self.report["arcs"][name] = entry
            return
        junction = str(w["junction_a"])
        flows = self.topo.natural_flows(junction)
        if not flows:
            entry["note"] = "no natural inflow upstream: hard floor"
            self.report["arcs"][name] = entry
            return
        cap = max(qeco)
        extra, why = self._extra_cap(junction)
        if extra is not None:
            cap = min(cap, cap * extra if self.mode == "volume" else extra)
            entry["extra_cap"] = why
        rule: dict[str, Any] = {
            "axis": "inflow",
            "flows": flows,
            "aggregate": "stage_mean",
            "segments": [{"volume": 0.0, "slope": 1.0, "constant": 0.0}],
            "cap": cap,
        }
        w["fmin_rule"] = rule
        entry.update({"flows": flows, "cap": cap})
        self.report["arcs"][name] = entry

    # -- MW rows ------------------------------------------------------------
    def _row_cap(self, uc: Mapping[str, Any]) -> tuple[float, str] | None:
        """``c · Q`` [MW] of an eco row (``None`` without a waterway term)."""
        m = _WW_TERM_RE.search(str(uc.get("expression", "")))
        if m is None:
            return None
        coeff = float(m["coeff"].replace(" ", ""))
        ww = next(
            (
                w
                for w in self.system.get("waterway_array", []) or []
                if w.get("name") == m["ww"]
            ),
            None,
        )
        if ww is None or coeff <= 0.0:
            return None
        junction = str(ww["junction_a"])
        q = self.topo.stage_mean_inflow(junction, self.durations)
        extra, why = self._extra_cap(junction)
        if extra is not None:
            q = q * extra if self.mode == "volume" else min(q, extra)
        return coeff * q, why or "natural inflow"

    def _apply_row(self, uc: dict[str, Any]) -> None:
        name = str(uc["name"])
        if not _ECO_UC_RE.match(name) or ">=" not in str(uc.get("expression", "")):
            return
        uc.pop("penalty", None)
        entry: dict[str, Any] = {}
        if self.mode != "hard":
            capped = self._row_cap(uc)
            m = _RHS_RE.search(str(uc["expression"]))
            if capped is not None and m is not None:
                rhs = float(m["rhs"])
                cap_mw, why = capped
                profile = _flat(uc.get("rhs"))
                if profile and cap_mw < max(profile):
                    uc["rhs"] = [[min(v, cap_mw) for v in profile]]
                    entry["rhs_cap_mw"] = cap_mw
                elif not profile and cap_mw < rhs:
                    expr = str(uc["expression"])
                    uc["expression"] = (
                        expr[: m.start("rhs")] + f"{cap_mw:.6g}" + expr[m.end("rhs") :]
                    )
                    entry["rhs_cap_mw"] = cap_mw
                entry["why"] = why
        self.report["rows"][name] = entry

    def apply(self) -> dict[str, Any]:
        """Run the mode; returns the report."""
        if self.mode == "plexos":
            return self.report
        for w in self.system.get("waterway_array", []) or []:
            if _is_eco_arc(w):
                self._apply_arc(w)
        for uc in self.system.get("user_constraint_array", []) or []:
            self._apply_row(uc)
        logger.info(
            "eco-flow-mode=%s: %d eco arc(s) %s, %d MW eco row(s) %s",
            self.mode,
            len(self.report["arcs"]),
            sorted(self.report["arcs"]),
            len(self.report["rows"]),
            sorted(self.report["rows"]),
        )
        return self.report


def _plp_manqeco_rows(
    planning: dict[str, Any], source: Path, stage: int = 1
) -> list[dict[str, Any]]:
    """``plpmanqeco.dat`` entries of a PLP case as MW floor rows.

    ``stage`` is the PLP stage of the case (the monthly PLP starts at the
    month of the PCP date, so stage 1 by default).  The floor is the
    plant's turbine generation >= ``production_factor · QMin`` [MW]: the
    spill does not serve it (a conservative form; the PLEXOS ``eco`` rows
    add their own spill term).
    """
    path = source / "plpmanqeco.dat"
    if not path.is_file():
        logger.info("eco-flow-source: %s has no plpmanqeco.dat (no-op)", source)
        return []
    from plp2gtopt.manqeco_parser import ManqecoParser  # noqa: PLC0415

    parser = ManqecoParser(path)
    parser.parse()
    system = planning.get("system", {})
    turbines: dict[str, list[dict[str, Any]]] = {}
    for t in system.get("turbine_array", []) or []:
        gen = str(t.get("generator", ""))
        plant = re.sub(r"_U\d+$", "", gen)
        turbines.setdefault(plant, []).append(t)
    rows: list[dict[str, Any]] = []
    for entry in parser.get_all():
        central = str(entry["name"])
        units = turbines.get(central, [])
        qmin = {
            int(st): float(q)
            for st, q in zip(list(entry["stage"]), list(entry["qmin"]))
        }.get(stage, 0.0)
        if not units or qmin <= 0.0:
            logger.info(
                "eco-flow-source: '%s' skipped (%s)",
                central,
                "no PLEXOS turbine" if not units else f"no minimum in stage {stage}",
            )
            continue
        terms = [f'generator("{t["generator"]}").generation' for t in units]
        pf = float(units[0].get("production_factor") or 1.0)
        rows.append(
            {
                "name": f"{central}eco",
                "expression": " + ".join(terms) + f" >= {pf * qmin:g}",
                "description": (
                    f"plpmanqeco.dat minimum flow of {central}, PLP stage "
                    f"{stage}: {qmin:g} m3/s x {pf:g} MW/(m3/s) [MW] "
                    "(--eco-flow-source)"
                ),
            }
        )
    return rows


def apply_eco_flow_mode(
    planning: dict[str, Any], options: Mapping[str, Any]
) -> dict[str, Any]:
    """Entry point of the converter (no-op under the default ``plexos``)."""
    source = options.get("eco_flow_source")
    if source:
        system = planning.setdefault("system", {})
        existing = {
            str(u.get("name")) for u in system.get("user_constraint_array", []) or []
        }
        extra = [
            r
            for r in _plp_manqeco_rows(
                planning,
                Path(source),
                int(options.get("eco_flow_source_stage") or 1),
            )
            if r["name"] not in existing
        ]
        if extra:
            arr = system.setdefault("user_constraint_array", [])
            next_uid = 1 + max((int(u.get("uid", 0)) for u in arr), default=0)
            for i, row in enumerate(extra):
                arr.append({"uid": next_uid + i, **row})
    return EcoFlowApplier(planning, options).apply()


def eco_arc_names(system: Mapping[str, Any]) -> Iterable[str]:
    """Names of the arcs the modes act on (tests, reports)."""
    return [
        str(w["name"]) for w in system.get("waterway_array", []) or [] if _is_eco_arc(w)
    ]


__all__ = [
    "DEFAULT_ECO_FLOW_MODE",
    "DEFAULT_ECO_FLOW_VOL_THRESHOLD",
    "ECO_FLOW_MODES",
    "EcoFlowApplier",
    "apply_eco_flow_mode",
    "eco_arc_names",
]
