# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Energy balance (IRES / IEA / BNE layout) from a gtopt case and its output.

Signs follow the IEA balances: supply rows positive (exports, bunkers
and stock builds negative), transformation inputs negative and outputs
positive, own use and losses negative, final consumption positive, and

    STATDIFF = TFC - (TES + TRANSFERS + TOTTRANF + TOTENGY + DISTLOSS)

which must be ~0 for an LP solution (it is a check, not a model row).
Stock changes are reported in the IEA sign (``STCHANAT``, a build is
negative); the IRES / BNE sign (closing - opening) is its negation.
"""

from __future__ import annotations

import math
from collections import defaultdict
from collections.abc import Callable, Iterable, Mapping
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import pyarrow as pa

from gtopt_energy_balance.products import (
    PRODUCTS,
    Product,
    coal_product_key,
)
from gtopt_shared.case_files import load_case_planning
from gtopt_shared.output_reader import read_stream

# ── Flow vocabulary (IEA short names, IRES Table 8.1 order) ──────────────

FLOW_ORDER: tuple[str, ...] = (
    "INDPROD",
    "IMPORTS",
    "EXPORTS",
    "BUNKERS_MARINE",
    "BUNKERS_AVIATION",
    "STCHANAT",
    "TES",
    "TRANSFERS",
    "STATDIFF",
    "TOTTRANF",
    "TOTENGY",
    "DISTLOSS",
    "TFC",
    "UNMET",
    "ELASTIC",
    "USEFUL_SUPPLY",
    "USEFUL",
    "USEFULDIFF",
)
"""Row order of the pivot; ``UNMET`` is LEAP's 'Unmet requirements'.

The last four rows are outside the IEA identity: ``ELASTIC`` is the net
price response of an elastic demand (up − down steps; ``served`` already
includes it), and the useful-energy block (not in the BNE; LEAP's
useful-energy analysis) reports the useful heat of the end-use devices
(``USEFUL_SUPPLY``), the useful heat served by sector (``USEFUL``) and
their difference (``USEFULDIFF``, ~0 without heat storage).
"""

SUPPLY_FLOWS = (
    "INDPROD",
    "IMPORTS",
    "EXPORTS",
    "BUNKERS_MARINE",
    "BUNKERS_AVIATION",
    "STCHANAT",
)

FLOW_LABELS: dict[str, tuple[str, str]] = {
    "INDPROD": ("Production", "Producción bruta"),
    "IMPORTS": ("Imports", "Importación"),
    "EXPORTS": ("Exports", "Exportación"),
    "BUNKERS_MARINE": ("International marine bunkers", "Búnker marítimo"),
    "BUNKERS_AVIATION": ("International aviation bunkers", "Búnker aéreo"),
    "STCHANAT": ("Stock changes (IEA sign)", "Variación de stock (signo AIE)"),
    "TES": ("Total energy supply", "Consumo bruto"),
    "TRANSFERS": ("Transfers", "Transferencias"),
    "STATDIFF": ("Statistical differences", "Diferencia estadística"),
    "TOTTRANF": ("Transformation processes", "Centros de transformación"),
    "TOTENGY": ("Energy industry own use", "Consumo propio sector energía"),
    "DISTLOSS": ("Losses", "Pérdidas"),
    "TFC": ("Total final consumption", "Consumo final"),
    "UNMET": ("Unmet requirements", "Consumo no abastecido"),
    "ELASTIC": ("Price response (elastic demand)", "Respuesta a precio"),
    "USEFUL_SUPPLY": ("Useful energy from devices", "Energía útil de equipos"),
    "USEFUL": ("Useful energy served", "Energía útil abastecida"),
    "USEFULDIFF": ("Useful-energy difference", "Diferencia de energía útil"),
}

SUPPLY_TYPE_FLOW: dict[str, tuple[str, str]] = {
    "production": ("INDPROD", ""),
    "mine": ("INDPROD", ""),
    "well": ("INDPROD", ""),
    "field": ("INDPROD", ""),
    "forest": ("INDPROD", ""),
    "harvest": ("INDPROD", ""),
    "informal": ("INDPROD", ""),
    "certified": ("INDPROD", ""),
    # domestic pellet mills: pellets are primary solid biofuel production
    # (IEA / BNE count them with firewood, not as a transformation)
    "pellet_plant": ("INDPROD", ""),
    "refinery": ("TOTTRANF", "TREFINER"),
}
"""``*Supply.type`` → (flow, process); any other type is an import."""

DEMAND_TYPE_FLOW: dict[str, tuple[str, str]] = {
    "export": ("EXPORTS", ""),
    "bunker_marine": ("BUNKERS_MARINE", ""),
    "bunker_aviation": ("BUNKERS_AVIATION", ""),
    "transport": ("TFC", "TOTTRANS"),
    "road": ("TFC", "ROAD"),
    "rail": ("TFC", "RAIL"),
    "domestic_navigation": ("TFC", "DOMESNAV"),
    "domestic_aviation": ("TFC", "DOMESAIR"),
    "pipeline": ("TFC", "PIPELINE"),
    "industry": ("TFC", "TOTIND"),
    "mining": ("TFC", "MINING"),
    "iron_steel": ("TFC", "IRONSTL"),
    "paper_pulp": ("TFC", "PAPERPRO"),
    "construction": ("TFC", "CONSTRUC"),
    "residential": ("TFC", "RESIDENT"),
    "heating": ("TFC", "RESIDENT"),
    "commerce_public": ("TFC", "COMMPUB"),
    "commercial": ("TFC", "COMMPUB"),
    "agriculture": ("TFC", "AGRI_FOREST"),
    "fishing": ("TFC", "FISHING"),
    "non_energy": ("TFC", "NE_TOT"),
}
"""``*Demand.type`` → (flow, sector); unknown types are TFC, ``NONSPEC``."""

CONVERTER_TYPE_PROCESS: dict[str, str] = {
    "electrolyser": "electrolysis",
    "electrolysis": "electrolysis",
    "fuel_cell": "MAINELEC",
    "power_block": "MAINELEC",
    "electricity_plant": "MAINELEC",
    "chp": "MAINCHP",
    "heat_plant": "MAINHEAT",
    "refinery": "TREFINER",
    "haber_bosch": "haber_bosch",
    "nh3_cracker": "ammonia_cracking",
    "ammonia_cracking": "ammonia_cracking",
}
"""``CarrierConverter.type`` → transformation process label."""

SECTOR_OF: dict[str, str] = {
    "residential": "RESIDENT",
    "commercial": "COMMPUB",
    "public": "COMMPUB",
    "commerce_public": "COMMPUB",
    "industry": "TOTIND",
    "agriculture": "AGRI_FOREST",
}
"""``ThermalDemand.sector`` → IEA final-consumption sector."""

# Carrier arrays of the case: (node array, node field) per carrier key.
CARRIER_NODE: dict[str, tuple[str, str]] = {
    "diesel": ("diesel_node_array", "diesel_node"),
    "fuel_oil": ("fuel_oil_node_array", "fuel_oil_node"),
    "coal": ("coal_node_array", "coal_node"),
    "gas": ("gas_node_array", "gas_node"),
    "hydrogen": ("hydrogen_node_array", "hydrogen_node"),
    "ammonia": ("ammonia_node_array", "ammonia_node"),
    "thermal": ("thermal_node_array", "thermal_node"),
    "firewood": ("firewood_node_array", "firewood_node"),
    "lpg": ("lpg_node_array", "lpg_node"),
    "kerosene": ("kerosene_node_array", "kerosene_node"),
    "electric": ("bus_array", "bus"),
}

SCENARIO_EXPECTED = 0
"""Scenario id of the probability-weighted expectation."""


@dataclass(frozen=True)
class Entry:
    """One contribution to a balance cell, in physical units, IEA sign."""

    scenario: int
    stage: int
    product: str
    flow: str
    process: str
    sector: str
    element: str
    value: float
    node: str = ""
    """Balance node (bus / carrier node name) of the entry."""


@dataclass
class OutputTable:
    """One ``<Class>/<field>_sol`` table: (scenario, stage, block, uid) → value."""

    values: dict[tuple[int, int, int, int], float] = field(default_factory=dict)
    missing: bool = False
    """The stream is not in the output directory (not written at all)."""

    def by_uid(self, uid: int) -> Iterable[tuple[int, int, int, float]]:
        """Yield (scenario, stage, block, value) of one element."""
        for (sc, st, bl, u), v in self.values.items():
            if u == uid:
                yield sc, st, bl, v


def _cell_int(value: Any) -> int:
    return int(value)


def read_output(output_dir: Path, cls: str, name: str) -> OutputTable:
    """Read ``<output_dir>/<cls>/<name>`` (every scene / phase); empty and
    flagged ``missing`` if the stream is not there.

    Goes through :mod:`gtopt_shared.output_reader`, so every gtopt output
    layout is read: the ``per_phase`` hive dataset
    (``<name>.parquet/scene=S/phase=P/part.parquet``), the ``per_scene``
    one (``<name>.parquet/scene=S/part.parquet``, a ``phase`` column, one
    row group per phase), CSV shards ``<name>_s<S>[_p<P>].csv[.zst|.gz]``
    and single legacy files.  Accepts the long layout (``uid``, ``value``)
    and the wide one (one ``uid:<n>`` column per element).
    """
    out = OutputTable()
    table = read_stream(output_dir, f"{cls}/{name}")
    if table is None:
        out.missing = True
    else:
        _fill(out, table)
    return out


def _fill(out: OutputTable, table: pa.Table) -> None:
    cols = table.to_pydict()
    sc = cols.get("scenario", [])
    st = cols.get("stage", [])
    bl = cols.get("block", [])
    if "uid" in cols and "value" in cols:
        for i, uid in enumerate(cols["uid"]):
            v = cols["value"][i]
            if v is None:
                continue
            key = (_cell_int(sc[i]), _cell_int(st[i]), _cell_int(bl[i]), _cell_int(uid))
            out.values[key] = float(v)
        return
    for cname, data in cols.items():
        if not cname.startswith("uid:"):
            continue
        uid = int(cname.split(":", 1)[1])
        for i, v in enumerate(data):
            if v is None:
                continue
            key = (_cell_int(sc[i]), _cell_int(st[i]), _cell_int(bl[i]), uid)
            out.values[key] = float(v)


def _scalar(value: Any, default: float) -> float:
    """A scalar field, or ``default`` when unset / not a plain number."""
    if isinstance(value, (int, float)) and not isinstance(value, bool):
        return float(value)
    return default


class CaseBalance:
    """Builds balance entries from one planning JSON and its output dir."""

    def __init__(
        self,
        planning: Mapping[str, Any],
        output_dir: Path,
        mapping: Mapping[str, Mapping[str, str]] | None = None,
        reader: Callable[[Path, str, str], OutputTable] = read_output,
    ) -> None:
        self.planning = planning
        self.system: Mapping[str, Any] = planning.get("system", {})
        self.output_dir = output_dir
        self.mapping = mapping or {}
        self._reader = reader
        self._missing_warned: set[tuple[str, str]] = set()
        self.warnings: list[str] = []
        self.entries: list[Entry] = []
        self.products: dict[str, Product] = dict(PRODUCTS)
        sim = planning.get("simulation", {})
        self.duration: dict[int, float] = {
            int(b["uid"]): float(b.get("duration", 0.0))
            for b in sim.get("block_array", [])
        }
        scen = sim.get("scenario_array", [])
        probs = {int(s["uid"]): _scalar(s.get("probability_factor"), 1.0) for s in scen}
        total = sum(probs.values()) or 1.0
        self.probability = {k: v / total for k, v in probs.items()}
        self.stage_order: list[int] = [
            int(s["uid"]) for s in sim.get("stage_array", [])
        ]
        self.linked_generators: set[str] = set()
        self._node_product: dict[tuple[str, str], str] = {}
        self._node_name: dict[tuple[str, str], str] = {}
        self._heat_sector: dict[str, str] = {}
        self._index_nodes()

    # ── Lookups ────────────────────────────────────────────────────────

    def _array(self, name: str) -> list[Mapping[str, Any]]:
        arr = self.system.get(name, [])
        return list(arr) if isinstance(arr, list) else []

    def _ref_keys(self, elem: Mapping[str, Any]) -> tuple[str, str]:
        return str(elem.get("uid")), str(elem.get("name", elem.get("uid")))

    def _pellet_nodes(self) -> tuple[set[str], set[str]]:
        """Firewood-node refs fed by pellet mills only, and by a mix.

        A firewood-carrier node whose every supply is a ``pellet_plant``
        holds pellets: it is reported as the ``pellet`` product without
        a mapping file (item 7 of internal #805).  A node fed by pellet
        mills and other supplies is ambiguous and stays ``firewood``.
        """
        pellet: set[str] = set()
        other: set[str] = set()
        for s in self._array("firewood_supply_array"):
            ref = s.get("firewood_node")
            if ref is None:
                continue
            target = pellet if s.get("type") == "pellet_plant" else other
            target.add(str(ref))
        nodes = self._array("firewood_node_array")
        only: set[str] = set()
        mixed: set[str] = set()
        for node in nodes:
            keys = set(self._ref_keys(node))
            if keys & pellet:
                (mixed if keys & other else only).update(keys)
        return only, mixed

    def _index_nodes(self) -> None:
        pellet_only, pellet_mixed = self._pellet_nodes()
        grades = {}
        for g in self._array("coal_grade_array"):
            for k in self._ref_keys(g):
                grades[k] = g
        for carrier, (arr, _) in CARRIER_NODE.items():
            for node in self._array(arr):
                key = carrier
                if carrier == "coal" and node.get("grade") is not None:
                    grade = grades.get(str(node["grade"]))
                    if grade is not None:
                        key = self._grade_product(grade)
                override = self._override(arr, node).get("product")
                if carrier == "firewood" and override is None:
                    name = str(node.get("name", node.get("uid")))
                    if name in pellet_only:
                        key = "pellet"
                    elif name in pellet_mixed:
                        self.warnings.append(
                            f"firewood node '{name}' has pellet_plant and other "
                            "supplies: reported as firewood; set its product "
                            "in the mapping file"
                        )
                # mapping override, e.g. a firewood-carrier node holding
                # pellets: {"firewood_node_array:<name>": {"product": "pellet"}}
                key = self._override(arr, node).get("product", key)
                for k in self._ref_keys(node):
                    self._node_product[(carrier, k)] = key
                    self._node_name[(carrier, k)] = str(
                        node.get("name", node.get("uid"))
                    )
        # Heat nodes: thermal nodes with a useful-heat demand; their
        # sector is the demand's (residential by default).
        for d in self._array("thermal_demand_array"):
            name = self.node_name("thermal", d.get("thermal_node"))
            sector = SECTOR_OF.get(str(d.get("sector", "residential")), "RESIDENT")
            self._heat_sector.setdefault(name, sector)

    def _grade_product(self, grade: Mapping[str, Any]) -> str:
        """Product of a coal grade; the grade's own heating value wins."""
        base = self.products[coal_product_key(grade.get("type"))]
        hv = _scalar(grade.get("heating_value"), math.nan)
        if math.isnan(hv):
            return base.key
        key = f"{base.key}:{grade.get('name', grade.get('uid'))}"
        if key not in self.products:
            self.products[key] = Product(
                key=key,
                unit=base.unit,
                siec=base.siec,
                iea=base.iea,
                bne=base.bne,
                ipcc=base.ipcc,
                ncv=hv,
                gcv=hv * base.gcv / base.ncv,
                source=f"CoalGrade.heating_value {hv} GJ/t (case data)",
            )
        return key

    def node_product(self, carrier: str, ref: Any) -> str:
        """Product key of the node ``ref`` of ``carrier``."""
        return self._node_product.get((carrier, str(ref)), carrier)

    def node_name(self, carrier: str, ref: Any) -> str:
        """Name of the node ``ref`` of ``carrier`` (the ref when unknown)."""
        if ref is None:
            return ""
        return self._node_name.get((carrier, str(ref)), str(ref))

    def _override(self, array: str, elem: Mapping[str, Any]) -> dict[str, str]:
        out: dict[str, str] = {}
        for k in self._ref_keys(elem):
            out.update(self.mapping.get(f"{array}:{k}", {}))
        return out

    def _read(
        self, output_dir: Path, cls: str, name: str, *, optional: bool = False
    ) -> OutputTable:
        """Read one output stream; warn (once) when it is missing.

        A missing stream reads as all zeros: without the warning a run
        written with a narrower ``--write-out`` (or a renamed field) gave
        a silently empty balance row.  *optional* streams have a fallback
        and do not warn.
        """
        table = self._reader(output_dir, cls, name)
        if getattr(table, "missing", False) and not optional:
            key = (cls, name)
            if key not in self._missing_warned:
                self._missing_warned.add(key)
                self.warnings.append(
                    f"{cls}/{name}: output stream missing in {output_dir}; "
                    "its contributions are read as 0"
                )
        return table

    def _stage_sums(
        self,
        cls: str,
        name: str,
        uid: int,
        scale: float = 1.0,
        factor: Callable[[int, int], float] | None = None,
        *,
        optional: bool = False,
    ) -> dict[tuple[int, int], float]:
        """Σ value × duration (× factor(stage, block)) per (scenario, stage)."""
        out: dict[tuple[int, int], float] = defaultdict(float)
        table = self._read(self.output_dir, cls, name, optional=optional)
        for sc, st, bl, v in table.by_uid(uid):
            f = factor(st, bl) if factor is not None else 1.0
            out[(sc, st)] += v * self.duration.get(bl, 0.0) * scale * f
        return out

    def _tb_factor(self, value: Any) -> Callable[[int, int], float] | None:
        """Per-(stage, block) value of an inline T×B schedule.

        A number is a constant; a list of per-stage lists is indexed by
        the stage position and the block position inside the stage (the
        gtopt inline layout).  ``None`` for a file-backed schedule.
        """
        if value is None:
            return lambda _st, _bl: 1.0
        if isinstance(value, (int, float)):
            const = float(value)
            return lambda _st, _bl: const
        if not isinstance(value, list) or not value:
            return None
        sim = self.planning.get("simulation", {})
        blocks = [int(b["uid"]) for b in sim.get("block_array", [])]
        pos: dict[tuple[int, int], float] = {}
        for si, st in enumerate(sim.get("stage_array", [])):
            row = value[min(si, len(value) - 1)]
            first = int(st.get("first_block", 0))
            count = int(st.get("count_block", len(blocks) - first))
            for bi, bl in enumerate(blocks[first : first + count]):
                v = row[min(bi, len(row) - 1)] if isinstance(row, list) else row
                pos[(int(st["uid"]), bl)] = float(v)
        return lambda st, bl: pos.get((st, bl), 1.0)

    def _add(
        self,
        sums: Mapping[tuple[int, int], float],
        product: str,
        flow: str,
        element: str,
        *,
        process: str = "",
        sector: str = "",
        sign: float = 1.0,
        node: str = "",
    ) -> None:
        for (sc, st), v in sums.items():
            self.entries.append(
                Entry(sc, st, product, flow, process, sector, element, sign * v, node)
            )

    # ── Element families ───────────────────────────────────────────────

    def add_supplies(self) -> None:
        """Supplies: production, imports or exogenous refinery output."""
        for carrier, (_, node_field) in CARRIER_NODE.items():
            arr = f"{carrier}_supply_array"
            cls = "".join(p.capitalize() for p in carrier.split("_")) + "Supply"
            for s in self._array(arr):
                flow, process = SUPPLY_TYPE_FLOW.get(
                    str(s.get("type", "")), ("IMPORTS", "")
                )
                ov = self._override(arr, s)
                flow = ov.get("flow", flow)
                process = ov.get("process", process)
                prod = self.node_product(carrier, s.get(node_field))
                node = self.node_name(carrier, s.get(node_field))
                sums = self._stage_sums(cls, "flow_sol", int(s["uid"]))
                name = f"{cls}:{s.get('name')}"
                self._add(sums, prod, flow, name, process=process, node=node)
                if process == "TREFINER":
                    self._refinery_input(sums, prod, name, node, ov)

    def _refinery_input(
        self,
        sums: Mapping[tuple[int, int], float],
        product: str,
        name: str,
        node: str,
        ov: Mapping[str, Any],
    ) -> None:
        """Crude input of a refinery whose output is a supply.

        BNE / IEA layout: the transformation row holds the crude input
        (negative) next to the product output (positive).  The crude
        allocated to the modelled product is its output energy divided
        by the refinery's energy ``efficiency`` (mapping key, default 1:
        own use and losses outside the model), converted to crude units
        on the NCV basis.  The crude itself comes from outside the model
        and is entered as ``crude_flow`` (mapping key, default
        ``IMPORTS``), so the crude column balances.
        """
        eff = float(ov.get("efficiency", 1.0))
        if math.isnan(eff) or eff <= 0.0:
            raise ValueError(f"{name}: refinery efficiency must be > 0, got {eff}")
        crude = str(ov.get("crude_product", "crude"))
        crude_flow = str(ov.get("crude_flow", "IMPORTS"))
        ratio = self.products[product].ncv / eff / self.products[crude].ncv
        crude_in = {k: v * ratio for k, v in sums.items()}
        self._add(
            crude_in,
            crude,
            "TOTTRANF",
            name,
            process="TREFINER",
            sign=-1.0,
            node=node,
        )
        self._add(crude_in, crude, crude_flow, f"{name}:crude", node=node)
        if "efficiency" not in ov:
            self.warnings.append(
                f"{name}: refinery crude input allocated at energy efficiency "
                f"1 (crude {crude_flow} outside the model); set 'efficiency' "
                "in the mapping file for refinery own use and losses"
            )

    def add_demands(self) -> None:
        """Non-power demands: served → TFC / exports, fail → UNMET."""
        for carrier, (_, node_field) in CARRIER_NODE.items():
            if carrier == "electric":
                continue
            arr = f"{carrier}_demand_array"
            cls = "".join(p.capitalize() for p in carrier.split("_")) + "Demand"
            for d in self._array(arr):
                self._one_demand(
                    cls,
                    arr,
                    d,
                    self.node_product(carrier, d.get(node_field)),
                    self.node_name(carrier, d.get(node_field)),
                )
        for d in self._array("demand_array"):
            self._one_demand(
                "Demand",
                "demand_array",
                d,
                "electric",
                self.node_name("electric", d.get("bus")),
            )

    def _one_demand(
        self,
        cls: str,
        arr: str,
        d: Mapping[str, Any],
        prod: str,
        node: str = "",
    ) -> None:
        uid = int(d["uid"])
        flow, sector = DEMAND_TYPE_FLOW.get(str(d.get("type", "")), ("TFC", "NONSPEC"))
        if cls == "ThermalDemand":
            # useful heat: its own block, sector from the demand metadata
            flow = "USEFUL"
            sector = SECTOR_OF.get(str(d.get("sector", "residential")), "RESIDENT")
        ov = self._override(arr, d)
        flow = ov.get("flow", flow)
        sector = ov.get("sector", sector)
        name = f"{cls}:{d.get('name')}"
        # fail / elastic columns exist only when the demand can fail /
        # respond: their streams may be absent without anything missing
        fail = self._stage_sums(cls, "fail_sol", uid, optional=True)
        # no load_sol: the scalar load is used (or a warning below)
        load_sol = self._stage_sums(cls, "load_sol", uid, optional=True)
        served: dict[tuple[int, int], float] = dict(load_sol)
        # elastic steps (carrier demands with an ``elastic`` curve)
        response: dict[tuple[int, int], float] = defaultdict(float)
        if d.get("elastic"):
            for key, v in self._stage_sums(
                cls, "elastic_down_sol", uid, optional=True
            ).items():
                response[key] -= v
            for key, v in self._stage_sums(
                cls, "elastic_up_sol", uid, optional=True
            ).items():
                response[key] += v
        if cls != "Demand":
            # carrier demands write the scheduled load; served = load - fail
            # (the electric Demand's load column is already the served load)
            for key, v in fail.items():
                served[key] = served.get(key, 0.0) - v
            for key, v in response.items():
                served[key] = served.get(key, 0.0) + v
        if not load_sol:
            load = _scalar(d.get("load"), math.nan)
            if math.isnan(load):
                self.warnings.append(
                    f"{name}: no served/load output and no scalar load; skipped"
                )
                return
            served = defaultdict(float)
            for sc, st in fail:
                served[(sc, st)] = 0.0
            for sc, st, bl in self._blocks():
                served[(sc, st)] += load * self.duration.get(bl, 0.0)
            for key, v in fail.items():
                served[key] -= v
        sign = 1.0 if flow in ("TFC", "USEFUL") else -1.0
        self._add(served, prod, flow, name, sector=sector, sign=sign, node=node)
        self._add(fail, prod, "UNMET", name, sector=sector, node=node)
        if response:
            self._add(response, prod, "ELASTIC", name, sector=sector, node=node)

    def _blocks(self) -> set[tuple[int, int, int]]:
        """(scenario, stage, block) triples of the simulation."""
        sim = self.planning.get("simulation", {})
        blocks = [int(b["uid"]) for b in sim.get("block_array", [])]
        stages = sim.get("stage_array", []) or [{"uid": 1}]
        scenarios = [int(s["uid"]) for s in sim.get("scenario_array", [])]
        out: set[tuple[int, int, int]] = set()
        for st in stages:
            first = int(st.get("first_block", 0))
            count = st.get("count_block")
            last = len(blocks) if count is None else first + int(count)
            for sc in scenarios or [1]:
                for bl in blocks[first:last]:
                    out.add((sc, int(st["uid"]), bl))
        return out

    def add_generator_links(self) -> None:
        """Fuel drawn by power plants → electricity plants input."""
        links = (
            ("diesel", "DieselGeneratorLink"),
            ("fuel_oil", "FuelOilGeneratorLink"),
            ("firewood", "FirewoodGeneratorLink"),
        )
        for carrier, cls in links:
            arr = f"{carrier}_generator_link_array"
            for link in self._array(arr):
                self.linked_generators.add(str(link.get("generator")))
                prod = self.node_product(carrier, link.get(f"{carrier}_node"))
                sums = self._stage_sums(cls, "fuel_sol", int(link["uid"]))
                self._add(
                    sums,
                    prod,
                    "TOTTRANF",
                    f"{cls}:{link.get('name')}",
                    process="MAINELEC",
                    sign=-1.0,
                    node=self.node_name(carrier, link.get(f"{carrier}_node")),
                )
        for link in self._array("coal_generator_link_array"):
            self.linked_generators.add(str(link.get("generator")))
            uid = int(link["uid"])
            name = f"CoalGeneratorLink:{link.get('name')}"
            blend = link.get("blend") or []
            if len(blend) > 1:
                for k, pos in enumerate(blend, start=1):
                    prod = self.node_product("coal", pos.get("coal_node"))
                    sums = self._stage_sums("CoalGeneratorLink", f"draw{k}_sol", uid)
                    self._add(
                        sums,
                        prod,
                        "TOTTRANF",
                        name,
                        process="MAINELEC",
                        sign=-1.0,
                        node=self.node_name("coal", pos.get("coal_node")),
                    )
                continue
            node = link.get("coal_node") or (
                blend[0].get("coal_node") if blend else None
            )
            prod = self.node_product("coal", node)
            sums = self._stage_sums("CoalGeneratorLink", "fuel_sol", uid)
            self._add(
                sums,
                prod,
                "TOTTRANF",
                name,
                process="MAINELEC",
                sign=-1.0,
                node=self.node_name("coal", node),
            )
        for gt in self._array("gas_turbine_array"):
            self.linked_generators.add(str(gt.get("generator")))
            prod = self.node_product("gas", gt.get("gas_node"))
            sums = self._stage_sums("GasTurbine", "fuel_sol", int(gt["uid"]))
            self._add(
                sums,
                prod,
                "TOTTRANF",
                f"GasTurbine:{gt.get('name')}",
                process="MAINELEC",
                sign=-1.0,
                node=self.node_name("gas", gt.get("gas_node")),
            )

    def add_generators(self) -> None:
        """Electricity output: linked units are transformation outputs.

        A generator without a fuel link has its fuel outside the model;
        its output is reported as electricity production (primary
        electricity for hydro / wind / solar, as the IEA / BNE do).
        """
        for g in self._array("generator_array"):
            sums = self._stage_sums("Generator", "generation_sol", int(g["uid"]))
            keys = self._ref_keys(g)
            if any(k in self.linked_generators for k in keys):
                self._add(
                    sums,
                    "electric",
                    "TOTTRANF",
                    f"Generator:{g.get('name')}",
                    process="MAINELEC",
                    node=self.node_name("electric", g.get("bus")),
                )
            else:
                self._add(
                    sums,
                    "electric",
                    "INDPROD",
                    f"Generator:{g.get('name')}",
                    process="fuel_outside_model",
                    node=self.node_name("electric", g.get("bus")),
                )
        if self._array("line_array"):
            self.warnings.append(
                "line losses are not read yet: STATDIFF of electricity includes them"
            )

    def add_routes(self) -> None:
        """Route losses (1 - efficiency) · flow → DISTLOSS."""
        routes = (
            ("diesel", "diesel_route_array", "DieselRoute"),
            ("fuel_oil", "fuel_oil_route_array", "FuelOilRoute"),
            ("coal", "coal_route_array", "CoalRoute"),
        )
        for carrier, arr, cls in routes:
            for r in self._array(arr):
                eff = _scalar(r.get("efficiency"), 1.0)
                if r.get("efficiency") is not None and not isinstance(
                    r.get("efficiency"), (int, float)
                ):
                    self.warnings.append(
                        f"{cls} '{r.get('name')}': scheduled efficiency not "
                        "supported yet; taken as 1"
                    )
                if eff >= 1.0:
                    continue
                prod = self.node_product(carrier, r.get(f"{carrier}_node_a"))
                sums = self._stage_sums(cls, "flow_sol", int(r["uid"]), scale=1.0 - eff)
                self._add(
                    sums,
                    prod,
                    "DISTLOSS",
                    f"{cls}:{r.get('name')}",
                    sign=-1.0,
                    node=self.node_name(carrier, r.get(f"{carrier}_node_a")),
                )

    def add_storages(self) -> None:
        """Fuel stocks: STCHANAT = opening - closing (IEA sign)."""
        tanks = (
            ("diesel", "diesel_tank_array", "DieselTank"),
            ("fuel_oil", "fuel_oil_tank_array", "FuelOilTank"),
            ("coal", "coal_stockpile_array", "CoalStockpile"),
        )
        for carrier, arr, cls in tanks:
            for t in self._array(arr):
                prod = self.node_product(carrier, t.get(f"{carrier}_node"))
                node = self.node_name(carrier, t.get(f"{carrier}_node"))
                self._one_storage(cls, t, prod, node)

    def _one_storage(
        self, cls: str, t: Mapping[str, Any], prod: str, node: str = ""
    ) -> None:
        uid = int(t["uid"])
        name = f"{cls}:{t.get('name')}"
        # gtopt writes only non-zero cells: a missing level is 0.
        level = self._read(self.output_dir, cls, "energy_sol")
        by_block = {(sc, st, bl): v for sc, st, bl, v in level.by_uid(uid)}
        efin = {
            (sc, st): v
            for sc, st, _, v in self._read(
                self.output_dir, cls, "efin_sol", optional=True
            ).by_uid(uid)
        }
        if not by_block and not efin:
            return
        last_block: dict[tuple[int, int], int] = {}
        for sc, st, bl in self._blocks():
            last_block[(sc, st)] = max(bl, last_block.get((sc, st), bl))
        closing = {
            key: efin.get(key, by_block.get((*key, bl), 0.0))
            for key, bl in last_block.items()
        }
        opening_out = {
            (sc, st): v
            for sc, st, _, v in self._read(
                self.output_dir, cls, "eini_sol", optional=True
            ).by_uid(uid)
        }
        eini = _scalar(t.get("eini"), math.nan)
        if math.isnan(eini) and not opening_out:
            self.warnings.append(
                f"{name}: no scalar eini; first stage opening taken as 0"
            )
            eini = 0.0
        finp = self._stage_sums(cls, "finp_sol", uid)
        fout = self._stage_sums(cls, "fout_sol", uid)
        scenarios = sorted({sc for sc, _ in closing})
        stages = self.stage_order or sorted({st for _, st in closing})
        for sc in scenarios:
            opening = eini
            for st in stages:
                if (sc, st) not in closing:
                    continue
                opening = opening_out.get((sc, st), opening)
                close = closing[(sc, st)]
                self.entries.append(
                    Entry(sc, st, prod, "STCHANAT", "", "", name, opening - close, node)
                )
                if (sc, st) in finp or (sc, st) in fout:
                    net_in = finp.get((sc, st), 0.0) - fout.get((sc, st), 0.0)
                    loss = net_in - (close - opening)
                    size = abs(opening) + abs(close) + abs(net_in)
                    # outputs carry ~7 significant digits: ignore noise
                    if abs(loss) > 1e-6 * max(1.0, size):
                        self.entries.append(
                            Entry(sc, st, prod, "DISTLOSS", "", "", name, -loss, node)
                        )
                opening = close

    def add_converters(self) -> None:
        """Carrier converters.

        A converter typed ``regasification`` / ``regas`` is a transfer
        inside the natural-gas product (IEA has no LNG product); its
        energy loss, if any, is regasification own use (``ELNG``) in the
        energy table.  Other converters are transformation processes.
        """
        for c in self._array("carrier_converter_array"):
            src = str(c.get("from_carrier", "electric"))
            dst = str(c.get("to_carrier", "electric"))
            eff = _scalar(c.get("efficiency"), 1.0)
            sums = self._stage_sums("CarrierConverter", "input_sol", int(c["uid"]))
            p_in = self.node_product(src, c.get("from_node"))
            p_out = self.node_product(dst, c.get("to_node"))
            name = f"CarrierConverter:{c.get('name')}"
            n_in = self.node_name(src, c.get("from_node"))
            n_out = self.node_name(dst, c.get("to_node"))
            regas = c.get("type") in (
                "regasification",
                "regas",
            )
            if regas:
                self._add(
                    sums,
                    p_in,
                    "TRANSFERS",
                    name,
                    process="ELNG",
                    sign=-1.0,
                    node=n_in,
                )
                self._add(
                    {k: v * eff for k, v in sums.items()},
                    p_out,
                    "TRANSFERS",
                    name,
                    process="ELNG",
                    node=n_out,
                )
                continue
            if dst == "thermal" and n_out in self._heat_sector:
                self._end_use_device(c, name, sums, (p_in, n_in), (p_out, n_out))
                continue
            process = self._override("carrier_converter_array", c).get(
                "process",
                CONVERTER_TYPE_PROCESS.get(str(c.get("type", "")), "TNONSPEC"),
            )
            self._add(
                sums, p_in, "TOTTRANF", name, process=process, sign=-1.0, node=n_in
            )
            self._add(
                {k: v * eff for k, v in sums.items()},
                p_out,
                "TOTTRANF",
                name,
                process=process,
                node=n_out,
            )

    def _end_use_device(
        self,
        c: Mapping[str, Any],
        name: str,
        sums: Mapping[tuple[int, int], float],
        src: tuple[str, str],
        dst: tuple[str, str],
    ) -> None:
        """End-use device of a heat node (stove, heater, heat pump).

        Its input is final consumption of the heat node's sector (as the
        BNE / IEA count household fuels and electricity); its output is
        useful energy, reported in the useful-energy block with the
        per-block efficiency (COP) of the case.
        """
        device = str(c.get("type") or c.get("name"))
        sector = self._heat_sector[dst[1]]
        self._add(sums, src[0], "TFC", name, process=device, sector=sector, node=src[1])
        factor = self._tb_factor(c.get("efficiency"))
        if factor is None:
            self.warnings.append(
                f"{name}: file-backed efficiency not read; useful heat of this "
                "device omitted"
            )
            return
        useful = self._stage_sums(
            "CarrierConverter", "input_sol", int(c["uid"]), factor=factor
        )
        self._add(
            useful,
            dst[0],
            "USEFUL_SUPPLY",
            name,
            process=device,
            sector=sector,
            node=dst[1],
        )

    def build(self) -> list[Entry]:
        """Collect every entry of the case."""
        self.entries = []
        self.add_supplies()
        self.add_generator_links()
        self.add_converters()
        self.add_generators()
        self.add_demands()
        self.add_routes()
        self.add_storages()
        return self.entries


# ── Aggregation ──────────────────────────────────────────────────────────


@dataclass(frozen=True)
class BalanceRow:
    """One row of the long balance table."""

    scenario: int
    period: str
    product: str
    flow: str
    process: str
    sector: str
    value: float
    unit: str
    energy_tj: float


def aggregate(
    entries: Iterable[Entry],
    products: Mapping[str, Product],
    probability: Mapping[int, float],
    stage_period: Callable[[int], str],
    basis: str = "ncv",
    by_node: bool = False,
) -> list[BalanceRow]:
    """Sum entries per (scenario, period, product, flow, process, sector).

    Adds the expectation over scenarios (``scenario = 0``), the derived
    rows TES and STATDIFF per (scenario, period, product), and USEFULDIFF
    where useful energy is reported.  With ``by_node`` the product column
    is ``<product>@<node>``: one balance per bus, fuel node and heat node.
    """
    cells: dict[tuple[int, str, str, str, str, str], float] = defaultdict(float)
    for e in entries:
        key = (
            e.scenario,
            stage_period(e.stage),
            f"{e.product}@{e.node}" if by_node else e.product,
            e.flow,
            e.process,
            e.sector,
        )
        cells[key] += e.value
        expected_key = (SCENARIO_EXPECTED,) + key[1:]
        cells[expected_key] += probability.get(e.scenario, 0.0) * e.value
    totals: dict[tuple[int, str, str], dict[str, float]] = defaultdict(
        lambda: defaultdict(float)
    )
    for (sc, per, prod, flow, _, _), v in cells.items():
        totals[(sc, per, prod)][flow] += v
    for (sc, per, prod), t in totals.items():
        tes = sum(t.get(f, 0.0) for f in SUPPLY_FLOWS)
        cells[(sc, per, prod, "TES", "", "")] = tes
        cells[(sc, per, prod, "STATDIFF", "", "")] = t.get("TFC", 0.0) - (
            tes
            + t.get("TRANSFERS", 0.0)
            + t.get("TOTTRANF", 0.0)
            + t.get("TOTENGY", 0.0)
            + t.get("DISTLOSS", 0.0)
        )
        if "USEFUL_SUPPLY" in t or "USEFUL" in t:
            cells[(sc, per, prod, "USEFULDIFF", "", "")] = t.get(
                "USEFUL_SUPPLY", 0.0
            ) - t.get("USEFUL", 0.0)
    rows = []
    for (sc, per, prod, flow, process, sector), v in cells.items():
        p = products[prod.split("@", 1)[0]]
        hv = p.gcv if basis == "gcv" else p.ncv
        rows.append(
            BalanceRow(sc, per, prod, flow, process, sector, v, p.unit, v * hv / 1000.0)
        )
    order = {f: i for i, f in enumerate(FLOW_ORDER)}
    rows.sort(
        key=lambda r: (
            r.scenario,
            r.period,
            r.product,
            order.get(r.flow, 99),
            r.process,
            r.sector,
        )
    )
    return rows


@dataclass(frozen=True)
class DetailRow:
    """One element's contribution to a balance cell, with its node."""

    scenario: int
    period: str
    product: str
    node: str
    flow: str
    process: str
    sector: str
    element: str
    value: float
    unit: str
    energy_tj: float


def detail_rows(
    entries: Iterable[Entry],
    products: Mapping[str, Product],
    probability: Mapping[int, float],
    stage_period: Callable[[int], str],
    basis: str = "ncv",
) -> list[DetailRow]:
    """Per-element, per-node detail of the balance (internal #805 item 6).

    One row per (scenario, period, product, node, flow, process, sector,
    element), plus the expectation over scenarios (``scenario = 0``):
    the imports of each terminal, the stock change of each tank and the
    demand of each node, so a report needs not regroup the entries.
    """
    cells: dict[tuple[int, str, str, str, str, str, str, str], float] = defaultdict(
        float
    )
    for e in entries:
        key = (
            e.scenario,
            stage_period(e.stage),
            e.product,
            e.node,
            e.flow,
            e.process,
            e.sector,
            e.element,
        )
        cells[key] += e.value
        cells[(SCENARIO_EXPECTED,) + key[1:]] += probability.get(e.scenario, 0.0) * (
            e.value
        )
    order = {f: i for i, f in enumerate(FLOW_ORDER)}
    rows = []
    for (sc, per, prod, node, flow, process, sector, elem), v in cells.items():
        p = products[prod]
        hv = p.gcv if basis == "gcv" else p.ncv
        rows.append(
            DetailRow(
                sc,
                per,
                prod,
                node,
                flow,
                process,
                sector,
                elem,
                v,
                p.unit,
                v * hv / 1000.0,
            )
        )
    rows.sort(
        key=lambda r: (
            r.scenario,
            r.period,
            r.product,
            r.node,
            order.get(r.flow, 99),
            r.process,
            r.sector,
            r.element,
        )
    )
    return rows


def max_statdiff(rows: Iterable[BalanceRow]) -> float:
    """Largest |STATDIFF| relative to the product's largest flow.

    gtopt writes solutions with about seven significant digits, so the
    check is relative: |STATDIFF| / max(1, max |cell|) per (scenario,
    period, product).
    """
    scale: dict[tuple[int, str, str], float] = defaultdict(lambda: 1.0)
    diff: dict[tuple[int, str, str, str], float] = {}
    for r in rows:
        key = (r.scenario, r.period, r.product)
        if r.flow in ("STATDIFF", "USEFULDIFF"):
            diff[(r.scenario, r.period, r.product, r.flow)] = abs(r.value)
        else:
            scale[key] = max(scale[key], abs(r.value))
    return max((d / scale[k[:3]] for k, d in diff.items()), default=0.0)


def load_planning(path: Path) -> dict[str, Any]:
    """Load a planning JSON file."""
    data = load_case_planning(path)
    if not isinstance(data, dict):
        raise ValueError(f"{path}: not a planning JSON object")
    return data
