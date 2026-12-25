# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read an IEEE DataPort PB-CEP workbook (``10.21227/rekw-2362``).

The sheets (``Indices&Param``, ``Generation``, ``Storage``, ``RES``,
``Network``, ``DemandReserveIG`` / ``DemIG`` and ``DemIG_sp``) are GAMS
``xls2gms`` tables: comment rows start with ``*``, units sit in the row
above the first record, and series columns are named ``Power.<bus>.sc<NN>``
and ``Pw.<unit>.sc<NN>`` (``sc00`` is the default shared by every scenario).
"""

from __future__ import annotations

import math
import re
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

Row = list[Any]


class DatasetError(ValueError):
    """A malformed or incomplete PB-CEP workbook."""


@dataclass(frozen=True)
class ThermalUnit:
    """One row of ``Generation``."""

    name: str
    bus: str
    tech: str
    enable: bool
    enable_invest: bool
    ini_units: int
    max_units: int
    invest_cost: float
    pmax: float
    pmin: float
    su_cap: float
    sd_cap: float
    ramp_up: float
    ramp_down: float
    co2_kg_per_gj: float
    fuel_cost: float
    slope_var_cost: float
    inter_var_cost: float
    om_var_cost: float
    min_up: float
    min_down: float
    sd_duration: float
    shutdown_cost: float
    su_durations: tuple[float | None, float | None, float | None]
    down_times_for_su: tuple[float | None, float | None, float | None]
    su_costs: tuple[float | None, float | None, float | None]

    @property
    def var_cost(self) -> float:
        """Variable production cost [currency/MWh] (excl. CO2)."""
        return self.om_var_cost + self.slope_var_cost * self.fuel_cost

    @property
    def fix_cost(self) -> float:
        """No-load cost [currency/h]."""
        return self.inter_var_cost * self.fuel_cost

    @property
    def emission_rate(self) -> float:
        """Direct CO2 rate [tCO2/MWh]: kg/GJ × GJ/MWh / 1000."""
        return self.co2_kg_per_gj * self.slope_var_cost / 1000.0

    def start_cost(self, tier: int) -> float:
        """Startup cost [currency/start] of tier ``tier`` (0=hot, 1=warm, 2=cold)."""
        raw = self.su_costs[tier]
        val = self.su_costs[0] if raw is None else raw
        return (val or 0.0) * self.fuel_cost


@dataclass(frozen=True)
class StorageUnit:
    """One row of ``Storage``."""

    name: str
    bus: str
    enable: bool
    max_energy: float
    min_energy: float
    max_power: float
    efficiency: float
    ramp_up: float
    ramp_down: float
    invest_cost_mw: float
    invest_cost_mwh: float
    om_var_cost: float
    energy_to_power: float
    cap_step: float
    max_invest: float


@dataclass(frozen=True)
class ResUnit:
    """One row of ``RES``."""

    name: str
    bus: str
    enable: bool
    max_prod: float
    use_profile: bool
    const_cap_fact: float
    enable_invest: bool
    invest_cost: float
    om_var_cost: float
    max_invest: float


@dataclass(frozen=True)
class Branch:
    """One in-service row of ``Network``."""

    bus_from: str
    bus_to: str
    circuit: str
    r: float
    x: float
    pmax: float


@dataclass
class PbData:
    """All tables of one PB-CEP workbook."""

    name: str
    hours: list[str]
    buses: list[str]
    scenarios: list[str]
    scenario_prob: dict[str, float]
    demand: dict[str, dict[str, list[float]]]
    res_output: dict[str, dict[str, list[float]]]
    subperiod_demand: dict[str, dict[str, list[float]]] = field(default_factory=dict)
    subperiod_res: dict[str, dict[str, list[float]]] = field(default_factory=dict)
    subperiods_per_hour: int = 12
    thermal: list[ThermalUnit] = field(default_factory=list)
    storage: list[StorageUnit] = field(default_factory=list)
    res: list[ResUnit] = field(default_factory=list)
    branches: list[Branch] = field(default_factory=list)
    params: dict[str, float] = field(default_factory=dict)

    def active_scenarios(self) -> list[str]:
        """Scenario codes with positive probability, in workbook order."""
        return [s for s in self.scenarios if self.scenario_prob.get(s, 0.0) > 0.0]

    def series_for(
        self, table: dict[str, dict[str, list[float]]], bus: str, sc: str
    ) -> list[float]:
        """Series of *bus* in scenario *sc*, falling back to ``sc00``."""
        by_sc = table[bus]
        if sc in by_sc:
            return by_sc[sc]
        if "sc00" in by_sc:
            return by_sc["sc00"]
        raise DatasetError(f"no series for {bus!r} in scenario {sc!r} (nor sc00)")


def _num(val: Any, ctx: str, default: float | None = None) -> float:
    if val is None or (isinstance(val, str) and not val.strip()):
        if default is not None:
            return default
        raise DatasetError(f"missing numeric value at {ctx}")
    if isinstance(val, bool):
        raise DatasetError(f"non-numeric value {val!r} at {ctx}")
    try:
        out = float(val)
    except (TypeError, ValueError) as exc:
        raise DatasetError(f"non-numeric value {val!r} at {ctx}") from exc
    if not math.isfinite(out):
        raise DatasetError(f"non-finite value {val!r} at {ctx}")
    return out


def _int(val: Any, ctx: str, default: int = 0) -> int:
    if val is None or val == "":
        return default
    return int(round(_num(val, ctx)))


def _opt_num(val: Any, ctx: str) -> float | None:
    if val is None or val == "":
        return None
    return _num(val, ctx)


def _data_rows(rows: list[Row], enable_col: int = 3) -> list[Row]:
    out = []
    for r in rows:
        if (
            len(r) > max(2, enable_col)
            and r[2] is not None
            and not str(r[2]).startswith("*")
            and isinstance(r[enable_col], int | float)
            and not isinstance(r[enable_col], bool)
        ):
            out.append(r)
    return out


def _header_index(rows: list[Row], sheet: str) -> tuple[int, dict[str, int]]:
    for idx, r in enumerate(rows):
        labels = {
            str(v).strip(): c
            for c, v in enumerate(r)
            if isinstance(v, str) and v.strip()
        }
        if sheet == "Generation" and "Enable" in labels and "MaxProd" in labels:
            return idx, labels
        if sheet == "Storage" and "MaxEner" in labels and "Efficiency" in labels:
            return idx, labels
        if sheet == "RES" and "UseProfile" in labels and "ConstCapFact" in labels:
            return idx, labels
    raise DatasetError(f"header row not found in sheet {sheet!r}")


def _parse_params(
    rows: list[Row],
) -> tuple[
    list[str], dict[str, float], dict[str, float], dict[str, str], dict[str, str]
]:
    buses: list[str] = []
    scalars: dict[str, float] = {}
    probs: dict[str, float] = {}
    gi: dict[str, str] = {}
    gtech: dict[str, str] = {}
    in_buses = False
    in_gi = False
    in_gtech = False
    for r in rows:
        cells = [v for v in r if v is not None]
        if not cells:
            continue
        if cells[0] == "i":
            in_gi = in_gtech = False
            if len(cells) >= 6 and cells[4] == "*":
                start_b, end_b = int(cells[3]), int(cells[5])
                buses.extend(str(b) for b in range(start_b, end_b + 1))
                in_buses = False
            elif len(cells) >= 4 and cells[2] == "/":
                buses.append(str(cells[3]))
                in_buses = True
            continue
        if in_buses and (
            cells[0] in ("g", "tech", "c") or str(cells[0]).startswith("*")
        ):
            in_buses = False
        if cells[0] == "gi(g,i)":
            in_buses = in_gtech = False
            in_gi = True
            continue
        if cells[0] == "gtech(g,tech)":
            in_buses = in_gi = False
            in_gtech = True
            continue
        if str(cells[0]).startswith("*"):
            continue
        if in_gi:
            if cells[0] == "/":
                in_gi = False
            elif len(cells) >= 3 and cells[1] == ".":
                gi[str(cells[0])] = str(cells[2])
            continue
        if in_gtech:
            if cells[0] == "/":
                in_gtech = False
            elif len(cells) >= 3 and cells[1] == ".":
                gtech[str(cells[0])] = str(cells[2])
            continue
        if in_buses:
            if cells[0] == "/":
                in_buses = False
            elif len(cells) == 1:
                buses.append(str(cells[0]))
            continue
        if cells[0] == "pScenProb":
            raw = " ".join(str(v) for v in cells)
            m = re.search(r"\('([^']+)'\)", raw)
            if not m or "=" not in cells:
                raise DatasetError(f"bad pScenProb row: {raw}")
            eq = cells.index("=")
            if eq + 1 >= len(cells):
                raise DatasetError(f"bad pScenProb row: {raw}")
            probs[m.group(1)] = _num(cells[eq + 1], f"pScenProb {m.group(1)}")
        elif len(cells) >= 3 and cells[1] == "=":
            scalars[str(cells[0])] = _num(cells[2], str(cells[0]))
    return buses, scalars, probs, gi, gtech


def _triplet(
    vals: list[Any], hdr: dict[str, int], prefix: str, ctx: str
) -> tuple[float | None, float | None, float | None]:
    out = []
    for k in (1, 2, 3):
        key = f"{prefix}{k}"
        out.append(_opt_num(vals[hdr[key]], f"{ctx}.{key}") if key in hdr else None)
    return (out[0], out[1], out[2])


def _parse_thermal(
    rows: list[Row], gi: dict[str, str], gtech: dict[str, str]
) -> list[ThermalUnit]:
    hidx, hdr = _header_index(rows, "Generation")
    units: list[ThermalUnit] = []
    for r in _data_rows(rows[hidx + 1 :]):
        name = str(r[2]).strip()
        if name not in gi:
            raise DatasetError(f"thermal unit {name!r} missing from gi(g,i)")
        ctx = f"Generation.{name}"
        units.append(
            ThermalUnit(
                name=name,
                bus=gi[name],
                tech=gtech.get(name, ""),
                enable=bool(_int(r[hdr["Enable"]], f"{ctx}.Enable")),
                enable_invest=bool(_int(r[hdr["EnableInvest"]], f"{ctx}.EnableInvest")),
                ini_units=_int(r[hdr["IniUnits"]], f"{ctx}.IniUnits"),
                max_units=_int(r[hdr["MaxUnits"]], f"{ctx}.MaxUnits"),
                invest_cost=_num(r[hdr["InvestCost"]], f"{ctx}.InvestCost"),
                pmax=_num(r[hdr["MaxProd"]], f"{ctx}.MaxProd"),
                pmin=_num(r[hdr["MinProd"]], f"{ctx}.MinProd"),
                su_cap=_num(r[hdr["SUcap"]], f"{ctx}.SUcap"),
                sd_cap=_num(r[hdr["SDcap"]], f"{ctx}.SDcap"),
                ramp_up=_num(r[hdr["RampUp"]], f"{ctx}.RampUp"),
                ramp_down=_num(r[hdr["RampDw"]], f"{ctx}.RampDw"),
                co2_kg_per_gj=_num(r[hdr["CO2EmissFact"]], f"{ctx}.CO2EmissFact"),
                fuel_cost=_num(r[hdr["FuelCost"]], f"{ctx}.FuelCost"),
                slope_var_cost=_num(r[hdr["SlopeVarCost"]], f"{ctx}.SlopeVarCost"),
                inter_var_cost=_num(r[hdr["InterVarCost"]], f"{ctx}.InterVarCost"),
                om_var_cost=_num(r[hdr["OMVarCost"]], f"{ctx}.OMVarCost", 0.0),
                min_up=_num(r[hdr["MinTU"]], f"{ctx}.MinTU", 1.0),
                min_down=_num(r[hdr["MinTD"]], f"{ctx}.MinTD", 1.0),
                sd_duration=_num(r[hdr["SDduration"]], f"{ctx}.SDduration", 1.0),
                shutdown_cost=_num(r[hdr["ShutdownCost"]], f"{ctx}.ShutdownCost", 0.0),
                su_durations=_triplet(r, hdr, "SUduration", ctx),
                down_times_for_su=_triplet(r, hdr, "DownTtimeforSU", ctx),
                su_costs=_triplet(r, hdr, "SUcost", ctx),
            )
        )
    return units


def _parse_storage(rows: list[Row], gi: dict[str, str]) -> list[StorageUnit]:
    hidx, hdr = _header_index(rows, "Storage")
    units: list[StorageUnit] = []
    for r in _data_rows(rows[hidx + 1 :]):
        name = str(r[2]).strip()
        if name not in gi:
            raise DatasetError(f"storage unit {name!r} missing from gi(g,i)")
        ctx = f"Storage.{name}"
        units.append(
            StorageUnit(
                name=name,
                bus=gi[name],
                enable=bool(_int(r[hdr["Enable"]], f"{ctx}.Enable")),
                max_energy=_num(r[hdr["MaxEner"]], f"{ctx}.MaxEner", 0.0),
                min_energy=_num(r[hdr["MinEner"]], f"{ctx}.MinEner", 0.0),
                max_power=_num(r[hdr["MaxProd"]], f"{ctx}.MaxProd", 0.0),
                efficiency=_num(r[hdr["Efficiency"]], f"{ctx}.Efficiency"),
                ramp_up=_num(r[hdr["RampUp"]], f"{ctx}.RampUp", 1.0),
                ramp_down=_num(r[hdr["RampDw"]], f"{ctx}.RampDw", 1.0),
                invest_cost_mw=_num(
                    r[hdr["InvestCostPerMW"]], f"{ctx}.InvestCostPerMW", 0.0
                ),
                invest_cost_mwh=_num(
                    r[hdr["InvestCostPerMWh"]], f"{ctx}.InvestCostPerMWh", 0.0
                ),
                om_var_cost=_num(r[hdr["OMVarCost"]], f"{ctx}.OMVarCost", 0.0),
                energy_to_power=_num(
                    r[hdr["EnergyToPowerRatio"]], f"{ctx}.EnergyToPowerRatio"
                ),
                cap_step=_num(r[hdr["CapStepSize"]], f"{ctx}.CapStepSize"),
                max_invest=_num(r[hdr["MaxInvest"]], f"{ctx}.MaxInvest"),
            )
        )
    return units


def _parse_res(rows: list[Row], gi: dict[str, str]) -> list[ResUnit]:
    hidx, hdr = _header_index(rows, "RES")
    units: list[ResUnit] = []
    for r in _data_rows(rows[hidx + 1 :]):
        name = str(r[2]).strip()
        if name not in gi:
            raise DatasetError(f"RES unit {name!r} missing from gi(g,i)")
        ctx = f"RES.{name}"
        units.append(
            ResUnit(
                name=name,
                bus=gi[name],
                enable=bool(_int(r[hdr["Enable"]], f"{ctx}.Enable")),
                max_prod=_num(r[hdr["MaxProd"]], f"{ctx}.MaxProd"),
                use_profile=bool(_int(r[hdr["UseProfile"]], f"{ctx}.UseProfile")),
                const_cap_fact=_num(r[hdr["ConstCapFact"]], f"{ctx}.ConstCapFact", 0.0),
                enable_invest=bool(_int(r[hdr["EnableInvest"]], f"{ctx}.EnableInvest")),
                invest_cost=_num(r[hdr["InvestCost"]], f"{ctx}.InvestCost", 0.0),
                om_var_cost=_num(r[hdr["OMVarCost"]], f"{ctx}.OMVarCost", 0.0),
                max_invest=_num(r[hdr["MaxInvest"]], f"{ctx}.MaxInvest", 0.0),
            )
        )
    return units


def _parse_network(rows: list[Row]) -> list[Branch]:
    units_idx = next(
        (
            i
            for i, r in enumerate(rows)
            if any(isinstance(v, str) and v.strip() == "From bus i" for v in r)
        ),
        None,
    )
    if units_idx is None or units_idx == 0:
        raise DatasetError("Network header ('From bus i') not found")
    hdr: dict[str, int] = {}
    for row in (rows[units_idx - 1], rows[units_idx]):
        for c, v in enumerate(row):
            if isinstance(v, str) and v.strip() and not v.startswith("*"):
                hdr[v.strip()] = c
    c_from, c_to, c_circ = hdr["From bus i"], hdr["To bus j"], hdr["Circuit ID"]
    branches: list[Branch] = []
    for r in rows[units_idx + 1 :]:
        if (
            len(r) <= max(c_from, c_to)
            or r[c_from] is None
            or str(r[c_from]).startswith("*")
        ):
            continue
        if r[c_to] is None or str(r[c_to]).startswith("*"):
            continue
        if _int(r[hdr["InService"]], "Network.InService", 1) != 1:
            continue
        branches.append(
            Branch(
                bus_from=str(r[c_from]).strip(),
                bus_to=str(r[c_to]).strip(),
                circuit=str(r[c_circ]).strip(),
                r=_num(r[hdr["R"]], "Network.R", 0.0),
                x=_num(r[hdr["X"]], "Network.X"),
                pmax=_num(r[hdr["Pmax"]], "Network.Pmax"),
            )
        )
    return branches


_SERIES_RE = re.compile(r"^(?:(Power|Pw)\.)?([A-Za-z0-9_]+)\.(sc\d+)$")


def _parse_series(
    rows: list[Row],
    hours: list[str],
    *,
    subperiod: bool = False,
    res_names: frozenset[str] = frozenset(),
) -> tuple[dict[str, dict[str, list[float]]], dict[str, dict[str, list[float]]]]:
    hdr_idx = next(
        (
            i
            for i, r in enumerate(rows)
            if any(
                isinstance(v, str)
                and (m := _SERIES_RE.match(v.strip()))
                and (m.group(1) or subperiod)
                for v in r
            )
        ),
        None,
    )
    if hdr_idx is None:
        raise DatasetError("series header row (Power.<bus>.sc<NN>) not found")
    hdr = rows[hdr_idx]
    section_row = rows[hdr_idx - 1] if hdr_idx > 0 else []
    power_cols: dict[str, dict[str, int]] = {}
    res_cols: dict[str, dict[str, int]] = {}
    for c, v in enumerate(hdr):
        if not isinstance(v, str):
            continue
        m = _SERIES_RE.match(v.strip())
        if not m:
            continue
        prefix, bus, sc = m.groups()
        if prefix is None and not subperiod:
            continue
        bus_key = "NOs" if bus.lower() == "nos" else bus
        section = next(
            (
                str(x)
                for x in reversed(section_row[: c + 1])
                if x is not None and str(x).startswith("*")
            ),
            "",
        )
        is_res = (
            prefix == "Pw"
            or bus_key in res_names
            or "wind" in section.lower()
            or "renewable" in section.lower()
        )
        target = res_cols if is_res else power_cols
        target.setdefault(bus_key, {})[sc] = c
    power: dict[str, dict[str, list[float]]] = {b: {} for b in power_cols}
    res: dict[str, dict[str, list[float]]] = {b: {} for b in res_cols}
    if subperiod:
        data = [
            r
            for r in rows[hdr_idx + 1 :]
            if len(r) > 2 and isinstance(r[2], str) and r[2].startswith("sp")
        ]
    else:
        data = [
            r
            for r in rows[hdr_idx + 1 :]
            if len(r) > 2 and isinstance(r[2], str) and r[2].startswith("h")
        ]
        if not hours:
            hours.extend(str(r[2]).strip() for r in data)
    for bus, sc_map in power_cols.items():
        for sc, c in sc_map.items():
            power[bus][sc] = [
                _num(r[c] if c < len(r) else None, f"{bus}.{sc}[{r[2]}]", 0.0)
                for r in data
            ]
    for bus, sc_map in res_cols.items():
        for sc, c in sc_map.items():
            res[bus][sc] = [
                _num(r[c] if c < len(r) else None, f"Pw.{bus}.{sc}[{r[2]}]", 0.0)
                for r in data
            ]
    return power, res


def read_workbook(path: Path | str) -> PbData:
    """Read a PB-CEP ``.xlsx`` workbook into :class:`PbData`."""
    import openpyxl  # noqa: PLC0415  (heavy optional dependency)

    p = Path(path)
    if not p.is_file():
        raise DatasetError(f"workbook not found: {p}")
    wb = openpyxl.load_workbook(p, read_only=True, data_only=True)
    try:
        needed = {"Indices&Param", "Generation", "Storage", "RES", "Network"}
        missing = needed - set(wb.sheetnames)
        if missing:
            raise DatasetError(f"{p.name}: missing sheets {sorted(missing)}")
        dem_sheet = "DemandReserveIG" if "DemandReserveIG" in wb.sheetnames else "DemIG"
        sheets = {
            name: [list(r) for r in wb[name].iter_rows(values_only=True)]
            for name in [*needed, dem_sheet, "DemIG_sp"]
            if name in wb.sheetnames
        }
    finally:
        wb.close()

    buses, params, probs, gi, gtech = _parse_params(sheets["Indices&Param"])
    res_units = _parse_res(sheets["RES"], gi)
    res_names = frozenset(r.name for r in res_units)
    hours: list[str] = []
    demand, res_output = _parse_series(sheets[dem_sheet], hours, res_names=res_names)
    sp_dem: dict[str, dict[str, list[float]]] = {}
    sp_res: dict[str, dict[str, list[float]]] = {}
    if "DemIG_sp" in sheets:
        sp_dem, sp_res = _parse_series(
            sheets["DemIG_sp"], [], subperiod=True, res_names=res_names
        )
    known_buses = set(buses) | set(gi.values())
    for br in _parse_network(sheets["Network"]):
        known_buses.update((br.bus_from, br.bus_to))
    ordered_buses = [b for b in buses if b in known_buses]
    ordered_buses += sorted(known_buses - set(ordered_buses))
    if not ordered_buses:
        raise DatasetError(f"{p.name}: no buses found")
    return PbData(
        name=p.stem,
        hours=hours,
        buses=ordered_buses,
        scenarios=list(probs),
        scenario_prob=probs,
        demand=demand,
        res_output=res_output,
        subperiod_demand=sp_dem,
        subperiod_res=sp_res,
        subperiods_per_hour=int(round(params.get("pSubPer", 12.0))),
        thermal=_parse_thermal(sheets["Generation"], gi, gtech),
        storage=_parse_storage(sheets["Storage"], gi),
        res=res_units,
        branches=_parse_network(sheets["Network"]),
        params=params,
    )
