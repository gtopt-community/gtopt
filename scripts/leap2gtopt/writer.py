# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Builds the gtopt planning (JSON + Parquet) of one LEAP scenario.

Mapping (``--electricity-level 1``, one national node per carrier):

* years -> one stage each; LEAP time slices -> the blocks of every stage
  (durations = slice hours, summing to the year);
* final energy D0 per sector x fuel x year (from :mod:`leap2gtopt.demand`):

  - electricity: one ``Demand`` per sector on the ``ELEC`` bus, ``lmax``
    [MW] = annual MWh x slice load share / slice hours;
  - natural gas: one ``GasDemand`` per sector on the ``GAS`` node,
    ``load`` [km3/h] = annual TJ / (GJ per km3) / 8760, flat over slices;
  - hydrogen: one ``HydrogenDemand`` per sector on the ``H2`` node
    (``lmin = lmax``, MW LHV), only when a process supplies hydrogen;
  - every other fuel (and heat, which has no demand element on master):
    *pending* -- kept in ``d0.parquet`` and in the balance report, not in
    the LP (gtopt gap);

* Transformation processes with one output fuel:

  - output electricity -> ``Generator`` (capacity per stage, availability
    as a ``CapacityProfile``, optional expansion from the capital cost);
    a natural-gas feedstock adds a ``GasTurbine`` (heat rate from the
    efficiency); a pending feedstock is priced into ``gcost`` from the
    resource cost and reported as a transformation input;
  - output hydrogen from electricity -> ``CarrierConverter``;
  - anything else is reported, not converted;

* resources -> ``GasSupply`` (natural gas cost) and the fuel costs above;
* when a carrier in the LP has no supply, a priced backstop supply keeps
  the case feasible and is flagged in the manifest.

``leap2gtopt_manifest.json`` records every uid -> (sector, fuel) map, the
unit conversions and the pending carriers, so :mod:`leap2gtopt.balance`
can rebuild the national balance from the gtopt output.
"""

from __future__ import annotations

import json
import logging
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_shared.json_planning import write_planning
from gtopt_shared.system_builder import element
from leap2gtopt.model import TimeSlice
from leap2gtopt.supply import Process, Supply

__all__ = ["WriterOptions", "build_planning", "national_d0", "write_case"]

logger = logging.getLogger(__name__)

MWH_PER_TJ = 1.0 / 3.6e-3
HOURS_PER_YEAR = 8760.0


@dataclass
class WriterOptions:
    """Case-level choices of the conversion."""

    years: Sequence[int]
    slices: Sequence[TimeSlice]
    load_shape: Mapping[str, float] | None = None
    name: str = "leap_case"
    demand_fail_cost: float = 1000.0
    gas_gj_per_km3: float = 37.3
    discount_rate: float = 0.0
    expansion: bool = True
    backstop_cost: float = 200.0  # $/MWh of a backstop supply
    scale_objective: float = 1000.0
    input_directory: str = "input"
    notes: list[str] = field(default_factory=list)


def national_d0(final: pd.DataFrame, years: Sequence[int]) -> pd.DataFrame:
    """D0 summed over regions/branches: year x sector x fuel [TJ]."""
    if final.empty:
        return pd.DataFrame(columns=["year", "sector", "fuel", "route", "value_tj"])
    sel = final[final["year"].isin(list(years))]
    out = sel.groupby(["year", "sector", "fuel", "route"], as_index=False)[
        "value_tj"
    ].sum()
    return out.sort_values(["year", "sector", "fuel"]).reset_index(drop=True)


class _Builder:
    # pylint: disable=too-many-instance-attributes
    def __init__(self, d0: pd.DataFrame, supply: Supply, opts: WriterOptions) -> None:
        self.d0 = d0
        self.supply = supply
        self.opts = opts
        self.years = list(opts.years)
        self.slices = list(opts.slices)
        self.nb = len(self.slices)
        total = sum(s.hours for s in self.slices)
        if abs(total - HOURS_PER_YEAR) > 1e-6 * HOURS_PER_YEAR:
            logger.warning(
                "time slices sum to %.1f h, not %.0f h", total, HOURS_PER_YEAR
            )
        self.hours = np.array([s.hours for s in self.slices])
        shape = opts.load_shape or {s.name: s.hours / total for s in self.slices}
        share = np.array([float(shape.get(s.name, 0.0)) for s in self.slices])
        if share.sum() <= 0:
            raise ValueError("load shape sums to zero")
        self.elec_share = share / share.sum()
        self.system: dict[str, list[dict[str, Any]]] = {}
        self.tables: dict[tuple[str, str], list[tuple[int, int, int, float]]] = {}
        self.manifest: dict[str, Any] = {
            "planning": f"{opts.name}.json",
            "years": self.years,
            "slices": [{"name": s.name, "hours": s.hours} for s in self.slices],
            "units": {
                "electric": "MWh",
                "gas": "km3 (thousand m3)",
                "gas_gj_per_km3": opts.gas_gj_per_km3,
                "hydrogen": "MWh LHV",
                "report": "TJ",
            },
            "elements": [],
            "pending": [],
            "backstops": [],
            "notes": list(opts.notes),
        }

    # ── helpers ────────────────────────────────────────────────────────
    def add(self, array: str, item: dict[str, Any], **meta: Any) -> None:
        self.system.setdefault(array, []).append(item)
        self.manifest["elements"].append(
            {"array": array, "uid": item["uid"], "name": item["name"], **meta}
        )

    def uid(self, array: str) -> int:
        return len(self.system.get(array, [])) + 1

    def block_uid(self, stage: int, slot: int) -> int:
        return stage * self.nb + slot + 1

    def table(self, cls: str, fld: str, uid: int, per_block: np.ndarray) -> str:
        rows = self.tables.setdefault((cls, fld), [])
        for s in range(len(self.years)):
            for b in range(self.nb):
                rows.append((s + 1, self.block_uid(s, b), uid, float(per_block[s, b])))
        return fld

    def d0_series(self, sector: str, fuel: str) -> np.ndarray:
        sel = self.d0[(self.d0["sector"] == sector) & (self.d0["fuel"] == fuel)]
        by_year = dict(zip(sel["year"], sel["value_tj"]))
        return np.array([float(by_year.get(y, 0.0)) for y in self.years])

    # ── carriers ───────────────────────────────────────────────────────
    def electric(self) -> None:
        self.add("bus_array", element("bus_array", 1, "ELEC", type="national"))
        for sector in sorted(
            self.d0.loc[self.d0["route"] == "electric", "sector"].unique()
        ):
            for fuel in sorted(
                self.d0.loc[
                    (self.d0["route"] == "electric") & (self.d0["sector"] == sector),
                    "fuel",
                ].unique()
            ):
                tj = self.d0_series(sector, fuel)
                mw = np.outer(tj * MWH_PER_TJ, self.elec_share / self.hours)
                uid = self.uid("demand_array")
                name = f"elec_{_slug(sector)}"
                lmax = self.table("Demand", "lmax", uid, mw)
                self.add(
                    "demand_array",
                    element(
                        "demand_array", uid, name, bus="ELEC", type=sector, lmax=lmax
                    ),
                    sector=sector,
                    fuel=fuel,
                    route="electric",
                    to_tj=1.0 / MWH_PER_TJ,
                )

    def gas(self) -> bool:
        rows = self.d0[self.d0["route"] == "gas"]
        gas_procs = [p for p in self._usable() if "natural_gas" in p.feedstocks]
        if rows.empty and not gas_procs:
            return False
        self.add("gas_node_array", element("gas_node_array", 1, "GAS", type="national"))
        km3_per_tj = 1000.0 / self.opts.gas_gj_per_km3
        fail = self.opts.demand_fail_cost * self.opts.gas_gj_per_km3 / 3.6
        for sector in sorted(rows["sector"].unique()):
            tj = self.d0_series(sector, "natural_gas")
            flow = np.outer(tj * km3_per_tj / HOURS_PER_YEAR, np.ones(self.nb))
            uid = self.uid("gas_demand_array")
            load = self.table("GasDemand", "load", uid, flow)
            self.add(
                "gas_demand_array",
                element(
                    "gas_demand_array",
                    uid,
                    f"gas_{_slug(sector)}",
                    gas_node="GAS",
                    type=sector,
                    load=load,
                    fail_cost=fail,
                ),
                sector=sector,
                fuel="natural_gas",
                route="gas",
                to_tj=1.0 / km3_per_tj,
            )
        cost = self.supply.resource_cost.get("natural_gas")
        uid = self.uid("gas_supply_array")
        if cost is None:
            per_km3 = self.opts.backstop_cost / 3.6 * self.opts.gas_gj_per_km3
            self.manifest["backstops"].append(
                {"carrier": "gas", "cost_per_km3": per_km3}
            )
            self.add(
                "gas_supply_array",
                element(
                    "gas_supply_array",
                    uid,
                    "gas_backstop",
                    gas_node="GAS",
                    type="backstop",
                    cost=per_km3,
                ),
                fuel="natural_gas",
                route="gas",
                role="backstop",
                to_tj=self.opts.gas_gj_per_km3 / 1000.0,
            )
        else:
            costs_km3 = [float(c) * self.opts.gas_gj_per_km3 / 1000.0 for c in cost]
            self.add(
                "gas_supply_array",
                element(
                    "gas_supply_array",
                    uid,
                    "gas_supply",
                    gas_node="GAS",
                    type="resource",
                    cost=costs_km3,
                ),
                fuel="natural_gas",
                route="gas",
                role="supply",
                to_tj=self.opts.gas_gj_per_km3 / 1000.0,
            )
        return True

    def _usable(self) -> list[Process]:
        return [
            p
            for p in self.supply.processes
            if not p.multi_output and len(p.outputs) == 1
        ]

    def processes(self, has_gas: bool) -> tuple[bool, bool]:
        has_elec = has_h2 = False
        for proc in self._usable():
            out = proc.outputs[0]
            if out == "electricity":
                self.generator(proc, has_gas)
                has_elec = True
            elif out == "hydrogen" and set(proc.feedstocks) <= {"electricity"}:
                self.converter(proc)
                has_h2 = True
            else:
                self.supply.issues.add(
                    "process on a carrier gtopt has no node for (skipped)",
                    f"{proc.module}\\{proc.name} -> {out}",
                )
        return has_elec, has_h2

    def generator(self, proc: Process, has_gas: bool) -> None:
        uid = self.uid("generator_array")
        name = f"{_slug(proc.module)}_{_slug(proc.name)}"
        eff = float(np.mean(proc.efficiency)) or 1.0
        fuel_cost = 0.0
        feed = {k: float(np.mean(v)) for k, v in proc.feedstocks.items()}
        for fuel, share in feed.items():
            if fuel == "natural_gas" and has_gas:
                continue
            cost = self.supply.resource_cost.get(fuel)
            if cost is not None:
                fuel_cost += share * float(np.mean(cost)) * 3.6e-3 / eff
        fields: dict[str, Any] = {
            "type": proc.module,
            "capacity": [float(c) for c in proc.capacity_mw],
            "gcost": proc.variable_om_cost + fuel_cost,
        }
        if self.opts.expansion and proc.capital_cost:
            fields.update(
                expcap=max(100.0, float(np.max(proc.capacity_mw))),
                expmod=100.0,
                overnight_capcost=proc.capital_cost,
                economic_life=proc.lifetime or 30.0,
                fixed_om_cost=proc.fixed_om_cost,
            )
        self.add(
            "generator_array",
            element("generator_array", uid, name, bus="ELEC", **fields),
            process=f"{proc.module}\\{proc.name}",
            fuel="electricity",
            route="electric",
            feedstocks=feed,
            efficiency=[float(e) for e in proc.efficiency],
            has_gas_turbine=bool(feed.get("natural_gas") and has_gas),
            to_tj=1.0 / MWH_PER_TJ,
        )
        if np.any(proc.availability < 1.0):
            puid = self.uid("capacity_profile_array")
            self.add(
                "capacity_profile_array",
                element(
                    "capacity_profile_array",
                    puid,
                    f"{name}_avail",
                    owner_kind="generator",
                    owner=name,
                    profile=float(np.mean(proc.availability)),
                ),
            )
        if feed.get("natural_gas") and has_gas:
            tuid = self.uid("gas_turbine_array")
            heat_rate = 3.6 / eff / self.opts.gas_gj_per_km3 * feed["natural_gas"]
            self.add(
                "gas_turbine_array",
                element(
                    "gas_turbine_array",
                    tuid,
                    f"{name}_gt",
                    generator=name,
                    gas_node="GAS",
                    heat_rate=heat_rate,
                ),
                process=f"{proc.module}\\{proc.name}",
                fuel="natural_gas",
                route="gas",
                to_tj=self.opts.gas_gj_per_km3 / 1000.0,
            )

    def converter(self, proc: Process) -> None:
        uid = self.uid("carrier_converter_array")
        eff = float(np.mean(proc.efficiency)) or 1.0
        name = f"{_slug(proc.module)}_{_slug(proc.name)}"
        self.add(
            "carrier_converter_array",
            element(
                "carrier_converter_array",
                uid,
                name,
                type=proc.module,
                from_carrier="electric",
                to_carrier="hydrogen",
                from_node="ELEC",
                to_node="H2",
                efficiency=eff,
                capacity=[float(c) / eff for c in proc.capacity_mw],
                ocost=proc.variable_om_cost * eff,
            ),
            process=f"{proc.module}\\{proc.name}",
            fuel="hydrogen",
            route="hydrogen",
            to_tj=1.0 / MWH_PER_TJ,
        )

    def hydrogen(self) -> None:
        rows = self.d0[self.d0["route"] == "hydrogen"]
        self.add("hydrogen_node_array", element("hydrogen_node_array", 1, "H2"))
        for sector in sorted(rows["sector"].unique()):
            tj = self.d0_series(sector, "hydrogen")
            mw = np.outer(tj * MWH_PER_TJ / HOURS_PER_YEAR, np.ones(self.nb))
            uid = self.uid("hydrogen_demand_array")
            lmax = self.table("HydrogenDemand", "lmax", uid, mw)
            lmin = self.table("HydrogenDemand", "lmin", uid, mw)
            self.add(
                "hydrogen_demand_array",
                element(
                    "hydrogen_demand_array",
                    uid,
                    f"h2_{_slug(sector)}",
                    hydrogen_node="H2",
                    type=sector,
                    lmax=lmax,
                    lmin=lmin,
                ),
                sector=sector,
                fuel="hydrogen",
                route="hydrogen",
                to_tj=1.0 / MWH_PER_TJ,
            )

    def backstop_electric(self) -> None:
        uid = self.uid("generator_array")
        self.manifest["backstops"].append(
            {"carrier": "electric", "cost_per_mwh": self.opts.backstop_cost}
        )
        self.add(
            "generator_array",
            element(
                "generator_array",
                uid,
                "elec_backstop",
                bus="ELEC",
                type="backstop",
                gcost=self.opts.backstop_cost,
            ),
            fuel="electricity",
            route="electric",
            role="backstop",
            to_tj=1.0 / MWH_PER_TJ,
        )

    def build(self) -> dict[str, Any]:
        self.electric()
        has_gas = self.gas()
        has_elec, has_h2 = self.processes(has_gas)
        if not has_elec:
            self.backstop_electric()
        pending_routes = {"pending", "heat"} | (set() if has_h2 else {"hydrogen"})
        if has_h2:
            self.hydrogen()
        pend = self.d0[self.d0["route"].isin(pending_routes)]
        for (fuel, route), grp in pend.groupby(["fuel", "route"]):
            self.manifest["pending"].append(
                {"fuel": fuel, "route": route, "total_tj": float(grp["value_tj"].sum())}
            )
        blocks = [
            {
                "uid": self.block_uid(s, b),
                "name": f"{y}_{sl.name}",
                "duration": sl.hours,
            }
            for s, y in enumerate(self.years)
            for b, sl in enumerate(self.slices)
        ]
        stages = [
            {
                "uid": s + 1,
                "name": str(y),
                "first_block": s * self.nb,
                "count_block": self.nb,
                "active": 1,
            }
            for s, y in enumerate(self.years)
        ]
        return {
            "options": {
                "annual_discount_rate": self.opts.discount_rate,
                "input_directory": self.opts.input_directory,
                "input_format": "parquet",
                "output_format": "parquet",
                "model_options": {
                    "use_single_bus": True,
                    "use_kirchhoff": False,
                    "scale_objective": self.opts.scale_objective,
                    "demand_fail_cost": self.opts.demand_fail_cost,
                },
            },
            "simulation": {
                "block_array": blocks,
                "stage_array": stages,
                "scenario_array": [{"uid": 1, "probability_factor": 1}],
            },
            "system": {"name": self.opts.name, **self.system},
        }


def _slug(text: str) -> str:
    out = "".join(ch if ch.isalnum() else "_" for ch in str(text)).strip("_")
    return out or "x"


def build_planning(
    d0: pd.DataFrame, supply: Supply, opts: WriterOptions
) -> tuple[
    dict[str, Any],
    dict[str, Any],
    dict[tuple[str, str], list[tuple[int, int, int, float]]],
]:
    """(planning, manifest, block tables) without touching the disk."""
    builder = _Builder(d0, supply, opts)
    planning = builder.build()
    return planning, builder.manifest, builder.tables


def write_case(
    out_dir: Path,
    d0: pd.DataFrame,
    supply: Supply,
    opts: WriterOptions,
    extra_tables: Mapping[str, pd.DataFrame] | None = None,
) -> Path:
    """Write planning JSON, Parquet inputs, manifest and D0 under ``out_dir``."""
    planning, manifest, tables = build_planning(d0, supply, opts)
    out_dir.mkdir(parents=True, exist_ok=True)
    in_dir = out_dir / opts.input_directory
    for (cls, fld), rows in tables.items():
        arr = np.array(rows, dtype=float).reshape(-1, 4)
        table = pa.table(
            {
                "scenario": pa.array(np.ones(len(arr), dtype=np.int16)),
                "stage": pa.array(arr[:, 0].astype(np.int16)),
                "block": pa.array(arr[:, 1].astype(np.int32)),
                "uid": pa.array(arr[:, 2].astype(np.int32)),
                "value": pa.array(arr[:, 3]),
            }
        )
        (in_dir / cls).mkdir(parents=True, exist_ok=True)
        pq.write_table(table, in_dir / cls / f"{fld}.parquet")
    issues = supply.issues.by_kind()
    manifest["supply_issues"] = {k: [list(x) for x in v] for k, v in issues.items()}
    (out_dir / "leap2gtopt_manifest.json").write_text(
        json.dumps(manifest, indent=1, ensure_ascii=False) + "\n", encoding="utf-8"
    )
    pq.write_table(
        pa.Table.from_pandas(d0, preserve_index=False), out_dir / "d0.parquet"
    )
    for name, frame in (extra_tables or {}).items():
        pq.write_table(
            pa.Table.from_pandas(frame, preserve_index=False), out_dir / name
        )
    path = write_planning(planning, out_dir / f"{opts.name}.json", credential=False)
    logger.info(
        "wrote %s (%d stages x %d blocks)", path, len(opts.years), len(opts.slices)
    )
    return path
