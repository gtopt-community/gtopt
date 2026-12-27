# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Laja / Maule irrigation agreements on a PLEXOS case (``--irrigation-source``).

The CEN PCP PLEXOS bundles carry the Laja and Maule irrigation only as
soft forced flows (``soft_Riego_RUCUE``, ``soft_Riego_NoGen_Colbun``).
``--irrigation-source PLP_DIR`` replaces them with the agreements
themselves, built by the SAME machinery plp2gtopt uses
(``gtopt_expand`` ``LajaAgreement`` / ``MauleAgreement`` driven by
``plp2gtopt._writer_hydro.HydroMixin``): clause logic from the agreement
texts, numeric values from the PLP case of the same date
(``plplajam.dat``, ``plpmaulen.dat``, ``plpextrac.dat``,
``plpaflce.dat``, ``plpblo.dat``, ``plpeta.dat``).

How it is wired:

1. **Offtakes.** The PLP district nodes become PLEXOS elements
   (``data/plexos_irrigation_map.csv``): a dead-end junction fed from its
   PLEXOS source junction (``RieCMNB`` from ``Post_Machicura`` …), or a
   ``<node>_irrigation_right`` FlowRight at the source junction for the
   series / carry nodes (``RieSur123SCDZ`` at Machicura, ``RIEGZACO``,
   ``RieSaltos`` -> ``LAJA_I``).  The district deliveries (the retiro
   FlowRights of the agreements) withdraw there: the demand of the
   offtake is the agreement constraints, nothing else.
2. **Agreements.** A *shadow* planning with the PLP names the expansion
   looks for (``turbine('ELTORO')``, ``waterway('LMAULE_gen')``,
   ``flow('B_Maule')``, the three reservoirs in hm³ …) is expanded with
   a one-stage stage parser (the PLP stage of the case, its month, the
   PCP horizon hours).
3. **Translation.** Every PLP reference of the generated rights and
   PAMPL is rewritten to the PLEXOS case: a multi-term flow (El Toro's
   three units, Los Condores + ``Ext_Maule``) goes through an accounting
   carrier FlowRight ``plp_ref_<name>`` (no junction) tied to the PLEXOS
   sum by an equality row; a natural inflow PLEXOS lacks is a carrier
   pinned to the PLP ``plpaflce.dat`` stage mean; reservoir volumes
   (``bound_rule`` segments, ``reservoir('X').energy`` thresholds) are
   rescaled from hm³ to the reservoir unit of the PLEXOS case (m³/s·day:
   ``flow_conversion_rate`` / 0.0036 hm³ per unit).
4. The PLEXOS soft irrigation flows the agreements replace are removed
   (``drop`` rows of the map); the filtration ones stay.

Off by default (no ``--irrigation-source``): the PLEXOS soft flows stay,
the LP is unchanged.

``--irrigation-topology`` picks where the offtakes hang:

* ``physical`` (default): the true Maule topology.  The PLEXOS network is
  an approximation (the Maule river past the Pehuenche intake, the Melado
  spill, the Pehuenche discharge and the intermediate basin all land in
  COLBUN; no Armerillo, no Pretil El Colorado, no run-of-canal plants, San
  Ignacio's water leaves the basin), so the missing physical nodes and
  arcs of ``data/plexos_irrigation_topology.csv`` are added and the PLEXOS
  elements rewired to them: ``Vert_B_Maule`` and the Melado spill reach
  ``Armerillo`` (where CMNA takes and the intermediate inflow enters),
  Pehuenche discharges to ``BCanelon`` (Canalon -> ``BPretilCol``, river
  -> COLBUN), CMNB / Maitenes take at the Pretil (fed by Paso Nevado, the
  Canalon and the cota-425 Colbun extraction, whose ``maule_cota_425``
  bound rule then closes only the direct Colbun intake), San Clemente /
  Chiburgo / San Ignacio turbine the irrigation water when the PCP has
  their generators, MolinosOtros takes below San Ignacio.  The Colbun
  filtration feeds the San Clemente intake (PLP reference).  The PCP
  Melado inflow is net of Canal El Melado: it and the Los Hierros water
  enter at ``Rio_Melado`` above the dam, and a PCP with none at all is
  gap-filled from the PLP stage mean (labelled).  The cota threshold stays
  the PLP Vol425: no Colbun cota-volume curve exists in the PLP inputs to
  place the agreement's 422.3 m.
* ``plexos``: every offtake snapped to an existing PLEXOS junction (the
  mapping before the physical topology; byte-identical output).
"""

from __future__ import annotations

import csv
import fnmatch
import io
import logging
import re
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Mapping

from ._scratch import scratch_root

logger = logging.getLogger(__name__)

#: PLP reservoir volume unit [hm³] per (m³/s · h).
_PLP_HM3_PER_M3S_H = 0.0036
#: Carrier bound of an unbounded reference flow [m³/s].
_CARRIER_FMAX = 1.0e4
MAP_PARTS = ("data", "plexos_irrigation_map.csv")
TOPOLOGY_PARTS = ("data", "plexos_irrigation_topology.csv")
#: ``--irrigation-topology`` modes.
TOPOLOGIES = ("physical", "plexos")
DEFAULT_TOPOLOGY = "physical"


@dataclass
class IrrigationMap:
    """Parsed ``plexos_irrigation_map.csv``."""

    offtakes: list[dict[str, str]] = field(default_factory=list)
    flows_ref: dict[str, dict[str, str]] = field(default_factory=dict)
    inflows: dict[str, str] = field(default_factory=dict)
    reservoirs: dict[str, str] = field(default_factory=dict)
    drop: list[str] = field(default_factory=list)


def _read_table(path: Path) -> list[dict[str, str]]:
    """CSV rows (``#`` comment lines skipped), values stripped."""
    text = Path(path).read_text(encoding="utf-8")
    rows = csv.DictReader(
        io.StringIO(
            "".join(ln for ln in text.splitlines(True) if not ln.startswith("#"))
        )
    )
    return [
        {k: (v or "").strip() for k, v in row.items() if k is not None} for row in rows
    ]


def load_irrigation_map(
    path: Path | None = None, topology: str = "plexos"
) -> IrrigationMap:
    """Read the mapping table (the packaged one by default).

    Rows whose ``topology`` column names the other mode are skipped (an
    empty column applies to both modes).
    """
    if topology not in TOPOLOGIES:
        raise ValueError(f"irrigation topology {topology!r} not in {TOPOLOGIES}")
    if path is None:
        from gtopt_shared.resources import package_data_file  # noqa: PLC0415

        path = package_data_file(
            "plexos2gtopt", *MAP_PARTS, purpose="PLEXOS irrigation map"
        )
    out = IrrigationMap()
    for row in _read_table(Path(path)):
        if row.get("topology", "") not in ("", topology):
            continue
        kind = row["kind"]
        if kind == "offtake":
            out.offtakes.append(row)
        elif kind in ("turbine", "waterway", "seepage"):
            out.flows_ref[row["plp_name"]] = row
        elif kind == "flow":
            out.inflows[row["plp_name"]] = row["plexos"]
        elif kind == "reservoir":
            out.reservoirs[row["plp_name"]] = row["plexos"]
        elif kind == "drop":
            out.drop.append(row["plp_name"])
        else:
            raise ValueError(f"{path}: unknown kind {kind!r}")
    return out


def load_irrigation_topology(path: Path | None = None) -> list[dict[str, str]]:
    """Read the physical-topology table (the packaged one by default)."""
    if path is None:
        from gtopt_shared.resources import package_data_file  # noqa: PLC0415

        path = package_data_file(
            "plexos2gtopt", *TOPOLOGY_PARTS, purpose="Maule physical topology"
        )
    rows = _read_table(Path(path))
    known = {
        "junction",
        "waterway",
        "retarget",
        "spill",
        "turbine",
        "drain",
        "inflow_split",
        "inflow_fill",
        "route_right",
        "sink",
    }
    for row in rows:
        if row["action"] not in known:
            raise ValueError(f"{path}: unknown action {row['action']!r}")
    return rows


def _scaled(value: Any, k: float) -> Any:
    """``value`` (scalar or nested lists) times ``k``; ``None`` if not numeric."""
    if isinstance(value, bool):
        return None
    if isinstance(value, (int, float)):
        return float(value) * k
    if isinstance(value, list):
        out = [_scaled(v, k) for v in value]
        return None if any(v is None for v in out) else out
    return None


def _shifted(value: Any, q: float) -> Any:
    """Every number of a nested list plus ``q``."""
    if isinstance(value, list):
        return [_shifted(v, q) for v in value]
    return float(value) + q


def _any_positive(value: Any) -> bool:
    return any(v > 0.0 for v in _flat(value))


def _flat(value: Any) -> list[float]:
    if isinstance(value, (int, float)) and not isinstance(value, bool):
        return [float(value)]
    if isinstance(value, list):
        out: list[float] = []
        for item in value:
            out.extend(_flat(item))
        return out
    return []


def _scalar(value: Any, default: float = 0.0) -> float:
    vals = _flat(value)
    return vals[0] if vals else default


class _StageOne:
    """Stage-parser-shaped view of the one PCP stage (for gtopt_expand)."""

    def __init__(self, stage: Mapping[str, Any], count_block: int, hours: float):
        self._stage = {
            **dict(stage),
            "number": 1,
            "count_block": count_block,
            "duration": hours,
        }

    def get_all(self) -> list[dict[str, Any]]:
        return [dict(self._stage)]


@dataclass
class _PlpData:
    laja: Any = None
    maule: Any = None
    extrac: Any = None
    aflce: Any = None
    blocks: Any = None
    stage: dict[str, Any] = field(default_factory=dict)


def _parse_plp(source: Path, stage_number: int) -> _PlpData:
    """Parse the PLP files the agreements need."""
    from plp2gtopt.aflce_parser import AflceParser  # noqa: PLC0415
    from plp2gtopt.block_parser import BlockParser  # noqa: PLC0415
    from plp2gtopt.central_parser import CentralParser  # noqa: PLC0415
    from plp2gtopt.compressed_open import find_compressed_path  # noqa: PLC0415
    from plp2gtopt.extrac_parser import ExtracParser  # noqa: PLC0415
    from plp2gtopt.laja_parser import LajaParser  # noqa: PLC0415
    from plp2gtopt.maule_parser import MauleParser  # noqa: PLC0415
    from plp2gtopt.stage_parser import StageParser  # noqa: PLC0415

    parsed: dict[str, Any] = {}
    data = _PlpData()

    def _opt(name: str) -> Path | None:
        return find_compressed_path(source / name)

    for key, cls, fname in (
        ("block_parser", BlockParser, "plpblo.dat"),
        ("stage_parser", StageParser, "plpeta.dat"),
        ("central_parser", CentralParser, "plpcnfce.dat"),
        ("aflce_parser", AflceParser, "plpaflce.dat"),
        ("extrac_parser", ExtracParser, "plpextrac.dat"),
        ("laja_parser", LajaParser, "plplajam.dat"),
        ("maule_parser", MauleParser, "plpmaulen.dat"),
    ):
        path = _opt(fname)
        if path is None:
            continue
        parser = cls(path)
        parser.parse(parsed)
        parsed[key] = parser
    if "laja_parser" not in parsed and "maule_parser" not in parsed:
        raise FileNotFoundError(
            f"--irrigation-source {source}: neither plplajam.dat nor "
            "plpmaulen.dat found"
        )
    stages = parsed["stage_parser"].get_all() if "stage_parser" in parsed else []
    match = [s for s in stages if int(s.get("number", 0)) == stage_number]
    if not match:
        raise ValueError(
            f"--irrigation-source {source}: no PLP stage {stage_number} in plpeta.dat"
        )
    data.stage = dict(match[0])
    data.laja = parsed.get("laja_parser")
    data.maule = parsed.get("maule_parser")
    data.extrac = parsed.get("extrac_parser")
    data.aflce = parsed.get("aflce_parser")
    if "block_parser" in parsed:
        data.blocks = SimpleNamespace(
            blocks=[
                b
                for b in parsed["block_parser"].blocks
                if int(b["stage"]) == stage_number
            ]
        )
    return data


def _aflce_stage_mean(data: _PlpData, name: str) -> float | None:
    """Duration-weighted PLP stage mean of a natural inflow (hydrology 1)."""
    if data.aflce is None or data.blocks is None:
        return None
    entry = data.aflce.get_flow_by_name(name)
    if entry is None:
        return None
    by_block = {int(b): f for b, f in zip(entry["block"], entry["flow"])}
    acc = dur = 0.0
    for blk in data.blocks.blocks:
        row = by_block.get(int(blk["number"]))
        if row is None:
            continue
        q = float(list(row)[0]) if hasattr(row, "__len__") else float(row)
        acc += q * float(blk["duration"])
        dur += float(blk["duration"])
    return acc / dur if dur > 0 else None


class IrrigationProjector:  # pylint: disable=too-many-instance-attributes
    """Builds the agreements of a PLP case on a PLEXOS planning dict."""

    def __init__(
        self,
        planning: dict[str, Any],
        options: Mapping[str, Any],
        irr_map: IrrigationMap | None = None,
    ) -> None:
        self.planning = planning
        self.options = options
        self.system = planning.setdefault("system", {})
        self.topology = str(options.get("irrigation_topology") or DEFAULT_TOPOLOGY)
        if self.topology not in TOPOLOGIES:
            raise ValueError(
                f"--irrigation-topology {self.topology!r} not in {TOPOLOGIES}"
            )
        self.map = irr_map or load_irrigation_map(
            Path(options["irrigation_map"]) if options.get("irrigation_map") else None,
            topology=self.topology,
        )
        self.report: dict[str, Any] = {
            "offtakes": {},
            "carriers": {},
            "dropped": [],
            "missing": [],
        }
        self._topo_rows: list[dict[str, str]] = []
        self._new_junctions: list[str] = []
        self._carrier_rows: list[str] = []
        self._junctions = {
            str(j["name"]) for j in self.system.get("junction_array", [])
        }

    # -- helpers --------------------------------------------------------------
    def _next_uid(self, key: str) -> int:
        return 1 + max(
            (int(e.get("uid", 0)) for e in self.system.get(key, []) or []), default=0
        )

    def _append(self, key: str, entity: dict[str, Any]) -> dict[str, Any]:
        entity = {"uid": self._next_uid(key), **entity}
        self.system.setdefault(key, []).append(entity)
        return entity

    def _hm3_per_unit(self, plexos_reservoir: str) -> float:
        """hm³ per reservoir volume unit: ``rate [unit/(m³/s·h)]`` -> hm³."""
        for r in self.system.get("reservoir_array", []):
            if str(r.get("name")) == plexos_reservoir:
                rate = r.get("flow_conversion_rate")
                if isinstance(rate, (int, float)) and rate > 0:
                    # 1 m³/s·h = 0.0036 hm³ = rate units.
                    return _PLP_HM3_PER_M3S_H / float(rate)
        return 1.0

    # -- 0. physical topology (--irrigation-topology physical) ----------------
    def _miss(self, what: str) -> None:
        self.report["missing"].append(what)
        logger.warning("irrigation topology: %s", what)

    def build_topology_nodes(self) -> None:
        """Add the physical junctions the PLEXOS network lacks."""
        self._topo_rows = load_irrigation_topology(
            Path(self.options["irrigation_topology_file"])
            if self.options.get("irrigation_topology_file")
            else None
        )
        topo: dict[str, Any] = {
            "mode": "physical",
            "junctions": [],
            "waterways": [],
            "retargeted": {},
            "turbines": {},
            "not_coupled": {},
            "inflow_split": {},
        }
        self.report["topology"] = topo
        for row in self._topo_rows:
            if row["action"] != "junction":
                continue
            name = row["name"]
            if name in self._junctions:
                self._miss(f"junction {name} already in the PLEXOS case (kept)")
                continue
            self._append(
                "junction_array",
                {
                    "name": name,
                    "description": (
                        f"physical node {name} (PLP {row.get('plp') or '-'}): "
                        f"{row.get('note', '')} (--irrigation-topology physical)"
                    ),
                },
            )
            self._junctions.add(name)
            self._new_junctions.append(name)
            topo["junctions"].append(name)

    def _elements(self, spec: str) -> tuple[str, list[dict[str, Any]]]:
        cls, _, pattern = spec.partition(":")
        key = {
            "turbine": "turbine_array",
            "waterway": "waterway_array",
            "flow": "flow_array",
            "reservoir": "reservoir_array",
            "flow_right": "flow_right_array",
        }.get(cls)
        if key is None:
            raise ValueError(f"irrigation topology: bad element {spec!r}")
        hits = [
            e
            for e in self.system.get(key, []) or []
            if fnmatch.fnmatchcase(str(e.get("name", "")), pattern)
        ]
        return cls, hits

    def _topo_waterway(self, row: dict[str, str]) -> None:
        a, b = row["junction_a"], row["junction_b"]
        absent = [j for j in (a, b) if j not in self._junctions]
        if absent:
            self._miss(f"waterway {row['name']}: no junction {absent}")
            return
        ww: dict[str, Any] = {
            "name": row["name"],
            "junction_a": a,
            "junction_b": b,
            "fmin": 0.0,
            "description": (
                f"{row.get('note', '')} [m3/s] (PLP {row.get('plp') or '-'}; "
                "--irrigation-topology physical)"
            ),
        }
        if row.get("fmax"):
            ww["fmax"] = float(row["fmax"])
        self._append("waterway_array", ww)
        self.report["topology"]["waterways"].append(row["name"])

    def _topo_retarget(self, row: dict[str, str]) -> None:
        cls, hits = self._elements(row["element"])
        field_ = "junction" if cls == "flow" else "junction_b"
        new = row["junction_b"]
        if not hits:
            self._miss(f"retarget {row['element']}: no such element")
            return
        if new not in self._junctions:
            self._miss(f"retarget {row['element']}: no junction {new}")
            return
        for e in hits:
            old = str(e.get(field_, ""))
            if row["junction_a"] and old != row["junction_a"]:
                self._miss(
                    f"retarget {e['name']}: ends at {old!r}, expected "
                    f"{row['junction_a']!r} (left unchanged)"
                )
                continue
            e[field_] = new
            self.report["topology"]["retargeted"][str(e["name"])] = [old, new]

    def _topo_spill(self, row: dict[str, str]) -> None:
        _, hits = self._elements(row["element"])
        new = row["junction_b"]
        if not hits or new not in self._junctions:
            self._miss(f"spill {row['element']} -> {new}: element/junction absent")
            return
        for res in hits:
            name = str(res["name"])
            old = res.get("spill_junction")
            res["spill_junction"] = new
            self.report["topology"]["retargeted"][f"{name}.spill"] = [old, new]
            for ww in self.system.get("waterway_array", []) or []:
                if ww.get("name") == f"Vert_{name}" and ww.get("junction_a") == name:
                    rec = [ww.get("junction_b"), new]
                    ww["junction_b"] = new
                    self.report["topology"]["retargeted"][f"Vert_{name}"] = rec

    def _topo_turbine(self, row: dict[str, str]) -> None:
        gen_name, a, b = row["element"], row["junction_a"], row["junction_b"]
        topo = self.report["topology"]
        gens = {str(g.get("name")): g for g in self.system.get("generator_array", [])}
        gen = gens.get(gen_name)
        if gen is None:
            # Adding a plant the PCP does not dispatch is an owner decision.
            topo["not_coupled"][gen_name] = "no PCP generator (proposed only)"
            self._miss(f"turbine {row['name']}: generator {gen_name} not in the case")
            return
        if a not in self._junctions or b not in self._junctions:
            self._miss(f"turbine {row['name']}: junction {a!r}/{b!r} absent")
            return
        existing = [
            t
            for t in self.system.get("turbine_array", []) or []
            if t.get("generator") == gen_name
        ]
        if existing:
            for t in existing:
                if t.get("junction_a") != a:
                    self._miss(
                        f"turbine {t['name']}: takes at {t.get('junction_a')!r}, "
                        f"expected {a!r} (left unchanged)"
                    )
                    continue
                topo["retargeted"][str(t["name"])] = [t.get("junction_b"), b]
                t["junction_b"] = b
                topo["turbines"][str(t["name"])] = "rewired"
            return
        if not _any_positive(gen.get("pmax")):
            # PLEXOS drops the turbine of an offline unit (no free drain);
            # the water passes the plant's bypass arc instead.
            topo["not_coupled"][gen_name] = "offline in the PCP (pmax 0)"
            return
        self._append(
            "turbine_array",
            {
                "name": row["name"],
                "generator": gen_name,
                "junction_a": a,
                "junction_b": b,
                "production_factor": float(row["factor"]),
                "description": (
                    f"{row.get('note', '')} [MW/(m3/s)] "
                    "(--irrigation-topology physical)"
                ),
            },
        )
        topo["turbines"][row["name"]] = "added"

    def _topo_drain(self, row: dict[str, str]) -> None:
        juncs = {str(j.get("name")): j for j in self.system.get("junction_array", [])}
        src, dst = juncs.get(row["junction_a"]), juncs.get(row["junction_b"])
        if src is None or dst is None:
            self._miss(f"drain {row['junction_a']} -> {row['junction_b']}: absent")
            return
        if not src.get("drain"):
            return
        for key in ("drain", "drain_cost", "drain_capacity"):
            if key in src:
                dst[key] = src.pop(key)
        self.report["topology"]["retargeted"][f"{row['junction_a']}.drain"] = [
            row["junction_a"],
            row["junction_b"],
        ]

    def _topo_inflow_split(self, row: dict[str, str], data: _PlpData | None) -> None:
        _, hits = self._elements(row["element"])
        node = row["junction_b"]
        if len(hits) != 1 or node not in self._junctions:
            self._miss(f"inflow_split {row['element']} -> {node}: absent")
            return
        src = hits[0]
        frac: float | None = None
        basis = "fallback factor"
        parts = [p for p in row.get("plp", "").split("+") if p]
        if data is not None and len(parts) == 2:
            q = [_aflce_stage_mean(data, p) for p in parts]
            if q[0] is not None and q[1] is not None and q[0] + q[1] > 0.0:
                frac = q[0] / (q[0] + q[1])
                basis = f"PLP stage means {parts[0]}={q[0]:.4g} {parts[1]}={q[1]:.4g}"
        if frac is None:
            frac = float(row["factor"])
        moved = _scaled(src.get("discharge"), frac)
        kept = _scaled(src.get("discharge"), 1.0 - frac)
        if moved is None or kept is None:
            self._miss(f"inflow_split {src['name']}: discharge not inline (no split)")
            return
        src["discharge"] = kept
        self._append(
            "flow_array",
            {
                "name": row["name"],
                "junction": node,
                "discharge": moved,
                "description": (
                    f"{row.get('note', '')}: {frac:.4f} of {src['name']} "
                    f"({basis}) [m3/s] (--irrigation-topology physical)"
                ),
            },
        )
        self.report["topology"]["inflow_split"][row["name"]] = {
            "from": str(src["name"]),
            "fraction": frac,
            "basis": basis,
        }

    def _topo_route_right(self, row: dict[str, str]) -> None:
        _, hits = self._elements(row["element"])
        new = row["junction_b"]
        if len(hits) != 1 or new not in self._junctions:
            self._miss(f"route_right {row['element']} -> {new}: absent")
            return
        fr = hits[0]
        if row["junction_a"] and fr.get("junction_a") != row["junction_a"]:
            self._miss(
                f"route_right {fr['name']}: takes at {fr.get('junction_a')!r}, "
                f"expected {row['junction_a']!r} (left unchanged)"
            )
            return
        old = fr.get("junction_b")
        fr["junction_b"] = new
        fr["consumptive"] = False
        self.report["topology"]["retargeted"][str(fr["name"])] = [old, new]

    def _topo_sink(self, row: dict[str, str]) -> None:
        juncs = {str(j.get("name")): j for j in self.system.get("junction_array", [])}
        j = juncs.get(row["junction_b"])
        if j is None:
            self._miss(f"sink {row['junction_b']}: absent")
            return
        j["drain"] = True
        j["drain_cost"] = float(row.get("factor") or 0.0)
        self.report["topology"]["retargeted"][f"{row['junction_b']}.drain"] = [
            None,
            row["junction_b"],
        ]

    def _topo_inflow_fill(self, row: dict[str, str], data: _PlpData | None) -> None:
        """PLP gap-fill of a natural inflow the PCP lacks (absent or all 0)."""
        _, hits = self._elements(row["element"])
        node = row["junction_b"]
        if any(
            isinstance(h.get("discharge"), str) or _any_positive(h.get("discharge"))
            for h in hits
        ):
            return
        if node not in self._junctions:
            self._miss(f"inflow_fill {row['name']}: no junction {node}")
            return
        q = _aflce_stage_mean(data, row["plp"]) if data is not None else None
        if q is None:
            self._miss(
                f"inflow_fill {row['name']}: the PCP has no {row['element']} and "
                f"the PLP has no {row['plp']} stage mean (left dry)"
            )
            return
        template = next(
            (
                f.get("discharge")
                for f in self.system.get("flow_array", []) or []
                if _scaled(f.get("discharge"), 0.0) is not None
                and isinstance(f.get("discharge"), list)
            ),
            None,
        )
        zero = _scaled(template, 0.0) if template is not None else None
        discharge = _shifted(zero, q) if zero is not None else q
        self._append(
            "flow_array",
            {
                "name": row["name"],
                "junction": node,
                "discharge": discharge,
                "description": (
                    f"PLP gap-fill: {row['plp']} stage mean {q:.4g} m3/s of the "
                    f"--irrigation-source PLP; {row.get('note', '')} "
                    "(--irrigation-topology physical)"
                ),
            },
        )
        self.report["topology"]["inflow_fill"] = {
            **self.report["topology"].get("inflow_fill", {}),
            row["name"]: {"plp": row["plp"], "q": q},
        }

    def build_topology_arcs(self, data: _PlpData | None = None) -> None:
        """Arcs, rewiring, plant coupling of the physical topology.

        Runs after :meth:`build_offtakes` (the plant arcs end at offtake
        junctions); then every new node must have a way out.
        """
        handlers = {
            "waterway": self._topo_waterway,
            "retarget": self._topo_retarget,
            "spill": self._topo_spill,
            "turbine": self._topo_turbine,
            "drain": self._topo_drain,
            "route_right": self._topo_route_right,
            "sink": self._topo_sink,
        }
        for row in self._topo_rows:
            act = row["action"]
            if act == "inflow_split":
                self._topo_inflow_split(row, data)
            elif act == "inflow_fill":
                self._topo_inflow_fill(row, data)
            elif act in handlers:
                handlers[act](row)
        self._check_exits()

    def _check_exits(self) -> None:
        """Fail loudly when a new node receives water and cannot pass it on."""
        outs: set[str] = set()
        for key in ("waterway_array", "turbine_array", "flow_right_array"):
            for e in self.system.get(key, []) or []:
                if e.get("junction_a"):
                    outs.add(str(e["junction_a"]))
        for j in self.system.get("junction_array", []) or []:
            if j.get("drain"):
                outs.add(str(j["name"]))
        dead = [n for n in self._new_junctions if n not in outs]
        if dead:
            raise ValueError(
                f"irrigation topology: physical node(s) {dead} have no outflow "
                "(extend data/plexos_irrigation_topology.csv)"
            )

    # -- 1. offtakes -----------------------------------------------------------
    def build_offtakes(self) -> dict[str, dict[str, Any]]:
        """Create the offtake junctions / FlowRights; returns the FlowRights."""
        rights: dict[str, dict[str, Any]] = {}
        for row in self.map.offtakes:
            name, source, mode = row["plp_name"], row["plexos"], row["mode"]
            if source not in self._junctions:
                self.report["missing"].append(f"offtake {name}: no junction {source}")
                logger.warning(
                    "irrigation: offtake %s skipped (no PLEXOS junction %r)",
                    name,
                    source,
                )
                continue
            fmax = float(row["fmax"]) if row.get("fmax") else None
            if mode == "junction":
                self._append(
                    "junction_array",
                    {
                        "name": name,
                        "description": (
                            f"irrigation offtake {name} (PLP district node) fed "
                            f"from {source} (--irrigation-source)"
                        ),
                    },
                )
                self._junctions.add(name)
                feed: dict[str, Any] = {
                    "name": f"feed_{name}",
                    "junction_a": source,
                    "junction_b": name,
                    "fmin": 0.0,
                    "description": (
                        f"irrigation canal {source} -> {name} [m3/s] "
                        "(--irrigation-source)"
                    ),
                }
                if fmax is not None:
                    feed["fmax"] = fmax
                self._append("waterway_array", feed)
            else:
                fr: dict[str, Any] = {
                    "name": f"{name}_irrigation_right",
                    "purpose": "irrigation",
                    "junction_a": source,
                    "consumptive": mode == "series",
                    "direction": -1,
                    "fmin": 0.0,
                    "fmax": fmax if fmax is not None else 9999.0,
                    "description": (
                        f"irrigation offtake {name} at {source} [m3/s] "
                        "(--irrigation-source)"
                    ),
                }
                rights[name] = self._append("flow_right_array", fr)
            self.report["offtakes"][name] = {"source": source, "mode": mode}
        return rights

    # -- 2. shadow ------------------------------------------------------------
    def _shadow(self, data: _PlpData, rights: dict[str, dict[str, Any]]) -> Any:
        from plp2gtopt._writer_hydro import HydroMixin  # noqa: PLC0415

        res = {str(r["name"]): r for r in self.system.get("reservoir_array", [])}
        s_res = []
        for plp, plx in self.map.reservoirs.items():
            r = res.get(plx)
            if r is None:
                self.report["missing"].append(f"reservoir {plp}: no {plx}")
                continue
            k = self._hm3_per_unit(plx)
            entry = {
                "name": plp,
                "junction": plp,
                "flow_conversion_rate": _PLP_HM3_PER_M3S_H,
                "eini": _scalar(r.get("eini")) * k,
                "emin": _scalar(r.get("emin")) * k,
                "emax": _scalar(r.get("emax")) * k,
            }
            for key in ("spillway_cost", "spillway_capacity", "spill_junction"):
                if key in r:
                    entry[key] = r[key]
            s_res.append(entry)
        turbines, waterways = [], []
        for plp, row in self.map.flows_ref.items():
            if row["kind"] == "turbine":
                turbines.append({"name": plp, "junction_a": plp})
            elif row["kind"] == "waterway":
                ww: dict[str, Any] = {"name": f"{plp}_plexos", "junction_a": plp}
                if row.get("fmax"):
                    ww["fmax"] = float(row["fmax"])
                waterways.append(ww)
        seepages = [
            {"name": plp, "reservoir": plp.split("_seepage")[0], "slope": 0.0}
            for plp, row in self.map.flows_ref.items()
            if row["kind"] == "seepage"
        ]
        flows = [{"name": n, "junction": n} for n in self.map.inflows]
        sim = self.planning.get("simulation", {})
        shadow_planning = {
            "simulation": {
                "stage_array": [{"uid": 1}],
                "block_array": sim.get("block_array", []),
                # 0-based column of plpaflce.dat: the first hydrology
                "scenario_array": [{"uid": 1, "hydrology": 0}],
            },
            "system": {
                "reservoir_array": s_res,
                "turbine_array": turbines,
                "waterway_array": waterways,
                "reservoir_seepage_array": seepages,
                "flow_array": flows,
                "flow_right_array": list(rights.values()),
                "junction_array": [{"name": n} for n in sorted(self._junctions)],
            },
        }

        class _Shadow(HydroMixin):  # pylint: disable=too-few-public-methods
            def __init__(self) -> None:
                self.planning = shadow_planning
                self.parser = SimpleNamespace(
                    parsed_data={
                        "aflce_parser": data.aflce,
                        "block_parser": data.blocks,
                        "extrac_parser": data.extrac,
                    }
                )
                # Read by the mean inflows; a PLEXOS case has no stage maps.
                self.options: dict[str, Any] = {}
                self._water_value_resolver = None  # type: ignore[assignment]
                self._water_rights_options = wr_options

        wr_options = self._wr_options()
        return _Shadow()

    def _wr_options(self) -> dict[str, Any]:
        o = self.options
        out: dict[str, Any] = {
            "irrigation_couplings": bool(o.get("irrigation_couplings", True)),
            "pin_agreement_costs": bool(o.get("pin_agreement_costs", True)),
        }
        for key in (
            "irrigation_model",
            "irrigation_options",
            "rules_mode",
            "infeasible_rules",
            "rule_split_cost",
            "maule_agreements",
        ):
            if o.get(key) is not None:
                out[key] = o[key]
        # A deficit rule reads the Flow elements of each hydrology: an inflow
        # PLEXOS does not have needs the stage mean of plpaflce instead.
        known = self._flow_names()
        absent = [n for n in self.map.inflows if self._inflow_name(n) not in known]
        if absent:
            variant = dict(out.get("irrigation_options") or {})
            for item in ("maule_deficit_inflow", "maule_irrigation_cap_inflow"):
                variant.setdefault(item, "mean")
            out["irrigation_options"] = variant
            logger.info(
                "irrigation: no PLEXOS Flow for %s: Maule deficit from the mean inflow",
                absent,
            )
        return out

    # -- 3. translation ---------------------------------------------------------
    def _carrier(self, name: str, terms: list[str], *, pin: float | None = None) -> str:
        """Accounting FlowRight ``plp_ref_<name>`` (no junction) + its tie row."""
        carrier = f"plp_ref_{name}"
        if carrier in self.report["carriers"]:
            return carrier
        fr: dict[str, Any] = {
            "name": carrier,
            "purpose": "accounting",
            "fmin": 0.0 if pin is None else pin,
            "fmax": _CARRIER_FMAX if pin is None else pin,
            "description": (
                f"PLP agreement reference {name} on the PLEXOS case [m3/s] "
                "(--irrigation-source)"
            ),
        }
        self._append("flow_right_array", fr)
        if pin is None:
            rhs = " + ".join(terms) if terms else "0"
            self._carrier_rows.append(
                f"constraint plp_ref_tie_{name}:\n"
                f"  flow_right('{carrier}').flow = {rhs};\n"
            )
        self.report["carriers"][carrier] = {"terms": terms, "pin": pin}
        return carrier

    def _plexos_terms(self, spec: str) -> list[str]:
        """``turbine:<glob>;waterway:<glob>`` -> PAMPL flow terms."""
        terms: list[str] = []
        arrays = {
            "turbine": [str(t["name"]) for t in self.system.get("turbine_array", [])],
            "waterway": [str(w["name"]) for w in self.system.get("waterway_array", [])],
        }
        for part in filter(None, (p.strip() for p in spec.split(";"))):
            cls, _, pattern = part.partition(":")
            hits = sorted(fnmatch.filter(arrays.get(cls, []), pattern))
            if not hits:
                self.report["missing"].append(f"{cls} {pattern}")
            terms.extend(f"{cls}('{h}').flow" for h in hits)
        return terms

    def _ref_replacements(self, data: _PlpData) -> dict[str, str]:
        """PLP PAMPL fragment -> PLEXOS fragment."""
        rep: dict[str, str] = {}
        for plp, row in self.map.flows_ref.items():
            terms = self._plexos_terms(row["plexos"])
            if row["kind"] == "turbine":
                src = f"turbine('{plp}').flow"
            elif row["kind"] == "waterway":
                src = f"waterway('{plp}_plexos').flow"
            else:
                src = f"seepage('{plp}').flow"
            if len(terms) == 1:
                rep[src] = terms[0]
            else:
                pin = None if terms else 0.0
                if not terms:
                    logger.warning(
                        "irrigation: %s has no PLEXOS element: carrier pinned 0", plp
                    )
                rep[src] = f"flow_right('{self._carrier(plp, terms, pin=pin)}').flow"
        flow_names = {str(f["name"]) for f in self.system.get("flow_array", [])}
        for plp, plx in self.map.inflows.items():
            src = f"flow('{plp}').flow"
            hit = next((a for a in plx.split("|") if a and a in flow_names), None)
            if hit is not None:
                rep[src] = f"flow('{hit}').flow"
                continue
            q = _aflce_stage_mean(data, plp)
            if q is None:
                q = 0.0
                self.report["missing"].append(f"inflow {plp} (pinned 0)")
            rep[src] = f"flow_right('{self._carrier(plp, [], pin=q)}').flow"
        for plp, plx in self.map.reservoirs.items():
            rep[f"reservoir('{plp}')"] = f"reservoir('{plx}')"
        return rep

    def _flow_names(self) -> set[str]:
        return {str(f["name"]) for f in self.system.get("flow_array", [])}

    def _inflow_name(self, plp: str) -> str:
        """PLEXOS Flow of a PLP inflow (first existing ``a|b`` alternative)."""
        alts = [a for a in (self.map.inflows.get(plp) or "").split("|") if a]
        names = self._flow_names()
        return next((a for a in alts if a in names), alts[0] if alts else plp)

    _ENERGY_RE = re.compile(
        r"reservoir\('(?P<res>[^']+)'\)\.energy\s*(?P<op><=|>=|=)\s*"
        r"(?P<num>[+-]?\d+(?:\.\d+)?(?:[eE][+-]?\d+)?)"
    )

    def translate_pampl(self, text: str, rep: Mapping[str, str]) -> str:
        """Rewrite a generated agreement ``.pampl`` to the PLEXOS case."""

        def _energy(m: re.Match[str]) -> str:
            plx = self.map.reservoirs.get(m["res"], m["res"])
            k = self._hm3_per_unit(plx)
            return f"reservoir('{plx}').energy {m['op']} {float(m['num']) / k:.10g}"

        text = self._ENERGY_RE.sub(_energy, text)
        for src in sorted(rep, key=len, reverse=True):
            text = text.replace(src, rep[src])
        left = re.findall(
            r"(?:turbine|waterway|seepage|flow|reservoir)\('[^']+'\)", text
        )
        known = {
            *(f"turbine('{t['name']}')" for t in self.system.get("turbine_array", [])),
            *(
                f"waterway('{w['name']}')"
                for w in self.system.get("waterway_array", [])
            ),
            *(f"flow('{f['name']}')" for f in self.system.get("flow_array", [])),
            *(
                f"reservoir('{r['name']}')"
                for r in self.system.get("reservoir_array", [])
            ),
        }
        unknown = sorted({x for x in left if x not in known and "('X')" not in x})
        bad = [u for u in unknown if not _in_comment(text, u)]
        if bad:
            raise ValueError(
                "irrigation: PLP references with no PLEXOS element after the "
                f"translation: {bad} (extend data/plexos_irrigation_map.csv)"
            )
        if re.search(r"reservoir\('[^']+'\)\.(?!energy)", text):
            raise ValueError(
                "irrigation: a reservoir attribute other than energy is "
                "referenced; its units cannot be translated"
            )
        return text

    def translate_entity(self, entity: dict[str, Any]) -> dict[str, Any]:
        """Rename / rescale the PLP references of one right."""
        out = dict(entity)
        for key in ("bound_rule", "fmin_rule", "fmax_rule"):
            rule = out.get(key)
            if not isinstance(rule, dict):
                continue
            rule = dict(rule)
            axis = rule.get("axis") or "reservoir_volume"
            names = [rule["reservoir"]] if rule.get("reservoir") else []
            names += list(rule.get("reservoirs") or [])
            if rule.get("reservoir"):
                rule["reservoir"] = self.map.reservoirs.get(
                    rule["reservoir"], rule["reservoir"]
                )
            if rule.get("reservoirs"):
                rule["reservoirs"] = [
                    self.map.reservoirs.get(n, n) for n in rule["reservoirs"]
                ]
            if rule.get("flows"):
                rule["flows"] = [self._inflow_name(n) for n in rule["flows"]]
                unknown = sorted(set(rule["flows"]) - self._flow_names())
                if unknown:
                    raise ValueError(
                        f"irrigation: {entity.get('name')}: {key} reads inflows "
                        f"with no PLEXOS Flow: {unknown}"
                    )
            if axis == "reservoir_volume" and names:
                ks = {self._hm3_per_unit(self.map.reservoirs.get(n, n)) for n in names}
                if len(ks) != 1:
                    raise ValueError(
                        f"irrigation: {entity.get('name')}: reservoirs with "
                        "different volume units in one rule"
                    )
                k = ks.pop()
                rule["segments"] = [
                    {
                        **seg,
                        "volume": float(seg.get("volume", 0.0)) / k,
                        "slope": float(seg.get("slope", 0.0)) * k,
                    }
                    for seg in rule.get("segments", [])
                ]
            out[key] = rule
        return out

    # -- 4. drop ----------------------------------------------------------------
    def drop_soft_flows(self) -> None:
        """Remove the PLEXOS soft irrigation FlowRights the agreements replace."""
        arr = self.system.get("flow_right_array", []) or []
        keep = [fr for fr in arr if str(fr.get("name")) not in self.map.drop]
        self.report["dropped"] = [
            str(fr["name"]) for fr in arr if str(fr.get("name")) in self.map.drop
        ]
        self.system["flow_right_array"] = keep

    # -- driver -----------------------------------------------------------------
    def run(self, source: Path, output_dir: Path) -> dict[str, Any]:
        """Do everything; writes ``laja.pampl`` / ``maule.pampl`` /
        ``irrigation_refs.pampl`` into ``output_dir``."""
        stage_number = int(self.options.get("irrigation_source_stage") or 1)
        data = _parse_plp(source, stage_number)
        sim = self.planning.get("simulation", {})
        blocks = sim.get("block_array", []) or []
        hours = sum(float(b.get("duration", 1.0)) for b in blocks)
        stage = _StageOne(data.stage, len(blocks), hours)
        self.drop_soft_flows()
        if self.topology == "physical":
            self.build_topology_nodes()
        rights = self.build_offtakes()
        if self.topology == "physical":
            self.build_topology_arcs(data)
        shadow = self._shadow(data, rights)
        rep = self._ref_replacements(data)
        files: list[str] = []
        with tempfile.TemporaryDirectory(
            prefix="plexos_irr_", dir=scratch_root()
        ) as tmp:
            tmp_dir = Path(tmp)
            produced: list[tuple[str, dict[str, Any]]] = []
            if data.laja is not None:
                produced.append(
                    ("laja", shadow._expand_laja(data.laja.config, stage, tmp_dir))  # noqa: SLF001
                )
            if data.maule is not None:
                cfg = dict(data.maule.config)
                if data.extrac is not None:
                    cfg["extrac_entries"] = list(data.extrac.get_all())
                produced.append(
                    ("maule", shadow._expand_maule(cfg, stage, tmp_dir))  # noqa: SLF001
                )
            for tag, entities in produced:
                for key, val in entities.items():
                    if key == "user_constraint_file":
                        src = tmp_dir / str(val)
                        text = self.translate_pampl(
                            src.read_text(encoding="utf-8"), rep
                        )
                        dst = output_dir / f"{tag}.pampl"
                        dst.write_text(text, encoding="utf-8")
                        files.append(dst.name)
                    elif isinstance(val, list) and key.endswith("_array"):
                        for ent in val:
                            if (
                                key == "flow_right_array"
                                and ent is not None
                                and any(ent is r for r in rights.values())
                            ):
                                continue
                            ent = self.translate_entity(ent)
                            ent.pop("uid", None)
                            self._append(key, ent)
                self.report[tag] = {
                    k: len(v) for k, v in entities.items() if isinstance(v, list)
                }
            for report in tmp_dir.glob("*_rules_screen.json"):
                (output_dir / report.name).write_bytes(report.read_bytes())
        if self._carrier_rows:
            header = (
                "# PLP agreement references tied to the PLEXOS case "
                "(--irrigation-source).\n"
                "# Each accounting carrier equals the sum of the PLEXOS flows "
                "it stands for [m3/s].\n\n"
            )
            (output_dir / "irrigation_refs.pampl").write_text(
                header + "\n".join(self._carrier_rows), encoding="utf-8"
            )
            files.append("irrigation_refs.pampl")
        self.system.setdefault("user_constraint_files", []).extend(files)
        self.report["files"] = files
        return self.report


def _in_comment(text: str, ref: str) -> bool:
    """True when every occurrence of ``ref`` is on a ``#`` comment line."""
    for line in text.splitlines():
        if ref in line and not line.lstrip().startswith("#"):
            return False
    return True


def apply_irrigation_source(
    planning: dict[str, Any], options: Mapping[str, Any], output_dir: Path
) -> dict[str, Any] | None:
    """Converter entry point: no-op without ``--irrigation-source``."""
    source = options.get("irrigation_source")
    if not source:
        return None
    projector = IrrigationProjector(planning, options)
    report = projector.run(Path(source), Path(output_dir))
    logger.info(
        "irrigation-source %s (topology %s): offtakes %s; carriers %d; "
        "dropped %s; files %s%s",
        source,
        projector.topology,
        sorted(report["offtakes"]),
        len(report["carriers"]),
        report["dropped"],
        report["files"],
        f"; MISSING {report['missing']}" if report["missing"] else "",
    )
    return report


__all__ = [
    "DEFAULT_TOPOLOGY",
    "TOPOLOGIES",
    "IrrigationMap",
    "IrrigationProjector",
    "apply_irrigation_source",
    "load_irrigation_map",
    "load_irrigation_topology",
]
