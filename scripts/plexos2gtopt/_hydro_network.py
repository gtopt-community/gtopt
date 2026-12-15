# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The packaged hydro network tables on a PLEXOS conversion.

plexos2gtopt reads the same tables as plp2gtopt
(:mod:`gtopt_shared.hydro_network`), through the name map
``plexos_hydro_map.csv`` (PLEXOS object <-> PLP central <-> table key):

Always (data only, the LP does not change)
    * **travel times**: each row of ``water_travel_times.csv`` is
      translated to the PLEXOS element that carries the same water
      (``turbined:<plant>`` -> the plant's ``turbine_<unit>``; a PLP
      waterway / spill / filtration -> the PLEXOS waterway the map names)
      and written by :func:`gtopt_shared.water_travel.
      apply_travel_time_table`.  gtopt uses them only with
      ``model_options.use_water_travel_time = true``.
    * **regulation ponds**: ``Turbine.regulation_*`` on the turbines of
      the plants of ``regulation_ponds.csv``.  A turbine whose intake is a
      PLEXOS Storage gets none (the storage is the pond: never two
      storages on one junction); its volume is compared and reported.
      gtopt builds a pond only with ``model_options.regulation_ponds =
      cyclic``.

``--hydro-network plp-corrected`` (opt-in, changes the network)
    Projects the PLEXOS run-of-river plants (Generators with a declared
    ``pmax`` profile and no water balance) onto the corrected PLP network:

    * a plant that is in a chain of the network (PLP ``ser_hid`` or a
      ``topology_override.csv`` series row), has a regulation pond or is
      fed by a PLEXOS waterway becomes a water turbine: junction
      ``<plant>``, inflow ``pmax / real_pf`` [m³/s] (**generation-derived**:
      the declared program, not a natural inflow), ``Turbine`` with the
      real production factor, ``Generator.pmax`` lifted to the nameplate
      (the water now limits it);
    * chain U -> D: U's turbine and a spill waterway ``<U>_ver_override``
      end at D (a projected plant or a PLEXOS junction);
    * a plant fed by a PLEXOS waterway (Cipreses / El Toro filtrations,
      Ralco ecological flow) is put ON that waterway, no own inflow;
    * inflows: the subtract-or-route rule of plp2gtopt: D's series loses
      U's original series only when D's is a total one (``D >= U`` in at
      least ``--topology-subtract-min-share`` of the periods).  The
      generation-derived series carry each plant's own daily shaping, so
      the test and the subtraction work on **daily volumes** by default
      (``--hydro-subtract-basis day``: D keeps its shape, scaled by
      ``1 - U_day / D_day``); ``block`` is the plp2gtopt per-block rule;
    * a PLEXOS storage that is one of our ponds (Machicura, Polcura,
      Angostura) keeps ONE storage; its band is set to our validated
      volume (logged and reported).

    Every decision is reported in ``<output_dir>/hydro_network_report.json``.
"""

from __future__ import annotations

import csv
import json
import logging
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np

from gtopt_shared.committed_csv import open_csv_text
from gtopt_shared.hydro_network import (
    DEFAULT_PLEXOS_HYDRO_MAP,
    DEFAULT_REGULATION_HOURS,
    DEFAULT_REGULATION_PONDS_TABLE,
    DEFAULT_SUBTRACT_MIN_SHARE,
    DEFAULT_TOPOLOGY_OVERRIDE_TABLE,
    DEFAULT_TRAVEL_TIME_TABLE,
    REGULATION_DEFAULT_SCOPES,
    PondEntry,
    load_regulation_ponds,
    load_topology_override,
    pond_junctions,
    regulation_hours,
    regulation_volume_of,
    resolve_table,
    series_stats,
    turbine_intake,
)
from gtopt_shared.water_travel import (
    TravelTimeEntry,
    apply_travel_time_table,
    is_seepage_name,
    load_travel_time_table,
)

_logger = logging.getLogger(__name__)

HYDRO_NETWORK_MODES = ("plexos", "plp-corrected")
SUBTRACT_BASES = ("day", "block")
DERIVED_SUBTRACT_RULES = ("total", "share")
REPORT_NAME = "hydro_network_report.json"
#: ``--storage-band``: the band of a PLEXOS storage that is one of our
#: ponds: ``network`` (default, the validated volume) or ``plexos``.
STORAGE_BAND_MODES = ("network", "plexos")
STORAGE_BAND_NOTE = (
    "PLEXOS band = proxy for unmodelled irrigation rules; replaced by "
    "explicit agreements"
)
#: ``--initial-transit-flow``: ``steady`` (default: a delayed link starts
#: with the upstream plant's first-block flow in transit) or ``none``.
INITIAL_TRANSIT_MODES = ("steady", "none")
#: m³/s during one hour -> hm³.
_M3S_H_TO_HM3 = 3600.0 / 1.0e6
#: gtopt's default Reservoir ``flow_conversion_rate`` (hm³ per m³/s·h).
_DEFAULT_FCR = 0.0036
_JUNCTION_ROLES = ("reservoir", "reservoir_pond", "plant_intake", "plp_node")


# ---------------------------------------------------------------------------
# Name map
# ---------------------------------------------------------------------------


def _opt_float(text: str | None) -> float | None:
    text = (text or "").strip()
    return float(text) if text else None


@dataclass(frozen=True)
class MapRow:
    """One row of ``plexos_hydro_map.csv``."""

    plexos_class: str
    plexos_object: str
    plant: str = ""
    role: str = ""
    match: str = ""
    travel_key: str = ""
    on_waterway: str = ""
    plp_downstream: str = ""
    plp_path: str = ""
    real_pf: float | None = None
    qmax: float | None = None
    note: str = ""


@dataclass
class HydroMap:
    """PLEXOS object <-> PLP central <-> table key lookups."""

    rows: list[MapRow]
    gen_plant: dict[str, str] = field(default_factory=dict)
    gen_row: dict[str, MapRow] = field(default_factory=dict)
    plant_junction: dict[str, str] = field(default_factory=dict)
    pond_storage: dict[str, str] = field(default_factory=dict)
    travel_waterways: dict[str, list[str]] = field(default_factory=dict)

    def __post_init__(self) -> None:
        for row in self.rows:
            if row.plexos_class == "generator" and row.plant:
                self.gen_plant[row.plexos_object] = row.plant
                self.gen_row[row.plexos_object] = row
            elif row.plexos_class in ("storage", "junction") and row.plant:
                if row.role in _JUNCTION_ROLES:
                    self.plant_junction.setdefault(row.plant, row.plexos_object)
                if row.role == "reservoir_pond":
                    self.pond_storage[row.plant] = row.plexos_object
            elif row.plexos_class == "waterway" and row.travel_key:
                self.travel_waterways.setdefault(row.travel_key, []).append(
                    row.plexos_object
                )

    def plant_row(self, plant: str) -> MapRow | None:
        """First generator row of ``plant``."""
        for row in self.gen_row.values():
            if row.plant == plant:
                return row
        return None

    def unmapped(self) -> list[str]:
        """PLEXOS hydro generators with no PLP central."""
        return [
            r.plexos_object
            for r in self.rows
            if r.plexos_class == "generator" and not r.plant
        ]


_MAP_CLASSES = ("generator", "storage", "junction", "waterway")


def load_hydro_map(path: str | Path) -> HydroMap:
    """Read the map CSV; ``ValueError`` on a malformed row."""
    rows: list[MapRow] = []
    with open_csv_text(path) as fh:
        reader = csv.DictReader(fh)
        missing = {"plexos_class", "plexos_object", "plant"} - set(
            reader.fieldnames or ()
        )
        if missing:
            raise ValueError(f"{path}: missing column(s) {sorted(missing)}")
        seen: set[tuple[str, str]] = set()
        for lineno, raw in enumerate(reader, start=2):
            r = {k: (v or "").strip() for k, v in raw.items() if k}
            cls, obj = r.get("plexos_class", ""), r.get("plexos_object", "")
            if not cls and not obj:
                continue
            if cls not in _MAP_CLASSES or not obj or (cls, obj) in seen:
                raise ValueError(f"{path}:{lineno}: bad or duplicate row {cls}/{obj}")
            seen.add((cls, obj))
            pf = _opt_float(r.get("real_pf"))
            if pf is not None and pf <= 0.0:
                raise ValueError(f"{path}:{lineno}: real_pf {pf} <= 0 for {obj}")
            rows.append(
                MapRow(
                    plexos_class=cls,
                    plexos_object=obj,
                    plant=r.get("plant", ""),
                    role=r.get("role", ""),
                    match=r.get("match", ""),
                    travel_key=r.get("travel_key", ""),
                    on_waterway=r.get("on_waterway", ""),
                    plp_downstream=r.get("plp_downstream", ""),
                    plp_path=r.get("plp_path", ""),
                    real_pf=pf,
                    qmax=_opt_float(r.get("qmax_m3s")),
                    note=r.get("note", ""),
                )
            )
    return HydroMap(rows)


def mapping_coverage(hmap: HydroMap, system: dict[str, Any]) -> dict[str, Any]:
    """Which hydro objects of this case the map covers."""
    turbine_gens = {t.get("generator") for t in system.get("turbine_array", [])}
    hydro = [
        g.get("name")
        for g in system.get("generator_array", [])
        if "hydro" in str(g.get("type")) or g.get("name") in turbine_gens
    ]
    known = {r.plexos_object for r in hmap.rows if r.plexos_class == "generator"}
    storages = [r.get("name") for r in system.get("reservoir_array", [])]
    waterways = [w.get("name") for w in system.get("waterway_array", [])]
    map_st = {r.plexos_object for r in hmap.rows if r.plexos_class == "storage"}
    map_ww = {r.plexos_object for r in hmap.rows if r.plexos_class == "waterway"}
    return {
        "hydro_generators": len(hydro),
        "generators_mapped": sum(1 for g in hydro if g in hmap.gen_plant),
        "generators_unmapped": sorted(str(g) for g in hydro if g not in hmap.gen_plant),
        "generators_not_in_map": sorted(str(g) for g in hydro if g not in known),
        "storages": len(storages),
        "storages_not_in_map": sorted(str(s) for s in storages if s not in map_st),
        "waterways": len(waterways),
        "waterways_not_in_map": sorted(str(w) for w in waterways if w not in map_ww),
    }


# ---------------------------------------------------------------------------
# Travel times
# ---------------------------------------------------------------------------


def translate_travel_table(
    table: dict[tuple[str, str], TravelTimeEntry],
    hmap: HydroMap,
    system: dict[str, Any],
) -> tuple[dict[tuple[str, str], TravelTimeEntry], list[str]]:
    """Re-key the PLP travel-time table onto the PLEXOS elements.

    ``turbined:<plant>`` -> ``turbined:<turbine>`` for every turbine whose
    generator maps to the plant; other links -> ``waterway:<name>`` of the
    PLEXOS waterways whose ``travel_key`` is ``<link>:<element>``;
    ``spill:<plant>`` also reaches a projected ``<plant>_ver_override``.
    Returns the PLEXOS table and the PLP keys with no PLEXOS element.
    """
    by_plant: dict[str, list[str]] = {}
    for tur in system.get("turbine_array", []):
        plant = hmap.gen_plant.get(str(tur.get("generator")))
        if plant:
            by_plant.setdefault(plant, []).append(str(tur.get("name")))
    ww_names = {w.get("name") for w in system.get("waterway_array", [])}
    out: dict[tuple[str, str], TravelTimeEntry] = {}
    unmatched: list[str] = []
    for (link, element), entry in table.items():
        targets: list[tuple[str, str]] = []
        if link == "turbined":
            targets = [("turbined", t) for t in by_plant.get(element, [])]
        else:
            targets = [
                ("waterway", w)
                for w in hmap.travel_waterways.get(f"{link}:{element}", [])
                if w in ww_names
            ]
            if link == "spill" and f"{element}_ver_override" in ww_names:
                targets.append(("waterway", f"{element}_ver_override"))
        if not targets:
            unmatched.append(f"{link}:{element}")
        for key in targets:
            out[key] = entry
    return out, unmatched


# ---------------------------------------------------------------------------
# Series helpers (inline [[...]] matrices of the PLEXOS writer)
# ---------------------------------------------------------------------------


class _Blocks:
    """Block layout: durations, stage split and day index."""

    def __init__(self, planning: dict[str, Any]) -> None:
        sim = planning.get("simulation", {})
        self.dur = np.array(
            [float(b.get("duration", 1.0)) for b in sim.get("block_array", [])]
        )
        stages = sim.get("stage_array", []) or [
            {"first_block": 0, "count_block": len(self.dur)}
        ]
        self.stage_counts = [int(s.get("count_block", 0)) for s in stages]
        scen = sim.get("scenario_array", []) or [{"probability_factor": 1.0}]
        prob = np.array([float(s.get("probability_factor", 1.0)) for s in scen])
        self.prob = prob / prob.sum() if prob.sum() > 0 else prob
        start = np.concatenate([[0.0], np.cumsum(self.dur)[:-1]])
        self.day = (start // 24.0).astype(int)
        self.n = len(self.dur)

    def stage_split(self, flat: np.ndarray) -> list[list[float]]:
        """Flat block vector -> ``[[stage blocks] ...]``."""
        out: list[list[float]] = []
        pos = 0
        for count in self.stage_counts:
            out.append([float(v) for v in flat[pos : pos + count]])
            pos += count
        return out

    def gen_profile(self, value: Any) -> np.ndarray | None:
        """``Generator.pmax`` (scalar or ``[[stage]]``) -> block vector."""
        if isinstance(value, (int, float)):
            return np.full(self.n, float(value))
        if isinstance(value, list):
            flat = np.array([float(v) for stage in value for v in stage], dtype=float)
            return flat if flat.size == self.n else None
        return None

    def flow_matrix(self, value: Any) -> np.ndarray | None:
        """``Flow.discharge`` (scalar or ``[[[...]]]``) -> (scenario, block)."""
        n_scen = len(self.prob)
        if isinstance(value, (int, float)):
            return np.full((n_scen, self.n), float(value))
        if isinstance(value, list) and value and isinstance(value[0], list):
            rows = [[float(v) for stage in scen for v in stage] for scen in value]
            arr = np.array(rows, dtype=float)
            if arr.shape[1] != self.n:
                return None
            if arr.shape[0] == 1 and n_scen > 1:
                arr = np.repeat(arr, n_scen, axis=0)
            return arr
        return None

    def to_profile(self, vec: np.ndarray) -> list[list[float]]:
        """Block vector -> ``Generator.pmax`` ``[[stage]]``."""
        return self.stage_split(vec)

    def to_flow(self, arr: np.ndarray) -> list[list[list[float]]]:
        """(scenario, block) -> ``[[[...]]]``."""
        return [self.stage_split(row) for row in arr]

    def volume(self, arr: np.ndarray | None) -> float:
        """Expected volume [hm³] of a (scenario, block) m³/s matrix."""
        if arr is None:
            return 0.0
        per_scen = arr @ (self.dur * _M3S_H_TO_HM3)
        return float(np.dot(self.prob, per_scen))

    def daily(self, arr: np.ndarray) -> np.ndarray:
        """(scenario, block) m³/s -> (scenario, day) hm³."""
        n_day = int(self.day.max()) + 1 if self.n else 0
        out = np.zeros((arr.shape[0], n_day))
        vol = arr * (self.dur * _M3S_H_TO_HM3)
        for d in range(n_day):
            out[:, d] = vol[:, self.day == d].sum(axis=1)
        return out


# ---------------------------------------------------------------------------
# Projection onto the corrected network
# ---------------------------------------------------------------------------


@dataclass
class _Plant:
    """A run-of-river plant being projected."""

    plant: str
    generator: dict[str, Any]
    pf: float
    profile: np.ndarray
    junction: str = ""
    target: str | None = None  # junction name of the downstream
    on_waterway: str = ""
    flow: dict[str, Any] | None = None
    original: np.ndarray | None = None  # derived inflow, before subtraction


class _Projection:  # pylint: disable=too-many-instance-attributes
    """Mutates one planning: see the module docstring."""

    def __init__(
        self,
        planning: dict[str, Any],
        hmap: HydroMap,
        options: dict[str, Any],
        nameplates: dict[str, float] | None,
        ponds: dict[str, PondEntry],
    ) -> None:
        self.planning = planning
        self.system = planning.setdefault("system", {})
        for key in ("junction_array", "waterway_array", "turbine_array", "flow_array"):
            self.system.setdefault(key, [])
        self.hmap = hmap
        self.options = options
        self.nameplates = nameplates or {}
        self.ponds = ponds
        self.blocks = _Blocks(planning)
        self.report: dict[str, Any] = {
            "projected": [],
            "edges": [],
            "skipped": [],
            "unchanged": 0,
            "inflow_edits": [],
            "storage_bands": [],
        }
        self.gens = {g.get("name"): g for g in self.system.get("generator_array", [])}
        self.turbine_gens = {t.get("generator") for t in self.system["turbine_array"]}
        self.junctions = {j.get("name"): j for j in self.system["junction_array"]}
        self.waterways = {w.get("name"): w for w in self.system["waterway_array"]}
        self.plants: dict[str, _Plant] = {}

    # -- helpers -------------------------------------------------------------

    def _uid(self, key: str) -> int:
        uids = [
            int(e["uid"])
            for e in self.system[key]
            if str(e.get("uid", "")).lstrip("-").isdigit()
        ]
        return max(uids, default=0) + 1

    def _skip(self, item: str, reason: str) -> None:
        self.report["skipped"].append({"item": item, "reason": reason})
        _logger.info("hydro network: skipped %s: %s", item, reason)

    def _ror_generators(self) -> dict[str, str]:
        """``{plant: generator}`` of the PLEXOS run-of-river plants."""
        out: dict[str, str] = {}
        for gen, plant in self.hmap.gen_plant.items():
            if gen not in self.gens or gen in self.turbine_gens:
                continue
            if self.hmap.gen_row[gen].role == "plexos_turbine":
                continue
            if plant in out:
                self._skip(plant, f"several generators ({out[plant]}, {gen})")
                out[plant] = ""
                continue
            out[plant] = gen
        return {p: g for p, g in out.items() if g}

    def _flows_at(self, junction: str) -> list[dict[str, Any]]:
        return [f for f in self.system["flow_array"] if f.get("junction") == junction]

    # -- edges ---------------------------------------------------------------

    def _edges(
        self, ror: dict[str, str]
    ) -> list[tuple[str, str, str, bool | None, str]]:
        """``(U, T, source, subtract, note)``: T a plant or PLP node name.
        ``subtract`` None = decide by the rule, False = route only."""
        edges: dict[str, tuple[str, str, str, bool | None, str]] = {}
        for plant in ror:
            row = self.hmap.plant_row(plant)
            if row is not None and row.plp_downstream and not row.on_waterway:
                note = row.plp_path
                if "unverified" in row.note.lower():
                    note = f"{note}; {row.note}"
                edges[plant] = (plant, row.plp_downstream, "plp", None, note)
        path, _ = resolve_table(
            self.options.get("topology_override") or "default",
            DEFAULT_TOPOLOGY_OVERRIDE_TABLE,
        )
        rows = load_topology_override(path) if path is not None else []
        for orow in rows:
            if not orow.apply:
                continue
            if orow.kind == "insert":
                self._skip(
                    orow.label(),
                    f"canal {orow.canal_from or orow.waterway} -> {orow.canal_to} "
                    "is not modelled in PLEXOS",
                )
                continue
            subtract = None if orow.subtract_inflow else False
            edges[orow.plant] = (
                orow.plant,
                orow.downstream,
                "override",
                subtract,
                orow.verdict,
            )
        return list(edges.values())

    def _resolve(self, target: str, ror: dict[str, str]) -> tuple[str, str] | None:
        if target in ror:
            return "plant", target
        jname = self.hmap.plant_junction.get(target)
        if jname is None and target in self.junctions:
            jname = target
        if jname is not None and jname in self.junctions:
            return "junction", jname
        return None

    # -- build ---------------------------------------------------------------

    def _wants_pond(self, plant: str, default_hours: float) -> bool:
        entry = self.ponds.get(plant)
        if entry is None:
            return False
        if entry.applied_volume is not None:
            return True
        return default_hours > 0.0 and entry.pond_class == "assumed"

    def select(self, default_hours: float) -> list[tuple[str, Any, str, Any, str]]:
        """Choose the plants to project; returns the resolved edges."""
        ror = self._ror_generators()
        reasons: dict[str, set[str]] = {}
        resolved: list[tuple[str, Any, str, Any, str]] = []
        for up, target, source, subtract, note in self._edges(ror):
            label = f"{source}:{up}->{target}"
            if up not in ror:
                turbine_plant = any(
                    self.hmap.gen_plant.get(str(g)) == up for g in self.turbine_gens
                )
                self._skip(
                    label,
                    f"{up} is "
                    + (
                        "modelled by PLEXOS with water (turbine)"
                        if turbine_plant
                        else "not a PLEXOS run-of-river generator of this case"
                    ),
                )
                continue
            res = self._resolve(target, ror)
            if res is None:
                self._skip(label, f"{target} is not in the PLEXOS model")
                continue
            reasons.setdefault(up, set()).add("chain")
            if res[0] == "plant":
                reasons.setdefault(res[1], set()).add("chain")
            resolved.append((up, res, source, subtract, note))
        for plant in ror:
            row = self.hmap.plant_row(plant)
            if row is not None and row.on_waterway:
                if row.on_waterway in self.waterways:
                    reasons.setdefault(plant, set()).add("on_waterway")
                else:
                    self._skip(plant, f"waterway {row.on_waterway} absent")
            if self._wants_pond(plant, default_hours):
                reasons.setdefault(plant, set()).add("pond")
        # A projected plant needs its real production factor: drop the
        # plant, its edges, and the plants left with no reason.
        pf_of: dict[str, tuple[float, str]] = {}
        changed = True
        while changed:
            changed = False
            for plant in list(reasons):
                row = self.hmap.plant_row(plant)
                if row is None or row.real_pf is None:
                    self._skip(plant, "no real production factor in the map")
                    del reasons[plant]
                    changed = True
                else:
                    pf_of[plant] = (row.real_pf, row.on_waterway)
            kept = []
            for edge in resolved:
                up, res, source, _, _ = edge
                if up not in reasons or (res[0] == "plant" and res[1] not in reasons):
                    self._skip(
                        f"{source}:{up}->{res[1]}",
                        "an end has no real production factor",
                    )
                    changed = True
                    continue
                kept.append(edge)
            resolved = kept
            in_edges = {e[0] for e in resolved} | {
                e[1][1] for e in resolved if e[1][0] == "plant"
            }
            for plant in list(reasons):
                if reasons[plant] == {"chain"} and plant not in in_edges:
                    del reasons[plant]
                    changed = True
        for plant in reasons:
            gen = ror[plant]
            pf, on_ww = pf_of[plant]
            profile = self.blocks.gen_profile(self.gens[gen].get("pmax"))
            if profile is None:
                self._skip(plant, "pmax is not a scalar or [[stage]] profile")
                continue
            self.plants[plant] = _Plant(
                plant=plant,
                generator=self.gens[gen],
                pf=pf,
                profile=profile,
                on_waterway=on_ww if on_ww in self.waterways else "",
            )
        self.report["unchanged"] = len(ror) - len(self.plants)
        return [
            e
            for e in resolved
            if e[0] in self.plants and (e[1][0] != "plant" or e[1][1] in self.plants)
        ]

    def build(self, edges: list[tuple[str, Any, str, Any, str]]) -> None:
        """Junctions, inflows, turbines, spill waterways."""
        target_of = {up: res for up, res, *_ in edges}
        for p in self.plants.values():
            name = p.plant if p.plant not in self.junctions else f"hn_{p.plant}"
            p.junction = name
        for p in self.plants.values():
            res = target_of.get(p.plant)
            if res is not None:
                p.target = self.plants[res[1]].junction if res[0] == "plant" else res[1]
            if p.on_waterway:
                ww = self.waterways[p.on_waterway]
                old_end = ww.get("junction_b")
                ww["junction_b"] = p.junction
                p.target = old_end
            self._add_plant(p)

    def _add_plant(self, p: _Plant) -> None:
        gen = p.generator
        gname = str(gen.get("name"))
        junction: dict[str, Any] = {
            "uid": self._uid("junction_array"),
            "name": p.junction,
            "type": "junction",
        }
        if p.target is None:
            junction["drain"] = True
        junction["description"] = (
            f"hydro network projection: intake of {p.plant} "
            f"(PLEXOS Generator '{gname}')"
        )
        self.system["junction_array"].append(junction)
        self.junctions[p.junction] = junction
        derived = np.tile(p.profile / p.pf, (len(self.blocks.prob), 1))
        entry: dict[str, Any] = {
            "plant": p.plant,
            "generator": gname,
            "junction": p.junction,
            "real_pf": p.pf,
            "pmax_max_before": float(p.profile.max(initial=0.0)),
            "derived_inflow_hm3": self.blocks.volume(derived),
        }
        if p.on_waterway:
            entry["on_waterway"] = p.on_waterway
            entry["zeroed_hm3"] = entry["derived_inflow_hm3"]
        else:
            fname = f"inflow_{p.plant}"
            if any(f.get("name") == fname for f in self.system["flow_array"]):
                fname = f"hn_inflow_{p.plant}"
            flow = {
                "uid": self._uid("flow_array"),
                "name": fname,
                "junction": p.junction,
                "discharge": self.blocks.to_flow(derived),
                "type": "flow",
                "description": (
                    f"hydro network projection: generation-derived inflow of "
                    f"{p.plant} = PLEXOS pmax / real_pf [m3/s]"
                ),
            }
            self.system["flow_array"].append(flow)
            p.flow = flow
            p.original = derived
        turbine: dict[str, Any] = {
            "uid": self._uid("turbine_array"),
            "name": f"turbine_{gname}",
            "generator": gname,
            "junction_a": p.junction,
        }
        if p.target is not None:
            turbine["junction_b"] = p.target
        turbine["production_factor"] = p.pf
        turbine["type"] = "turbine"
        turbine["description"] = (
            f"hydro network projection: {p.plant} on the corrected PLP network"
        )
        self.system["turbine_array"].append(turbine)
        if p.target is not None:
            self.system["waterway_array"].append(
                {
                    "uid": self._uid("waterway_array"),
                    "name": f"{p.plant}_ver_override",
                    "junction_a": p.junction,
                    "junction_b": p.target,
                    "fmin": 0.0,
                    "type": "waterway",
                    "description": (
                        f"hydro network projection: spill of {p.plant} -> {p.target}"
                    ),
                }
            )
            entry["downstream"] = p.target
        # The projection changes the water path, not the capacity: the
        # declared PLEXOS pmax / availability profile stays the cap (clipped
        # at the nameplate), and bounds the turbine flow (the pond exchange
        # bound gtopt needs with a profile pmax).
        plate = float(self.nameplates.get(gname) or 0.0)
        capped = np.minimum(p.profile, plate) if plate > 0.0 else p.profile
        if plate > 0.0 and bool((p.profile > plate + 1e-9).any()):
            gen["pmax"] = self.blocks.to_profile(capped)
            entry["pmax_clipped_to_nameplate"] = plate
        peak = float(capped.max(initial=0.0))
        if peak > 0.0:
            turbine["capacity"] = peak / p.pf
            entry["turbine_capacity_m3s"] = turbine["capacity"]
        else:
            entry["note"] = "pmax 0 in every block (unavailable)"
        self.report["projected"].append(entry)

    # -- inflows ---------------------------------------------------------------

    def _periods(self, arr: np.ndarray, basis: str) -> np.ndarray:
        """(scenario, block) m³/s -> (scenario, period) hm³."""
        if basis == "day":
            return self.blocks.daily(arr)
        out: np.ndarray = arr * (self.blocks.dur * _M3S_H_TO_HM3)
        return out

    def _remove(
        self, current: np.ndarray, incoming: np.ndarray, basis: str
    ) -> np.ndarray:
        """``current`` minus the ``incoming`` period volumes, clipped at 0.

        ``day``: each day of ``current`` is scaled by ``1 - in_day / D_day``
        (D keeps its own shape); ``block``: ``max(D - U, 0)`` per block.
        """
        d_per = self._periods(current, basis)
        with np.errstate(divide="ignore", invalid="ignore"):
            factor = np.where(d_per > 0.0, 1.0 - incoming / d_per, 0.0)
        factor = np.clip(factor, 0.0, None)
        scale = factor[:, self.blocks.day] if basis == "day" else factor
        out: np.ndarray = current * scale
        return out

    def _topo_order(self, target_of: dict[str, tuple[str, str]]) -> list[str]:
        indeg = {p: 0 for p in self.plants}
        for res in target_of.values():
            if res[0] == "plant":
                indeg[res[1]] += 1
        order: list[str] = []
        ready = sorted(p for p, n in indeg.items() if n == 0)
        while ready:
            plant = ready.pop(0)
            order.append(plant)
            nxt = target_of.get(plant)
            if nxt is not None and nxt[0] == "plant":
                indeg[nxt[1]] -= 1
                if indeg[nxt[1]] == 0:
                    ready.append(nxt[1])
        if len(order) != len(self.plants):
            cyc = sorted(set(self.plants) - set(order))
            raise ValueError(f"hydro network: cycle among projected plants {cyc}")
        return order

    def subtract(  # pylint: disable=too-many-locals,too-many-branches,too-many-statements
        self, edges: list[tuple[str, Any, str, Any, str]]
    ) -> None:
        """Remove the routed upstream water from the downstream inflows.

        A projected plant's inflow is generation-derived: it is the water
        the plant turbines, so it already holds what arrives from upstream
        (a *total* series by construction).  With
        ``hydro_derived_subtract = total`` (default) the water arriving at
        a projected plant -- the upstream plants' ``max(own, arriving)``,
        so a plant that is unavailable (pmax 0) passes its arrivals on --
        is always removed from its series (clipped at 0, reported).  A
        PLEXOS junction keeps its natural inflow series, so the plp2gtopt
        share test decides there: subtract when ``D >= U`` in at least
        ``topology_subtract_min_share`` of the periods, else route only.
        ``hydro_derived_subtract = share`` applies the share test to the
        projected plants too.  An edge whose override row says
        ``subtract_inflow = false`` (a partial offtake: Eyzaguirre, Los
        Morros) is routed and never subtracted, under both rules.
        """
        raw = self.options.get("topology_subtract_min_share")
        min_share = DEFAULT_SUBTRACT_MIN_SHARE if raw is None else float(raw)
        if not 0.0 <= min_share <= 1.0:
            raise ValueError(f"topology_subtract_min_share {min_share} outside [0, 1]")
        basis = str(self.options.get("hydro_subtract_basis") or "day")
        if basis not in SUBTRACT_BASES:
            raise ValueError(
                f"hydro_subtract_basis {basis!r}: expected {SUBTRACT_BASES}"
            )
        rule = str(self.options.get("hydro_derived_subtract") or "total")
        if rule not in DERIVED_SUBTRACT_RULES:
            raise ValueError(
                f"hydro_derived_subtract {rule!r}: expected {DERIVED_SUBTRACT_RULES}"
            )
        self.report["subtract_rule"] = {
            "derived": rule,
            "basis": basis,
            "min_share": min_share,
        }
        target_of = {up: res for up, res, *_ in edges}
        edge_of = {up: (src, sub, note) for up, _, src, sub, note in edges}
        incoming: dict[str, np.ndarray] = {}
        arrivals: dict[str, list[str]] = {}

        def total(arr: np.ndarray) -> float:
            """Expected volume [hm³] of a (scenario, period) hm³ matrix."""
            return float(np.dot(self.blocks.prob, arr.sum(axis=1)))

        originals: dict[int, np.ndarray] = {}
        for plant in self._topo_order(target_of):
            p = self.plants[plant]
            arriving = incoming.get(plant)
            own = self._periods(p.original, basis) if p.original is not None else None
            if arriving is not None and p.flow is not None and own is not None:
                item: dict[str, Any] = {
                    "plant": plant,
                    "from": arrivals.get(plant, []),
                    "arriving_hm3": total(arriving),
                    "own_hm3": total(own),
                }
                stats = series_stats(own.ravel(), arriving.ravel())
                item.update(stats)
                share_ok = stats["share_d_ge_u"] >= min_share
                if rule == "share" and not share_ok:
                    item["decision"] = "route_only"
                else:
                    current = self.blocks.flow_matrix(p.flow["discharge"])
                    if current is not None:
                        new = self._remove(current, arriving, basis)
                        p.flow["discharge"] = self.blocks.to_flow(new)
                    item["decision"] = "subtract"
                    item["clipped_hm3"] = total(np.maximum(arriving - own, 0.0))
                self.report["inflow_edits"].append(item)
            # What leaves the plant towards its downstream.
            if p.on_waterway or own is None:
                outgoing = None  # PLEXOS waterway water: already in the balance
            elif arriving is None:
                outgoing = own
            else:
                outgoing = np.maximum(own, arriving)
            res = target_of.get(plant)
            if res is None:
                continue
            src, sub, note = edge_of[plant]
            pair: dict[str, Any] = {
                "upstream": plant,
                "downstream": res[1],
                "source": src,
                "note": note,
            }
            if "unverified" in (note or "").lower():
                pair["unverified"] = True
            if outgoing is None:
                pair["decision"] = "route_only"
                pair["why"] = "fed by a PLEXOS waterway: no new water"
            elif res[0] == "plant" and sub is False:
                pair["carried_hm3"] = total(outgoing)
                pair["decision"] = "route_only"
                pair["why"] = (
                    "override row: subtract_inflow = false (partial offtake: "
                    "the downstream series is its own)"
                )
            elif res[0] == "plant":
                incoming[res[1]] = (
                    incoming[res[1]] + outgoing if res[1] in incoming else outgoing
                )
                arrivals.setdefault(res[1], []).append(plant)
                pair["carried_hm3"] = total(outgoing)
                pair["decision"] = "carried"
                pair["why"] = "see inflow_edits of the downstream plant"
            else:
                flows = self._flows_at(res[1])
                pair["carried_hm3"] = total(outgoing)
                current = (
                    self.blocks.flow_matrix(flows[0].get("discharge"))
                    if flows
                    else None
                )
                if current is None:
                    pair["decision"] = "route_only"
                    pair["why"] = "PLEXOS junction without an inline inflow series"
                elif sub is False:
                    pair["decision"] = "route_only"
                    pair["why"] = "override row: subtract_inflow = false"
                else:
                    orig = originals.setdefault(id(flows[0]), current.copy())
                    d_per = self._periods(orig, basis)
                    stats = series_stats(d_per.ravel(), outgoing.ravel())
                    pair.update(stats)
                    if stats["share_d_ge_u"] < min_share:
                        pair["decision"] = "route_only"
                        pair["why"] = (
                            "incremental PLEXOS inflow (D >= U in "
                            f"{100 * stats['share_d_ge_u']:.0f} % of the periods)"
                        )
                    else:
                        new = self._remove(current, outgoing, basis)
                        flows[0]["discharge"] = self.blocks.to_flow(new)
                        pair["decision"] = "subtract"
                        pair["clipped_hm3"] = total(np.maximum(outgoing - d_per, 0.0))
            self.report["edges"].append(pair)

    # -- PLEXOS storages that are our ponds -----------------------------------

    def storage_bands(self) -> None:
        """Our validated pond volume wins over the PLEXOS storage band.

        PLEXOS narrows the band of these storages as a proxy for the
        irrigation rules it does not model; gtopt takes those from the
        agreement constraints, so the validated volume is the default.
        ``storage_band = plexos`` keeps the PLEXOS band (comparison runs).
        Both values are logged and reported.
        """
        band_mode = str(self.options.get("storage_band") or "network")
        if band_mode not in STORAGE_BAND_MODES:
            raise ValueError(
                f"storage_band {band_mode!r}: expected one of {STORAGE_BAND_MODES}"
            )
        reservoirs = {r.get("name"): r for r in self.system.get("reservoir_array", [])}
        for plant, storage in sorted(self.hmap.pond_storage.items()):
            entry = self.ponds.get(plant)
            rsv = reservoirs.get(storage)
            volume = entry.applied_volume if entry is not None else None
            if volume is None or rsv is None:
                continue
            emin, emax = rsv.get("emin"), rsv.get("emax")
            if not isinstance(emin, (int, float)) or not isinstance(emax, (int, float)):
                self._skip(storage, "band is a per-block profile: not changed")
                continue
            unit = _DEFAULT_FCR / float(rsv.get("flow_conversion_rate") or _DEFAULT_FCR)
            plexos_hm3 = (float(emax) - float(emin)) * unit
            new_emax = float(emin) + volume / unit
            item = {
                "storage": storage,
                "plant": plant,
                "plexos_band_hm3": plexos_hm3,
                "network_band_hm3": volume,
                "note": STORAGE_BAND_NOTE,
            }
            if band_mode == "plexos":
                item["action"] = "PLEXOS band kept (--storage-band plexos)"
                _logger.info(
                    "hydro network: %s band %.3f hm3 kept (PLEXOS; network "
                    "volume %.3f hm3, %s pond)",
                    storage,
                    plexos_hm3,
                    volume,
                    plant,
                )
            elif abs(plexos_hm3 - volume) > 1e-9:
                rsv["emax"] = new_emax
                for key in ("eini", "efin"):
                    val = rsv.get(key)
                    if isinstance(val, (int, float)):
                        rsv[key] = min(max(float(val), float(emin)), new_emax)
                item["action"] = "band set to the network volume"
                _logger.warning(
                    "hydro network: %s band %.3f hm3 (PLEXOS) -> %.3f hm3 (%s pond)",
                    storage,
                    plexos_hm3,
                    volume,
                    plant,
                )
            else:
                item["action"] = "agrees"
            self.report["storage_bands"].append(item)


# ---------------------------------------------------------------------------
# Regulation ponds on PLEXOS turbines
# ---------------------------------------------------------------------------


def _never_available(pmax: Any) -> bool:
    """True for a generator ``pmax`` that is 0 in every block.

    Such a turbine has no flow to bound a pond exchange (gtopt refuses to
    build the pond), and an unavailable plant regulates nothing.
    """
    if isinstance(pmax, (int, float)):
        return float(pmax) <= 0.0
    if isinstance(pmax, list):
        arr = np.asarray(pmax, dtype=float)
        return arr.size > 0 and bool((arr <= 0.0).all())
    return False


def apply_plexos_ponds(  # pylint: disable=too-many-locals,too-many-branches
    planning: dict[str, Any],
    ponds: dict[str, PondEntry],
    hmap: HydroMap,
    default_hours: float = 0.0,
    default_scope: str = "named",
    nameplates: dict[str, float] | None = None,
) -> dict[str, Any]:
    """``Turbine.regulation_*`` on the PLEXOS turbines of the pond plants.

    A turbine whose intake junction holds a Reservoir gets none: a PLEXOS
    Storage is already the pond (``plexos_storage`` when the map names it
    the plant's pond, else ``embalse``) -- never two storages on one
    junction.  A plant with several turbines is skipped (one pond per
    intake).  ``default_hours`` applies the owner rule (``H × Qmax``) to
    the ``assumed`` rows (``named``) or to every turbine without a pond
    row of no flexibility (``all``).
    """
    system = planning.get("system", {})
    stored = pond_junctions(system)
    ww_intake: dict[Any, Any] = {}
    for ww in system.get("waterway_array", []):
        ww_intake[ww.get("uid")] = ww.get("junction_a")
        ww_intake[ww.get("name")] = ww.get("junction_a")
    by_plant: dict[str, list[dict[str, Any]]] = {}
    for tur in system.get("turbine_array", []):
        plant = hmap.gen_plant.get(str(tur.get("generator")))
        if plant:
            by_plant.setdefault(plant, []).append(tur)
    out: dict[str, Any] = {
        "documented": [],
        "assumed": [],
        "plexos_storage": [],
        "skipped": [],
    }
    claimed: dict[Any, str] = {}
    plates = nameplates or {}
    gen_pmax = {g.get("name"): g.get("pmax") for g in system.get("generator_array", [])}
    for plant, turbines in sorted(by_plant.items()):
        entry = ponds.get(plant)
        documented = entry is not None and entry.applied_volume is not None
        assumed = (
            default_hours > 0.0
            and not documented
            and not (entry is not None and entry.no_flexibility)
            and (
                (entry is not None and entry.pond_class == "assumed")
                if default_scope == "named"
                else True
            )
        )
        if not (documented or assumed):
            continue
        if all(_never_available(gen_pmax.get(t.get("generator"))) for t in turbines):
            out["skipped"].append(
                {"plant": plant, "reason": "pmax 0 in every block (unavailable)"}
            )
            continue
        intakes = {turbine_intake(t, ww_intake) for t in turbines}
        reservoir = next((stored[i] for i in intakes if i in stored), None)
        if reservoir is not None:
            if documented:
                out["plexos_storage"].append(
                    {
                        "plant": plant,
                        "storage": reservoir,
                        "kind": (
                            "plexos_storage"
                            if hmap.pond_storage.get(plant) == reservoir
                            else "embalse"
                        ),
                    }
                )
            continue
        if len(turbines) > 1:
            out["skipped"].append({"plant": plant, "reason": "several turbines"})
            continue
        tur = turbines[0]
        intake = turbine_intake(tur, ww_intake)
        if intake is None:
            out["skipped"].append({"plant": plant, "reason": "turbine without intake"})
            continue
        if intake in claimed:
            raise ValueError(
                f"regulation ponds: {claimed[intake]!r} and {plant!r} resolve to "
                f"the same intake junction {intake!r}: the pond would be counted "
                "twice"
            )
        claimed[intake] = plant
        if documented and entry is not None:
            tur.update(entry.fields(1.0))
            out["documented"].append(plant)
            continue
        pf = tur.get("production_factor")
        row = hmap.plant_row(plant)
        qmax = row.qmax if row is not None else None
        if qmax is None and isinstance(pf, (int, float)) and pf > 0.0:
            plate = float(plates.get(str(tur.get("generator"))) or 0.0)
            qmax = plate / float(pf) if plate > 0.0 else None
        if qmax is None or qmax <= 0.0:
            out["skipped"].append({"plant": plant, "reason": "no Qmax"})
            continue
        volume = regulation_volume_of(default_hours, qmax)
        usable = entry.usable if entry is not None else None
        if usable is not None:
            volume = min(volume, usable)
        if volume <= 0.0:
            continue
        source = f"assumed_{default_hours:g}h"
        # gtopt checks regulation_hours against the turbine's own scalar
        # capacity (hours x capacity x 0.0036 = volume); the map / nameplate
        # Qmax above may differ from it, so the hours are stated against
        # that capacity whenever the turbine has one.
        cap = tur.get("capacity")
        hours_qmax = (
            float(cap)
            if isinstance(cap, (int, float)) and not isinstance(cap, bool) and cap > 0
            else qmax
        )
        tur.update(
            {
                "regulation_volume": volume,
                "regulation_hours": regulation_hours(volume, hours_qmax),
                "regulation_cycle": "daily",
                "regulation_source": entry.source(source) if entry else source,
            }
        )
        out["assumed"].append(plant)
    return out


def _first_value(value: Any) -> float | None:
    """First block of a scalar / ``[[stage]]`` / ``[[[scenario]]]`` field."""
    while isinstance(value, list):
        if not value:
            return None
        value = value[0]
    return float(value) if isinstance(value, (int, float)) else None


def seed_initial_transit(planning: dict[str, Any]) -> dict[str, Any]:
    """``initial_transit_flow`` on the delayed links that have none.

    Steady-channel assumption (an empty channel at t = 0 is unphysical):
    the water in transit is the upstream flow of the first block.

    * Turbine of a run-of-river / projected plant: the declared
      first-block generation / production factor (capped by
      ``capacity``).
    * Spill waterway (``Vert_*`` / ``<plant>_ver_override``): 0 (no
      spill in transit).
    * Other waterway: its fixed flow (``fmin == fmax``), else its ``fmin``
      when > 0.
    * A storage turbine (its intake is a Reservoir): the first-block flow
      is a decision, nothing is written (reported).

    Data only: used by gtopt with ``use_water_travel_time = true``.
    """
    system = planning.get("system", {})
    gens = {g.get("name"): g for g in system.get("generator_array", [])}
    stored = {r.get("junction") for r in system.get("reservoir_array", [])}
    out: dict[str, Any] = {"seeded": [], "unset": []}

    def delayed(elem: dict[str, Any]) -> bool:
        tt = elem.get("travel_time")
        return (
            isinstance(tt, (int, float))
            and tt > 0.0
            and elem.get("initial_transit_flow") is None
        )

    for tur in system.get("turbine_array", []):
        if not delayed(tur):
            continue
        name = tur.get("name")
        if tur.get("junction_a") in stored or tur.get("main_reservoir"):
            out["unset"].append(
                {"element": name, "reason": "storage turbine: flow is a decision"}
            )
            continue
        pf = tur.get("production_factor")
        first = _first_value(gens.get(tur.get("generator"), {}).get("pmax"))
        if first is None or not isinstance(pf, (int, float)) or pf <= 0.0:
            out["unset"].append(
                {"element": name, "reason": "no declared first-block generation"}
            )
            continue
        flow = max(first, 0.0) / float(pf)
        cap = tur.get("capacity")
        if isinstance(cap, (int, float)):
            flow = min(flow, float(cap))
        tur["initial_transit_flow"] = flow
        out["seeded"].append({"element": name, "flow_m3s": flow})
    for ww in system.get("waterway_array", []):
        if not delayed(ww):
            continue
        name = str(ww.get("name"))
        fmin, fmax = ww.get("fmin"), ww.get("fmax")
        seed: float | None
        if name.startswith("Vert_") or name.endswith("_ver_override"):
            seed = 0.0
        elif isinstance(fmin, (int, float)) and fmin == fmax:
            seed = float(fmin)
        elif isinstance(fmin, (int, float)) and fmin > 0.0:
            seed = float(fmin)
        else:
            seed = _first_value(fmin)
            seed = seed if seed is not None and seed > 0.0 else None
        if seed is None:
            out["unset"].append({"element": name, "reason": "no fixed or minimum flow"})
            continue
        ww["initial_transit_flow"] = seed
        out["seeded"].append({"element": name, "flow_m3s": seed})
    return out


# ---------------------------------------------------------------------------
# Entry point
# ---------------------------------------------------------------------------


def _model_option_flag(value: Any) -> bool | None:
    if value is None:
        return None
    if isinstance(value, bool):
        return value
    text = str(value).strip().lower()
    if text in ("on", "true", "1", "yes"):
        return True
    if text in ("off", "false", "0", "no"):
        return False
    raise ValueError(f"use_water_travel_time {value!r}: expected on / off")


def apply_plexos_hydro_network(  # pylint: disable=too-many-locals
    planning: dict[str, Any],
    options: dict[str, Any],
    nameplates: dict[str, float] | None = None,
) -> dict[str, Any]:
    """Travel times + ponds (always) and the opt-in projection.

    Returns the summary; with the projection on it is also written to
    ``<output_dir>/hydro_network_report.json``.
    """
    mode = str(options.get("hydro_network") or "plexos")
    if mode not in HYDRO_NETWORK_MODES:
        raise ValueError(f"hydro_network {mode!r}: expected {HYDRO_NETWORK_MODES}")
    system = planning.setdefault("system", {})
    map_path, _ = resolve_table(options.get("hydro_map"), DEFAULT_PLEXOS_HYDRO_MAP)
    summary: dict[str, Any] = {"mode": mode}
    if map_path is None:
        summary["map"] = "off"
        return summary
    hmap = load_hydro_map(map_path)
    summary["map"] = str(map_path)
    summary["coverage"] = mapping_coverage(hmap, system)
    summary["unmapped_in_map"] = hmap.unmapped()

    pond_path, pond_explicit = resolve_table(
        options.get("regulation_ponds_table"), DEFAULT_REGULATION_PONDS_TABLE
    )
    ponds = load_regulation_ponds(pond_path) if pond_path is not None else {}
    raw_hours = options.get("regulation_default_hours")
    hours = DEFAULT_REGULATION_HOURS if raw_hours is None else float(raw_hours)
    if pond_path is None:
        hours = 0.0
    scope = str(options.get("regulation_default_scope") or "named")
    if scope not in REGULATION_DEFAULT_SCOPES:
        raise ValueError(
            f"regulation_default_scope {scope!r}: expected {REGULATION_DEFAULT_SCOPES}"
        )

    projection = mode == "plp-corrected"
    if projection:
        proj = _Projection(planning, hmap, options, nameplates, ponds)
        edges = proj.select(hours)
        proj.build(edges)
        proj.subtract(edges)
        if pond_path is not None:
            proj.storage_bands()
        summary["projection"] = proj.report

    pond_junctions(system)  # never two Reservoirs on one junction

    tt_path, tt_explicit = resolve_table(
        options.get("travel_time_table"), DEFAULT_TRAVEL_TIME_TABLE
    )
    if tt_path is not None:
        table = load_travel_time_table(tt_path, include_proposed=projection)
        translated, unmatched = translate_travel_table(table, hmap, system)
        # Seepage / filtration has no lag (owner rule, every reservoir):
        # the filtration waterways stay instantaneous whatever the table says.
        seepage = {
            r.plexos_object
            for r in hmap.rows
            if r.plexos_class == "waterway" and r.role == "filtration"
        }
        no_lag = sorted(
            name
            for (kind, name) in list(translated)
            if kind == "waterway" and (name in seepage or is_seepage_name(name))
        )
        for name in no_lag:
            del translated[("waterway", name)]
        apply_travel_time_table(
            planning,
            translated,
            unmatched_level=logging.WARNING if tt_explicit else logging.DEBUG,
        )
        transit_mode = str(options.get("initial_transit_flow") or "steady")
        if transit_mode not in INITIAL_TRANSIT_MODES:
            raise ValueError(
                f"initial_transit_flow {transit_mode!r}: expected one of "
                f"{INITIAL_TRANSIT_MODES}"
            )
        if transit_mode == "steady":
            summary["initial_transit"] = seed_initial_transit(planning)
        delayed = sum(1 for e in translated.values() if e.delayed)
        summary["travel_times"] = {
            "table": str(tt_path),
            "rows": len(table),
            "plexos_links": len(translated),
            "delayed_links": delayed,
            "plp_rows_without_plexos_element": len(unmatched),
            "seepage_without_lag": no_lag,
        }
        _logger.info(
            "hydro network: travel times on %d PLEXOS link(s) (%d delayed) "
            "from %d table row(s)",
            len(translated),
            delayed,
            len(table),
        )
    if pond_path is not None:
        summary["regulation_ponds"] = apply_plexos_ponds(
            planning,
            ponds,
            hmap,
            default_hours=hours,
            default_scope=scope,
            nameplates=nameplates,
        )
        summary["regulation_ponds"]["table"] = str(pond_path)
        summary["regulation_ponds"]["explicit"] = pond_explicit

    flag = _model_option_flag(options.get("use_water_travel_time"))
    if flag is not None:
        model = planning.setdefault("options", {}).setdefault("model_options", {})
        model["use_water_travel_time"] = flag

    if projection:
        out_dir = options.get("output_dir")
        if out_dir is not None:
            target = Path(out_dir) / REPORT_NAME
            target.parent.mkdir(parents=True, exist_ok=True)
            with open(target, "w", encoding="utf-8") as fh:
                json.dump(summary, fh, indent=2)
                fh.write("\n")
        proj_rep = summary["projection"]
        _logger.info(
            "hydro network plp-corrected: %d plant(s) projected, %d edge(s), "
            "%d skipped item(s), %d run-of-river plant(s) unchanged",
            len(proj_rep["projected"]),
            len(proj_rep["edges"]),
            len(proj_rep["skipped"]),
            proj_rep["unchanged"],
        )
    return summary
