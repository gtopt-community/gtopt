# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build a gtopt planning case from parsed OSeMOSYS data.

Mapping (docs/design/osemosys-mapping.md):

* YEAR -> stage (one per year), TIMESLICE -> block
  (``duration = YearSplit * 8760 h``); stage ``discount_factor`` =
  ``(1+r)^-(k+0.5)`` (OSeMOSYS ``DiscountFactorMid``),
  ``annual_discount_rate = 0``.
* gtopt power unit = PJ/yr (an OSeMOSYS ``RateOfActivity``), so one
  block's energy is ``rate * hours`` and 1 PJ = 8760 energy units.
* FUEL -> CommodityNode (Bus for the electric fuels).
* TECHNOLOGY -> CarrierProcess (inputs/outputs per mode, storage
  links as flows to the storage's node); capacity in the OSeMOSYS
  capacity unit (GW) through ``capacity_to_activity``.
* STORAGE -> CommodityNode + CommodityStorage.
* SpecifiedAnnualDemand -> fixed CommodityDemand (``lmin = lmax``);
  AccumulatedAnnualDemand -> CommodityDemand with ``min_energy``.
* ReserveMargin -> one UserConstraint per group of years.
"""

from __future__ import annotations

import logging
from dataclasses import dataclass, field
from typing import Any

from osemosys2gtopt._costs import (
    capital_multiplier,
    discount_factor_mid,
    gtopt_annual_capcost,
)
from osemosys2gtopt._reader import OsemosysData

logger = logging.getLogger("osemosys2gtopt")

HOURS_PER_YEAR = 8760.0
#: TotalAnnualMaxCapacity at or above this is "no limit" (UTOPIA: 999999999).
UNLIMITED = 1.0e8
#: Expansion modules per stage when OSeMOSYS gives no investment limit.
DEFAULT_EXPMOD = 1.0e4
#: A VariableCost [cost / activity unit] at or above this marks a penalty
#: technology (an unmet-service backstop: UTOPIA RHu / RLu / TXu, 99999).
PENALTY_THRESHOLD = 1.0e4
#: Default cap of a penalty cost, in multiples of the largest real
#: marginal cost of the model (see ``ConvertOptions.unmet_cost_factor``).
DEFAULT_UNMET_COST_FACTOR = 100.0


@dataclass
class ConvertOptions:
    """Options of the conversion."""

    name: str = "osemosys"
    region: str | None = None
    electric_fuels: tuple[str, ...] = ("ELC",)
    reserve_margin: bool = True
    #: OSeMOSYS balances are ``production >= demand + use`` (EBa9-EBb4):
    #: add a zero-cost ``<fuel>_dump`` sink per fuel so the gtopt
    #: equality balances keep that free disposal.
    free_disposal: bool = True
    expmod: float = DEFAULT_EXPMOD
    #: Cap the cost of the penalty technologies (VariableCost >=
    #: ``PENALTY_THRESHOLD``) at this many times the largest real marginal
    #: cost (variable plus annualised capital and fixed cost per activity
    #: unit).  A 99999 penalty is a Big-M that stretches the objective
    #: range to ~1e11; 100x keeps it unused whenever real supply exists,
    #: so the optimum is the same.  ``None`` keeps the data value.
    unmet_cost_factor: float | None = DEFAULT_UNMET_COST_FACTOR
    allow_unsupported: bool = False
    output_format: str = "csv"


@dataclass
class _Ctx:
    data: OsemosysData
    opts: ConvertOptions
    region: str
    years: list[int]
    slices: list[str]
    rate: float
    unsupported: list[str] = field(default_factory=list)

    def get(self, name: str, *index: Any) -> float:
        return self.data.get(name, self.region, *index)

    def per_year(self, name: str, *index: Any) -> list[float]:
        return [self.get(name, *index, y) for y in self.years]

    def per_block(self, name: str, *index: Any) -> list[list[float]]:
        return [
            [self.get(name, *index, sl, y) for sl in self.slices] for y in self.years
        ]


def _sched(values: list[float]) -> float | list[float]:
    """A scalar when every stage has the same value, else the list."""
    return values[0] if len(set(values)) == 1 else values


def _sched2(values: list[list[float]]) -> float | list[list[float]]:
    flat = {v for row in values for v in row}
    return values[0][0] if len(flat) == 1 else values


def process_modes(data: OsemosysData, region: str, tech: str) -> list[int]:
    """The modes of operation ``tech`` uses (sorted); gtopt mode ``i+1``."""
    modes = set()
    for pname in ("InputActivityRatio", "OutputActivityRatio"):
        for (r, t, _f, m, _y), v in data.entries(pname).items():
            if r == region and t == tech and v != 0.0:
                modes.add(int(m))
    for pname in ("TechnologyToStorage", "TechnologyFromStorage"):
        for (r, t, _s, m), v in data.entries(pname).items():
            if r == region and t == tech and v != 0.0:
                modes.add(int(m))
    return sorted(modes)


def _modes_of(ctx: _Ctx, tech: str) -> list[int]:
    return process_modes(ctx.data, ctx.region, tech)


def _carrier(ctx: _Ctx, fuel: str) -> str:
    return "electric" if fuel in ctx.opts.electric_fuels else "commodity"


def _ratio(ctx: _Ctx, pname: str, tech: str, fuel: str, mode: int) -> float:
    values = ctx.per_year(pname, tech, fuel, mode)
    if len(set(values)) > 1:
        ctx.unsupported.append(
            f"{pname}[{tech},{fuel},{mode}] varies by year "
            "(ProcessFlow.ratio is one number)"
        )
    return values[0]


def _flows(ctx: _Ctx, tech: str, modes: list[int]) -> tuple[list[dict], list[dict]]:
    multi = len(modes) > 1
    inputs: list[dict[str, Any]] = []
    outputs: list[dict[str, Any]] = []

    def flow(fuel: str, ratio: float, mode: int, carrier: str) -> dict[str, Any]:
        out: dict[str, Any] = {"node_carrier": carrier, "node": fuel, "ratio": ratio}
        if multi:
            out["mode"] = modes.index(mode) + 1
        return out

    for mode in modes:
        for fuel in ctx.data.sets["FUEL"]:
            for pname, side in (
                ("InputActivityRatio", inputs),
                ("OutputActivityRatio", outputs),
            ):
                if any(v != 0.0 for v in ctx.per_year(pname, tech, fuel, mode)):
                    ratio = _ratio(ctx, pname, tech, fuel, mode)
                    side.append(flow(fuel, ratio, mode, _carrier(ctx, fuel)))
        for storage in ctx.data.sets["STORAGE"]:
            if ctx.get("TechnologyFromStorage", tech, storage, mode) != 0.0:
                ratio = ctx.get("TechnologyFromStorage", tech, storage, mode)
                inputs.append(flow(storage, ratio, mode, "commodity"))
            if ctx.get("TechnologyToStorage", tech, storage, mode) != 0.0:
                ratio = ctx.get("TechnologyToStorage", tech, storage, mode)
                outputs.append(flow(storage, ratio, mode, "commodity"))
    return inputs, outputs


def _check_unsupported_tech(ctx: _Ctx, tech: str) -> None:
    limits = {
        "AvailabilityFactor": 1.0,
        "TotalAnnualMinCapacityInvestment": 0.0,
        "TotalTechnologyAnnualActivityLowerLimit": 0.0,
    }
    for pname, neutral in limits.items():
        if any(v != neutral for v in ctx.per_year(pname, tech)):
            ctx.unsupported.append(f"{pname}[{tech}]")
    if any(
        v >= 0.0 for v in ctx.per_year("TotalTechnologyAnnualActivityUpperLimit", tech)
    ):
        ctx.unsupported.append(f"TotalTechnologyAnnualActivityUpperLimit[{tech}]")
    if ctx.get("TotalTechnologyModelPeriodActivityUpperLimit", tech) >= 0.0:
        ctx.unsupported.append(f"TotalTechnologyModelPeriodActivityUpperLimit[{tech}]")
    if ctx.get("TotalTechnologyModelPeriodActivityLowerLimit", tech) != 0.0:
        ctx.unsupported.append(f"TotalTechnologyModelPeriodActivityLowerLimit[{tech}]")
    for emission in ctx.data.sets["EMISSION"]:
        for y in ctx.years:
            if ctx.get("EmissionsPenalty", emission, y) != 0.0:
                ctx.unsupported.append(f"EmissionsPenalty[{emission},{y}]")
                return


def _process(ctx: _Ctx, uid: int, tech: str) -> dict[str, Any]:
    _check_unsupported_tech(ctx, tech)
    modes = _modes_of(ctx, tech)
    inputs, outputs = _flows(ctx, tech, modes)
    proc: dict[str, Any] = {"uid": uid, "name": tech}
    if inputs:
        proc["inputs"] = inputs
    if outputs:
        proc["outputs"] = outputs

    # Variable cost per unit of activity [$/PJ] -> per PJ/yr-hour.
    used_modes = modes or [1]
    vcosts = [ctx.per_year("VariableCost", tech, m) for m in used_modes]
    if any(v != vcosts[0] for v in vcosts[1:]):
        ctx.unsupported.append(f"VariableCost[{tech}] differs between modes")
    proc["vcost"] = _sched([v / HOURS_PER_YEAR for v in vcosts[0]])

    capital = ctx.per_year("CapitalCost", tech)
    fixed = ctx.per_year("FixedCost", tech)
    residual = ctx.per_year("ResidualCapacity", tech)
    capmax = ctx.per_year("TotalAnnualMaxCapacity", tech)
    capmin = ctx.per_year("TotalAnnualMinCapacity", tech)
    max_inv = ctx.per_year("TotalAnnualMaxCapacityInvestment", tech)
    has_capmax = any(0.0 <= v < UNLIMITED for v in capmax)
    has_capacity = (
        any(capital) or any(fixed) or any(residual) or has_capmax or any(capmin)
    )
    if not has_capacity:
        # Free capacity (imports, slack technologies): no capacity row.
        return proc

    life = ctx.get("OperationalLife", tech)
    cta = ctx.get("CapacityToActivityUnit", tech)
    if cta != 1.0:
        proc["capacity_to_activity"] = cta
    cf = ctx.per_block("CapacityFactor", tech)
    if any(v != 1.0 for row in cf for v in row):
        proc["capacity_factor"] = _sched2(cf)
    if any(residual):
        proc["capacity"] = _sched(residual)
    unit = ctx.get("CapacityOfOneTechnologyUnit", tech, ctx.years[0])
    proc["expcap"] = unit if unit > 0.0 else 1.0
    if unit > 0.0:
        proc["integer_expmod"] = True
    proc["expmod"] = _sched(
        [
            (v / proc["expcap"]) if v >= 0.0 else ctx.opts.expmod / proc["expcap"]
            for v in max_inv
        ]
    )
    if has_capmax:
        big = ctx.opts.expmod + max(residual)
        proc["capmax"] = _sched([v if 0.0 <= v < UNLIMITED else big for v in capmax])
    if any(capmin):
        proc["capmin"] = _sched(capmin)
    if any(fixed):
        proc["annual_fixed_cost"] = _sched(fixed)
    rate_idv = (
        ctx.get("DiscountRateIdv", tech)
        if ctx.data.entries("DiscountRateIdv")
        else ctx.rate
    )
    mult = capital_multiplier(ctx.rate, rate_idv, life)
    if any(capital):
        proc["annual_capcost"] = _sched(
            [gtopt_annual_capcost(c * mult, ctx.rate, life) for c in capital]
        )
    proc["lifetime"] = life
    return proc


def _max_variable_cost(ctx: _Ctx, tech: str) -> float:
    """Largest VariableCost of ``tech`` over its modes and years."""
    modes = _modes_of(ctx, tech) or [1]
    return max(max(ctx.per_year("VariableCost", tech, m)) for m in modes)


def real_marginal_cost(ctx: _Ctx, tech: str) -> float:
    """Upper bound of the cost of one activity unit of ``tech``.

    Largest VariableCost plus, per year, the annualised capital cost and
    the fixed cost of the capacity that unit needs (divided by
    ``CapacityToActivityUnit`` times the smallest positive capacity
    factor of the year).
    """
    vcost = _max_variable_cost(ctx, tech)
    life = ctx.get("OperationalLife", tech)
    cta = ctx.get("CapacityToActivityUnit", tech)
    rate_idv = (
        ctx.get("DiscountRateIdv", tech)
        if ctx.data.entries("DiscountRateIdv")
        else ctx.rate
    )
    mult = capital_multiplier(ctx.rate, rate_idv, life)
    capacity_cost = 0.0
    for y, row in zip(ctx.years, ctx.per_block("CapacityFactor", tech), strict=True):
        annual = ctx.get("FixedCost", tech, y)
        capital = ctx.get("CapitalCost", tech, y)
        if capital:
            annual += gtopt_annual_capcost(capital * mult, ctx.rate, life)
        positive = [v for v in row if v > 0.0]
        if annual > 0.0 and positive and cta > 0.0:
            capacity_cost = max(capacity_cost, annual / (cta * min(positive)))
    return vcost + capacity_cost


def _cap_penalties(ctx: _Ctx, processes: list[dict[str, Any]]) -> None:
    """Cap the penalty technologies' vcost (``unmet_cost_factor``)."""
    factor = ctx.opts.unmet_cost_factor
    if factor is None:
        return
    if factor <= 0.0:
        raise ValueError(f"unmet_cost_factor {factor} must be > 0")
    techs = [str(t) for t in ctx.data.sets["TECHNOLOGY"]]
    penalty = {t for t in techs if _max_variable_cost(ctx, t) >= PENALTY_THRESHOLD}
    real = [real_marginal_cost(ctx, t) for t in techs if t not in penalty]
    if not penalty or not real or max(real) <= 0.0:
        return
    cap = factor * max(real)
    for proc in processes:
        name = proc["name"]
        if name in penalty and _max_variable_cost(ctx, name) > cap:
            proc["vcost"] = cap / HOURS_PER_YEAR
            logger.info(
                "%s: penalty VariableCost capped at %.6g (%g x the largest "
                "real marginal cost %.6g)",
                name,
                cap,
                factor,
                max(real),
            )


def _simulation(ctx: _Ctx) -> dict[str, Any]:
    blocks: list[dict[str, Any]] = []
    stages: list[dict[str, Any]] = []
    for k, y in enumerate(ctx.years):
        first = len(blocks)
        for sl in ctx.slices:
            hours = ctx.data.get("YearSplit", sl, y) * HOURS_PER_YEAR
            blocks.append(
                {"uid": len(blocks) + 1, "name": f"{y}_{sl}", "duration": hours}
            )
        stages.append(
            {
                "uid": k + 1,
                "name": str(y),
                "first_block": first,
                "count_block": len(ctx.slices),
                "discount_factor": discount_factor_mid(ctx.rate, k),
            }
        )
    return {
        "block_array": blocks,
        "stage_array": stages,
        "scenario_array": [{"uid": 1, "probability_factor": 1}],
        # Discounting lives in the stage discount_factor (mid-year).
        "annual_discount_rate": 0.0,
    }


def _demands(ctx: _Ctx) -> tuple[list[dict], list[dict]]:
    """CommodityDemand / (electric) Demand elements."""
    commodity: list[dict[str, Any]] = []
    electric: list[dict[str, Any]] = []
    for fuel in ctx.data.sets["FUEL"]:
        annual = ctx.per_year("SpecifiedAnnualDemand", fuel)
        accumulated = ctx.per_year("AccumulatedAnnualDemand", fuel)
        if any(annual):
            rates = [
                [
                    ctx.get("SpecifiedAnnualDemand", fuel, y)
                    * ctx.get("SpecifiedDemandProfile", fuel, sl, y)
                    / ctx.data.get("YearSplit", sl, y)
                    for sl in ctx.slices
                ]
                for y in ctx.years
            ]
            if fuel in ctx.opts.electric_fuels:
                electric.append(
                    {
                        "uid": len(electric) + 1,
                        "name": f"{fuel}_demand",
                        "bus": fuel,
                        "lmax": rates,
                    }
                )
            else:
                commodity.append(
                    {
                        "uid": len(commodity) + 1,
                        "name": f"{fuel}_demand",
                        "commodity_node": fuel,
                        "lmin": rates,
                        "lmax": rates,
                    }
                )
        if any(accumulated):
            if fuel in ctx.opts.electric_fuels:
                ctx.unsupported.append(f"AccumulatedAnnualDemand[{fuel}] (electric)")
                continue
            commodity.append(
                {
                    "uid": len(commodity) + 1,
                    "name": f"{fuel}_annual_demand",
                    "commodity_node": fuel,
                    "min_energy": _sched([a * HOURS_PER_YEAR for a in accumulated]),
                }
            )
    return commodity, electric


def _storages(ctx: _Ctx) -> list[dict[str, Any]]:
    out: list[dict[str, Any]] = []
    for s in ctx.data.sets["STORAGE"]:
        if any(ctx.per_year("CapitalCostStorage", s)):
            ctx.unsupported.append(f"CapitalCostStorage[{s}] (storage expansion)")
        emax = [v * HOURS_PER_YEAR for v in ctx.per_year("ResidualStorageCapacity", s)]
        emin = [
            f * e
            for f, e in zip(ctx.per_year("MinStorageCharge", s), emax, strict=True)
        ]
        storage: dict[str, Any] = {
            "uid": len(out) + 1,
            "name": s,
            "commodity_node": s,
            "emax": _sched(emax),
            "eini": ctx.get("StorageLevelStart", s) * HOURS_PER_YEAR,
        }
        if any(emin):
            storage["emin"] = _sched(emin)
        out.append(storage)
    return out


def _term(coef: float, element: str, attr: str) -> str:
    return f"{coef:.12g} * carrier_process('{element}').{attr}"


def _pampl_stage_set(stage_uids: list[int]) -> str:
    """PAMPL stage domain: ``a..b`` when contiguous, else ``{a, b, ...}``."""
    first, last = stage_uids[0], stage_uids[-1]
    if stage_uids == list(range(first, last + 1)):
        return f"{first}..{last}"
    return "{" + ", ".join(str(s) for s in stage_uids) + "}"


def _reserve_margin(ctx: _Ctx, processes: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """OSeMOSYS RM1-RM3 as user constraints (one per group of years)."""
    with_capacity = {p["name"] for p in processes if "lifetime" in p}
    groups: dict[str, list[int]] = {}
    for k, y in enumerate(ctx.years):
        margin = ctx.data.get("ReserveMargin", ctx.region, y)
        fuels = [
            f
            for f in ctx.data.sets["FUEL"]
            if ctx.get("ReserveMarginTagFuel", f, y) != 0.0
        ]
        if margin <= 0.0 or not fuels:
            continue
        lhs: list[str] = []
        free = False
        for t in ctx.data.sets["TECHNOLOGY"]:
            tag = ctx.get("ReserveMarginTagTechnology", t, y)
            if tag == 0.0:
                continue
            if t not in with_capacity:
                free = True  # capacity is free: the margin cannot bind
                break
            coef = tag * ctx.get("CapacityToActivityUnit", t)
            lhs.append(_term(coef, t, "capainst"))
        if free or not lhs:
            logger.warning("year %s: reserve margin skipped (free capacity)", y)
            continue
        rhs: list[str] = []
        for t in ctx.data.sets["TECHNOLOGY"]:
            modes = _modes_of(ctx, t)
            for m in modes:
                ratio = sum(ctx.get("OutputActivityRatio", t, f, m, y) for f in fuels)
                if ratio == 0.0:
                    continue
                attr = (
                    "activity"
                    if modes.index(m) == 0
                    else (f"activity_{modes.index(m) + 1}")
                )
                rhs.append(_term(ratio * margin, t, attr))
        expr = " + ".join(lhs) + " - (" + " + ".join(rhs) + ") >= 0"
        groups.setdefault(expr, []).append(k + 1)
    out: list[dict[str, Any]] = []
    for expr, stage_uids in groups.items():
        out.append(
            {
                "uid": len(out) + 1,
                "name": f"reserve_margin_{len(out) + 1}",
                "expression": f"{expr}, for(stage in {_pampl_stage_set(stage_uids)})",
            }
        )
    return out


def convert(data: OsemosysData, opts: ConvertOptions | None = None) -> dict[str, Any]:
    """Return the gtopt planning (JSON-ready dict) of an OSeMOSYS model."""
    opts = opts or ConvertOptions()
    regions = [str(r) for r in data.sets["REGION"]]
    region = opts.region or (regions[0] if len(regions) == 1 else None)
    if region is None:
        raise ValueError(
            f"{len(regions)} regions {regions}: pass --region "
            "(multi-region trade is not mapped)"
        )
    ctx = _Ctx(
        data=data,
        opts=opts,
        region=region,
        years=data.years,
        slices=[str(s) for s in data.sets["TIMESLICE"]],
        rate=data.get("DiscountRate", region),
    )
    method = int(data.get("DepreciationMethod", region))
    if method != 1 and ctx.rate != 0.0:
        ctx.unsupported.append(
            "DepreciationMethod=2 with DiscountRate>0 (straight-line salvage "
            "has no annuity equivalent)"
        )
    for emission in data.sets["EMISSION"]:
        for y in ctx.years:
            if data.get("AnnualEmissionLimit", region, emission, y) >= 0.0:
                ctx.unsupported.append(f"AnnualEmissionLimit[{emission},{y}]")
                break
        if data.get("ModelPeriodEmissionLimit", region, emission) >= 0.0:
            ctx.unsupported.append(f"ModelPeriodEmissionLimit[{emission}]")

    processes = [
        _process(ctx, i + 1, str(t)) for i, t in enumerate(data.sets["TECHNOLOGY"])
    ]
    _cap_penalties(ctx, processes)
    commodity_demands, electric_demands = _demands(ctx)
    storages = _storages(ctx)

    fuels = [str(f) for f in data.sets["FUEL"]]
    buses = [
        {"uid": i + 1, "name": f}
        for i, f in enumerate(f for f in fuels if f in opts.electric_fuels)
    ]
    nodes = [
        {"uid": i + 1, "name": n}
        for i, n in enumerate(
            [f for f in fuels if f not in opts.electric_fuels]
            + [str(s) for s in data.sets["STORAGE"]]
        )
    ]

    system: dict[str, Any] = {"name": opts.name}
    if buses:
        system["bus_array"] = buses
    if electric_demands:
        system["demand_array"] = electric_demands
    system["commodity_node_array"] = nodes
    if storages:
        system["commodity_storage_array"] = storages
    if commodity_demands:
        system["commodity_demand_array"] = commodity_demands
    if opts.free_disposal:
        for fuel in fuels:
            processes.append(
                {
                    "uid": len(processes) + 1,
                    "name": f"{fuel}_dump",
                    "type": "free_disposal",
                    "inputs": [
                        {
                            "node_carrier": _carrier(ctx, fuel),
                            "node": fuel,
                            "ratio": 1.0,
                        }
                    ],
                }
            )
    system["carrier_process_array"] = processes
    if opts.reserve_margin:
        constraints = _reserve_margin(ctx, processes)
        if constraints:
            system["user_constraint_array"] = constraints

    if ctx.unsupported:
        msg = "unsupported OSeMOSYS inputs: " + "; ".join(sorted(set(ctx.unsupported)))
        if not opts.allow_unsupported:
            raise NotImplementedError(msg + " (--allow-unsupported ignores them)")
        logger.warning("%s", msg)

    return {
        # scale_objective = 1: UTOPIA costs are M$ (objective ~3e4) and many
        # vcosts are tiny (1e-5 M$/PJ / 8760 h ~ 1e-9 per rate-hour); the
        # default 1000 would push them under the solvers' optimality
        # tolerance.  gtopt's scale_objective helps only large costs.
        "options": {
            "output_format": opts.output_format,
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": True,
                "use_kirchhoff": False,
                "scale_objective": 1,
            },
        },
        "simulation": _simulation(ctx),
        "system": system,
    }
