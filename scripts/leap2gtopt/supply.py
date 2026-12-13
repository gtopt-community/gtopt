# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""LEAP Transformation processes and Resources -> supply-side records.

LEAP tree conventions read here::

    Transformation\\<Module>\\Processes\\<Process>                  capacity,
        efficiency, availability, costs, lifetime, merit order
    Transformation\\<Module>\\Processes\\<Process>\\Feedstock Fuels\\<Fuel>
        feedstock share (%)
    Transformation\\<Module>\\Output Fuels\\<Fuel>                   output fuel
    Resources\\Primary|Secondary\\<Fuel>                             import /
        indigenous / export cost per unit of energy

Spanish names (``Procesos``, ``Combustibles de Insumo``, ``Combustibles
de Salida``, ``Recursos\\Primarios``) are accepted.  Regions are summed
for capacities and averaged for costs (level 1 is one national node).
A process with more than one output fuel, or more than one feedstock on
a carrier that is not ``pending``, is a multi-input/multi-output
technology: gtopt converters are 1-in/1-out today, so it is marked and
skipped (see the docs, "gaps").
"""

from __future__ import annotations

import logging
import re
from collections import defaultdict
from collections.abc import Callable, Sequence
from dataclasses import dataclass, field

import numpy as np

from leap2gtopt.demand import DemandIssues, SeriesResolver
from leap2gtopt.fuels import FuelCatalog
from leap2gtopt.model import LeapData
from leap2gtopt.units import UnitError, energy_factor, fold

__all__ = ["Process", "Supply", "cost_per_mw", "cost_per_mwh", "read_supply"]

MeanFn = Callable[[str, tuple[str, ...], str], tuple[np.ndarray, "str | None"]]

logger = logging.getLogger(__name__)

_PROCESSES = {fold(x) for x in ("Processes", "Procesos")}
_FEEDSTOCK = {fold(x) for x in ("Feedstock Fuels", "Combustibles de Insumo", "Insumos")}
_OUTPUTS = {fold(x) for x in ("Output Fuels", "Combustibles de Salida", "Productos")}
_POWER = {
    "w": 1e-6,
    "kw": 1e-3,
    "mw": 1.0,
    "gw": 1e3,
    "kilowatt": 1e-3,
    "megawatt": 1.0,
    "gigawatt": 1e3,
    "watt": 1e-6,
}
_MWH_TJ = 3.6e-3


@dataclass
class Process:
    """One Transformation process (yearly series aligned to ``years``)."""

    module: str
    name: str
    outputs: list[str]
    feedstocks: dict[str, np.ndarray]
    capacity_mw: np.ndarray
    efficiency: np.ndarray  # fraction
    availability: np.ndarray  # fraction
    capital_cost: float | None = None  # $/MW
    fixed_om_cost: float | None = None  # $/MW-year
    variable_om_cost: float = 0.0  # $/MWh output
    lifetime: float | None = None
    multi_output: bool = False


@dataclass
class Supply:
    """Processes and resource costs ($ / TJ) of an area."""

    processes: list[Process] = field(default_factory=list)
    resource_cost: dict[str, np.ndarray] = field(default_factory=dict)
    issues: DemandIssues = field(default_factory=DemandIssues)


def _den(unit: str | None) -> str | None:
    if unit is None or "/" not in unit:
        return None
    return unit.split("/", 1)[1].strip()


def cost_per_mw(unit: str | None) -> float:
    """Factor to $/MW of a capacity cost unit (``USD/kW`` -> 1000)."""
    den = _den(unit)
    if den is None:
        return 1.0
    key = fold(re.sub(r"^(?:u\.?s\.? )?", "", den))
    if key in _POWER:
        return 1.0 / _POWER[key]
    raise UnitError(f"capacity cost unit {unit!r}")


def cost_per_mwh(unit: str | None) -> float:
    """Factor to $/MWh of an energy cost unit (``USD/GJ`` -> 3.6)."""
    den = _den(unit)
    if den is None:
        return 1.0
    return _MWH_TJ / energy_factor(den)


def _kind(path: Sequence[str]) -> tuple[str, str, str | None]:
    """(module, process-or-section, fuel) of a Transformation path."""
    module = path[0] if path else ""
    if len(path) >= 3 and fold(path[1]) in _PROCESSES:
        fuel = path[4] if len(path) >= 5 and fold(path[3]) in _FEEDSTOCK else None
        return module, path[2], fuel
    if len(path) >= 3 and fold(path[1]) in _OUTPUTS:
        return module, "<output>", path[2]
    return module, "", None


def read_supply(
    data: LeapData,
    catalog: FuelCatalog,
    scenario: str | None,
    years: Sequence[int],
    base_year: int | None = None,
) -> Supply:
    """Processes and resource costs of the selected scenario."""
    # pylint: disable=too-many-locals
    sup = Supply()
    records = [
        r for r in data.records if r.root in {"transformation", "resources", "key"}
    ]
    res = SeriesResolver(
        records, data.chain(scenario), years, base_year or years[0], sup.issues
    )
    regions: list[str | None] = [
        *sorted({r.region for r in records if r.region is not None})
    ] or [None]
    n = len(years)

    def total(
        root: str, path: tuple[str, ...], var: str
    ) -> tuple[np.ndarray, str | None]:
        out = np.zeros(n)
        unit = None
        hit = False
        for region in regions:
            ser = res.series(root, path, var, region)
            if ser is not None:
                out += np.nan_to_num(ser.values)
                unit, hit = ser.unit, True
        return (out if hit else np.full(n, np.nan)), unit

    def mean(
        root: str, path: tuple[str, ...], var: str
    ) -> tuple[np.ndarray, str | None]:
        vals, unit = total(root, path, var)
        return vals / max(
            1, sum(1 for r in regions if res.series(root, path, var, r) is not None)
        ), unit

    outputs: dict[str, list[str]] = defaultdict(list)
    procs: dict[tuple[str, str], dict[str, tuple[str, ...]]] = defaultdict(dict)
    for rec in records:
        if rec.root != "transformation":
            continue
        module, proc, fuel = _kind(rec.branch)
        if proc == "<output>" and fuel:
            fkey = _fuel_key(catalog, fuel, sup)
            if fkey not in outputs[module]:
                outputs[module].append(fkey)
        elif proc:
            procs[(module, proc)][fuel or ""] = rec.branch

    for (module, name), parts in sorted(procs.items()):
        path = parts.get("") or next(iter(parts.values()))[:3]
        cap, _ = total("transformation", path, "exogenous_capacity")
        eff, _ = mean("transformation", path, "process_efficiency")
        avail, _ = mean("transformation", path, "max_availability")
        feeds: dict[str, np.ndarray] = {}
        for fuel, fpath in parts.items():
            if fuel:
                share, _ = mean("transformation", fpath, "feedstock_share")
                feeds[_fuel_key(catalog, fuel, sup)] = (
                    np.nan_to_num(share, nan=100.0) / 100.0
                )
        process = Process(
            module=module,
            name=name,
            outputs=list(outputs.get(module, [])),
            feedstocks=feeds,
            capacity_mw=np.nan_to_num(cap),
            efficiency=np.nan_to_num(eff, nan=100.0) / 100.0,
            availability=np.nan_to_num(avail, nan=100.0) / 100.0,
        )
        process.multi_output = len(process.outputs) > 1
        _costs(process, path, mean, sup)
        sup.processes.append(process)
        if process.multi_output:
            sup.issues.add("multi-output process (skipped)", f"{module}\\{name}")
        if not process.outputs:
            sup.issues.add("process without output fuel", f"{module}\\{name}")

    for rec in records:
        if rec.root != "resources" or not rec.branch:
            continue
        fkey = _fuel_key(catalog, rec.branch[-1], sup)
        if fkey in sup.resource_cost or rec.variable not in {
            "import_cost",
            "indigenous_cost",
        }:
            continue
        best = None
        for var in ("indigenous_cost", "import_cost"):
            vals, unit = mean("resources", rec.branch, var)
            if np.isnan(vals).all():
                continue
            try:
                per_tj = 1.0 / energy_factor(_den(unit) or "") if _den(unit) else 1.0
            except UnitError:
                sup.issues.add("resource cost unit", f"{unit!r} at {rec.path}")
                continue
            cost = np.nan_to_num(vals) * per_tj
            best = cost if best is None else np.minimum(best, cost)
        if best is not None:
            sup.resource_cost[fkey] = best
    return sup


def _costs(proc: Process, path: tuple[str, ...], mean: MeanFn, sup: Supply) -> None:
    for var, attr, conv in (
        ("capital_cost", "capital_cost", cost_per_mw),
        ("fixed_om_cost", "fixed_om_cost", cost_per_mw),
        ("variable_om_cost", "variable_om_cost", cost_per_mwh),
        ("lifetime", "lifetime", None),
    ):
        vals, unit = mean("transformation", path, var)
        if np.isnan(vals).all():
            continue
        try:
            factor = conv(unit) if conv else 1.0
        except UnitError:
            sup.issues.add("cost unit", f"{unit!r} at {proc.module}\\{proc.name}")
            continue
        setattr(proc, attr, float(np.nanmean(vals)) * factor)


def _fuel_key(catalog: FuelCatalog, label: str, sup: Supply) -> str:
    fuel = catalog.resolve(label)
    if fuel is None:
        sup.issues.add("unmapped fuel", label)
        return f"unmapped:{label}"
    return fuel.key
