# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PB-CEP dataset → gtopt generation-expansion + UC planning case.

Mapping of the Power-Based GEP model (Tejada-Arango & Morales-España,
IEEE DataPort ``10.21227/rekw-2362``):

* Thermal plants → one ``Generator`` per unit (``<plant>_u<k>``, integer
  build ``expcap = MaxProd``, ``expmod = 1``, ``annual_capcost`` as
  published — gtopt prorates it by ``stage.duration() / 8760``) + its own
  ``Commitment`` (minimum stable output, no-load cost, hot/warm/cold
  start tiers, SU/SD trajectories).
* Storage candidates (PSH, CAES, Li-ION, FES) → ``Battery`` with integer
  power and energy modules coupled by ``energy_power_ratio``.
* Wind / solar → ``Generator`` + ``GeneratorProfile`` (per-scenario 5-min
  or hourly profiles; free curtailment when ``pRESCurtCost = 0``).
* Secondary up/down reserve (``p2ndResUPPerc`` / ``p2ndResDWPerc`` of the
  total load) → one system ``ReserveZone``: inline ``urreq`` / ``drreq``
  for one scenario, or ``urreq_planes`` / ``drreq_planes`` with
  ``demand_coef = pct`` and ``demand_load_factor = 1`` for several
  scenarios (evaluated on each scenario's load).
* CO2 price (``pCO2Price``) → ``EmissionZone`` over direct emissions
  ``CO2EmissFact [kg/GJ] × SlopeVarCost [GJ/MWh] / 1000``, on the energy
  only as in eq. (1) of the paper.  ``--noload-co2`` also prices the CO2
  of the no-load heat (``InterVarCost`` [GJ/h] while committed) in
  ``Commitment.noload_cost``; the zone's tonnage never counts it.
* Reserve offers → limited to what a unit ramps in ``--reserve-minutes``
  (tau = 5 min in the paper); storage reserve is also limited by two hours
  of stored energy (``reserve_sustain_hours``).
* Meshed AC branches → DC Kirchhoff ``Line`` (``reactance = X``,
  ``tmax = Pmax``); the neighbour interchanges of the NL case
  (:data:`BORDER_BUSES`) are signed nodal demands like every ``Power.*``
  column: positive = withdrawal at the neighbour (export), negative =
  injection (import).
"""

from __future__ import annotations

import logging
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from gtopt_shared.json_planning import write_planning
from gtopt_shared.system_builder import (
    check_commitment_pmin,
    commitment,
    demand,
    element,
    generator,
    reserve_provision,
    reserve_zone,
)

from pbcep2gtopt._reader import PbData, ThermalUnit

logger = logging.getLogger(__name__)

ZONE = "system"

#: Neighbour buses of the NL-2040 workbook.  Their ``Power.<bus>`` column is
#: a fixed net interchange, not a load: it takes no secondary reserve.
BORDER_BUSES = frozenset({"BE", "DE", "DKw", "GB", "NOs"})


@dataclass
class CaseOptions:
    """Conversion options (see the CLI)."""

    name: str = "pbcep_case"
    subperiods: int = 1
    formulation: str = "power"
    investment: bool = True
    relax_uc: bool = False
    relax_investment: bool = False
    demand_fail_cost: float | None = None
    scale_objective: float = 1000.0
    reserve_shortage_cost: float | None = None
    #: Price the CO2 of the no-load heat; the paper's eq. (1) does not.
    noload_co2: bool = False
    #: Delivery time of the reserve [min] (tau of the paper); 0 = no limit.
    reserve_minutes: float = 5.0
    #: Reserve and hourly ramp share the ramp of ``reserve_minutes``.
    reserve_ramp_coupling: bool = False


def _aggregate(values: list[float], subperiods: int) -> list[float]:
    """Average 5-min sub-period series into ``subperiods`` blocks per hour."""
    if subperiods == 1:
        return list(values)
    if len(values) % subperiods != 0:
        raise ValueError(
            f"series length {len(values)} is not divisible by {subperiods} subperiods/h"
        )
    return [
        sum(values[i : i + subperiods]) / subperiods
        for i in range(0, len(values), subperiods)
    ]


def _thermal_trajectory(cap: float, duration: float | None) -> list[float] | None:
    """Linear boundary-power ramp of ``duration`` hours up to ``cap`` [MW]."""
    if not duration or duration <= 1.0 + 1e-9 or cap <= 0.0:
        return None
    steps = int(round(duration))
    if abs(steps - duration) > 1e-6 or steps < 2:
        return None
    return [cap * j / steps for j in range(1, steps)]


def _thermal_commitment(
    u: ThermalUnit, opts: CaseOptions, co2_price: float = 0.0
) -> dict[str, Any]:
    min_up = max(1.0, u.min_up)
    min_down = max(1.0, u.min_down)
    dt_su = u.down_times_for_su
    hot_time = dt_su[1] if dt_su[1] is not None else (min_down + 1.0)
    if hot_time <= min_down:
        hot_time = min_down + 1.0
    has_cold = u.su_costs[2] is not None and dt_su[2] is not None
    cold_time = float(dt_su[2]) if has_cold and dt_su[2] is not None else hot_time + 1e6
    cold_time = max(cold_time, hot_time)

    fields: dict[str, Any] = {
        "pmin": u.pmin,
        # The slope CO2 is the generator's emission_rate.  Eq. (1) of the
        # paper charges the CO2 on the energy only; --noload-co2 adds the
        # CO2 of the no-load heat.
        "noload_cost": u.fix_cost
        + (
            co2_price * u.co2_kg_per_gj * u.inter_var_cost / 1000.0
            if opts.noload_co2
            else 0.0
        ),
        "startup_cost": u.start_cost(0),
        "shutdown_cost": u.shutdown_cost * u.fuel_cost,
        "min_up_time": min_up,
        "min_down_time": min_down,
        "initial_status": 1 if u.ini_units > 0 else 0,
        # The workbook has no up / down history: every unit has been in
        # its initial status long enough (no min up / down carry-over).
        "initial_hours": max(min_up, min_down),
        "ramp_up": min(u.pmax - u.pmin, u.ramp_up),
        "ramp_down": min(u.pmax - u.pmin, u.ramp_down),
        "startup_ramp": min(u.pmax, max(u.pmin, u.su_cap)),
        "shutdown_ramp": min(u.pmax, max(u.pmin, u.sd_cap)),
        "hot_start_cost": u.start_cost(0),
        "warm_start_cost": u.start_cost(1),
        "cold_start_cost": u.start_cost(2),
        "hot_start_time": hot_time,
        "cold_start_time": cold_time,
    }
    if opts.relax_uc:
        fields["relax"] = True
    if opts.formulation == "power":
        su_dur = u.su_durations[0] if u.su_durations[0] is not None else 1.0
        su_traj = _thermal_trajectory(fields["startup_ramp"], su_dur)
        sd_traj = _thermal_trajectory(fields["shutdown_ramp"], u.sd_duration)
        if su_traj:
            fields["startup_trajectory"] = su_traj
        if sd_traj:
            fields["shutdown_trajectory"] = sd_traj
    return commitment(0, f"uc_{u.name}", u.name, **fields)


@dataclass(frozen=True)
class _Unit:
    """One unit of a thermal cluster: its name suffix, and whether it is
    built already or a candidate module."""

    name: str
    existing: bool
    candidate: bool


def _cluster_units(u: ThermalUnit, investment: bool) -> list[_Unit]:
    """The units of a plant, each with its own commitment status.

    The paper commits an integer number of units (eq. 6, ``u <= X0 + x``):
    minimum output, no-load cost, ramps and start-ups scale with the units
    on line.  One status over all the modules charges and limits the plant
    as a single unit, whatever is built.
    """
    can_inv = investment and u.enable_invest and u.max_units > u.ini_units
    total = u.max_units if can_inv else u.ini_units
    if total <= 1:
        return [_Unit(u.name, u.ini_units > 0, can_inv and u.ini_units == 0)]
    return [
        _Unit(f"{u.name}_u{k + 1}", k < u.ini_units, k >= u.ini_units)
        for k in range(total)
    ]


def _reserve_share(ramp_per_hour: float, minutes: float) -> float:
    """Output change within *minutes* at a ramp per hour (same base)."""
    return ramp_per_hour * minutes / 60.0


def _profile_item(
    uid: int,
    name: str,
    ref_key: str,
    ref_name: str,
    profile: list[list[float]],
    scost: float,
) -> dict[str, Any]:
    """``GeneratorProfile`` / ``DemandProfile`` item (always STB 3D)."""
    return element(
        "generator_profile_array" if ref_key == "generator" else "demand_profile_array",
        uid,
        name,
        **{ref_key: ref_name},
        profile=[[row] for row in profile],
        scost=scost if scost > 0 else None,
    )


def _add_load(
    demands: list[dict[str, Any]],
    profiles: list[dict[str, Any]],
    name: str,
    bus: str,
    series: list[list[float]],
    ens_cost: float,
) -> None:
    """Append a ``Demand`` (+ ``DemandProfile`` when multi-scenario)."""
    uid = len(demands) + 1
    if len(series) == 1:
        demands.append(demand(uid, name, bus, lmax=[series[0]], fcost=ens_cost))
        return
    cap = max(max(row) for row in series)
    if cap <= 0.0:
        cap = 1.0
    # Demand.lmax is 2-D in gtopt; with a 3-D DemandProfile, fcost=0 on
    # the Demand avoids charging VOLL on (capacity - load), and the
    # profile's scost prices unserved = capacity*profile - load exactly.
    demands.append(
        demand(
            uid,
            name,
            bus,
            capacity=cap,
            fcost=0.0,
        )
    )
    prof = [[max(0.0, x) / cap for x in row] for row in series]
    profiles.append(
        _profile_item(
            10000 + len(profiles) + 1, f"dp_{name}", "demand", name, prof, ens_cost
        )
    )


def _interchange_elements(
    dem_table: dict[str, dict[str, list[float]]],
    borders: list[str],
    scen: list[str],
    sp: int,
    ens_cost: float,
    demands: list[dict[str, Any]],
    demand_profiles: list[dict[str, Any]],
) -> tuple[list[dict[str, Any]], list[list[list[float]]]]:
    """Fixed net interchange of the *borders* (signed nodal demand).

    The two directions of a border that changes sign are two elements: the
    positive part is the demand ``exp_<bus>``, the negative part the
    zero-cost injection ``imp_<bus>``; in every block one of them is zero.
    """
    gens: list[dict[str, Any]] = []
    imp_profiles: list[list[list[float]]] = []
    for b in borders:
        by_sc = dem_table[b]
        default = by_sc.get("sc00") or next(iter(by_sc.values()))
        series = [_aggregate(by_sc.get(sc, default), sp) for sc in scen]
        exports = [[max(0.0, x) for x in row] for row in series]
        imports = [[max(0.0, -x) for x in row] for row in series]
        if any(map(any, exports)):
            _add_load(demands, demand_profiles, f"exp_{b}", b, exports, ens_cost)
        cap = max(map(max, imports))
        if cap > 0.0:
            gens.append(
                generator(
                    0,
                    f"imp_{b}",
                    b,
                    pmin=0.0,
                    pmax=cap,
                    capacity=cap,
                    gcost=0.0,
                )
            )
            imp_profiles.append([[x / cap for x in row] for row in imports])
    return gens, imp_profiles


def build_case(data: PbData, opts: CaseOptions) -> dict[str, Any]:  # pylint: disable=too-many-locals,too-many-statements
    """Return the gtopt planning dict of the PB-CEP case."""
    if opts.formulation not in ("power", "energy"):
        raise ValueError("formulation must be 'power' or 'energy'")
    sp = opts.subperiods
    if sp < 1 or data.subperiods_per_hour % sp != 0:
        raise ValueError(
            f"subperiods ({sp}) must be a positive divisor of pSubPer ({data.subperiods_per_hour})"
        )
    scen = data.active_scenarios()
    if not scen:
        raise ValueError("the workbook has no scenario with positive probability")
    n_hours = len(data.hours)
    n_blocks = n_hours * sp
    block_dur = 1.0 / sp
    dem_table = data.demand
    res_table = data.res_output
    if sp > 1:
        if not data.subperiod_demand:
            raise ValueError("the workbook has no DemIG_sp sub-period table")
        dem_table = data.subperiod_demand
        res_table = data.subperiod_res
    ens_cost = (
        opts.demand_fail_cost
        if opts.demand_fail_cost is not None
        else data.params.get("pENSCost", 10000.0)
    )
    curt_cost = data.params.get("pRESCurtCost", 0.0)
    co2_price = data.params.get("pCO2Price", 0.0)
    res_up_pct = data.params.get("p2ndResUPPerc", 0.0)
    res_dw_pct = data.params.get("p2ndResDWPerc", 0.0)
    int_invest = (
        bool(int(round(data.params.get("pIntInvest", 1.0))))
        and not opts.relax_investment
    )

    buses = [
        element(
            "bus_array",
            i + 1,
            b,
            **({"reference_theta": 0.0} if i == 0 else {}),
        )
        for i, b in enumerate(data.buses)
    ]

    gens: list[dict[str, Any]] = []
    commitments: list[dict[str, Any]] = []
    profiles: list[dict[str, Any]] = []
    batteries: list[dict[str, Any]] = []
    provisions: list[dict[str, Any]] = []
    demands: list[dict[str, Any]] = []
    demand_profiles: list[dict[str, Any]] = []

    tau = opts.reserve_minutes
    for u in data.thermal:
        if not u.enable:
            continue
        for unit in _cluster_units(u, opts.investment):
            can_inv = unit.candidate
            gens.append(
                generator(
                    len(gens) + 1,
                    unit.name,
                    u.bus,
                    pmin=0.0,
                    # A candidate's ceiling is its built capacity.
                    pmax=None if can_inv else u.pmax,
                    gcost=u.var_cost,
                    capacity=u.pmax if unit.existing else 0.0,
                    expcap=u.pmax if can_inv else None,
                    expmod=1 if can_inv else None,
                    integer_expmod=True if can_inv and int_invest else None,
                    annual_capcost=u.invest_cost if can_inv else None,
                    emission_rate=u.emission_rate if co2_price > 0 else None,
                )
            )
            c = _thermal_commitment(u, opts, co2_price)
            c["uid"] = len(commitments) + 1
            c["name"] = f"uc_{unit.name}"
            c["generator"] = unit.name
            c["initial_status"] = 1 if unit.existing else 0
            if opts.reserve_ramp_coupling and tau > 0:
                c["reserve_ramp_minutes"] = tau
            commitments.append(c)
            offer = u.pmax - u.pmin
            if offer <= 0:
                continue
            provisions.append(
                reserve_provision(
                    len(provisions) + 1,
                    f"rsv_{unit.name}",
                    unit.name,
                    [ZONE],
                    # tau-min ramp capability of a committed unit (eqs.
                    # 26-27 / 44-45 of the paper)
                    urmax=min(offer, _reserve_share(u.ramp_up, tau))
                    if tau > 0
                    else offer,
                    drmax=min(offer, _reserve_share(u.ramp_down, tau))
                    if tau > 0
                    else offer,
                    ur_provision_factor=1.0,
                    dr_provision_factor=1.0,
                    urcost=0.0,
                    drcost=0.0,
                )
            )

    for s in data.storage:
        if not s.enable:
            continue
        modules = int(round(s.max_invest / s.cap_step))
        if modules < 1:
            continue
        eta = min(1.0, max(0.0, s.efficiency))
        can_inv = opts.investment and modules > 0
        batteries.append(
            element(
                "battery_array",
                len(batteries) + 1,
                s.name,
                bus=s.bus,
                input_efficiency=eta,
                output_efficiency=1.0,
                capacity=s.max_energy,
                emin=s.min_energy,
                pmax_discharge=s.max_power if s.max_power > 0 else None,
                pmax_charge=s.max_power if s.max_power > 0 else None,
                expcap=s.cap_step * s.energy_to_power if can_inv else None,
                expmod=modules if can_inv else None,
                annual_capcost=(
                    s.invest_cost_mwh if can_inv and s.invest_cost_mwh > 0 else None
                ),
                power_capacity=s.max_power,
                power_expcap=s.cap_step if can_inv else None,
                power_expmod=modules if can_inv else None,
                power_annual_capcost=(
                    s.invest_cost_mw if can_inv and s.invest_cost_mw > 0 else None
                ),
                energy_power_ratio=s.energy_to_power,
                integer_expmod=True if can_inv and int_invest else None,
                discharge_cost=s.om_var_cost,
                # Reserve against the power range (eqs. 7-8) and two hours
                # of it against the stored energy (eqs. 24-25).
                reserve_sustain_hours=2.0,
                reserve_discharge_credit=True,
            )
        )
        if s.max_invest > 0:
            # ramps are per installed MW [MW/h/MWinst] (eqs. 28-29)
            up_share = min(1.0, _reserve_share(s.ramp_up, tau))
            dn_share = min(1.0, _reserve_share(s.ramp_down, tau))
            provisions.append(
                reserve_provision(
                    len(provisions) + 1,
                    f"rsv_{s.name}",
                    f"{s.name}_gen",
                    [ZONE],
                    urmax=s.max_invest,
                    drmax=s.max_invest,
                    ur_capacity_factor=up_share if tau > 0 else None,
                    dr_capacity_factor=dn_share if tau > 0 else None,
                    ur_provision_factor=1.0,
                    dr_provision_factor=1.0,
                    urcost=0.0,
                    drcost=0.0,
                )
            )

    for r in data.res:
        if not r.enable:
            continue
        if r.use_profile:
            if r.name not in res_table:
                raise ValueError(
                    f"RES unit {r.name!r} uses a profile but has no Pw.* column"
                )
            by_sc = res_table[r.name]
            default = by_sc.get("sc00") or next(iter(by_sc.values()))
            raw_scen = [_aggregate(by_sc.get(sc, default), sp) for sc in scen]
            if r.max_prod <= 1.0 + 1e-9:
                cap = max(max(row) for row in raw_scen)
                prof = [[x / cap if cap > 0 else 0.0 for x in row] for row in raw_scen]
            else:
                cap = r.max_prod
                prof = [[min(1.0, max(0.0, x)) for x in row] for row in raw_scen]
        else:
            cap = r.max_prod * r.const_cap_fact
            prof = [[1.0] * n_blocks for _ in scen]
        can_inv = opts.investment and r.enable_invest and r.max_invest > 0
        gens.append(
            generator(
                len(gens) + 1,
                r.name,
                r.bus,
                pmin=0.0,
                pmax=None if can_inv else cap,
                gcost=r.om_var_cost,
                capacity=cap,
                expcap=r.max_invest if can_inv else None,
                expmod=1 if can_inv else None,
                annual_capcost=r.invest_cost if can_inv else None,
            )
        )
        profiles.append(
            _profile_item(
                len(profiles) + 1, f"gp_{r.name}", "generator", r.name, prof, curt_cost
            )
        )

    borders = [b for b in dem_table if b in BORDER_BUSES]
    imp_gens, imp_profs = _interchange_elements(
        dem_table, borders, scen, sp, ens_cost, demands, demand_profiles
    )
    for imp_g, imp_p in zip(imp_gens, imp_profs, strict=True):
        imp_g["uid"] = len(gens) + 1
        gens.append(imp_g)
        profiles.append(
            _profile_item(
                len(profiles) + 1,
                f"gp_{imp_g['name']}",
                "generator",
                imp_g["name"],
                imp_p,
                0.0,
            )
        )

    load_names: list[str] = []
    total_by_sc = [[0.0] * n_blocks for _ in scen]
    for b, by_sc in dem_table.items():
        if b in borders:
            continue
        default = by_sc.get("sc00") or next(iter(by_sc.values()))
        series = [_aggregate(by_sc.get(sc, default), sp) for sc in scen]
        if min(map(min, series)) < 0.0:
            raise ValueError(f"negative demand at bus {b!r}, which is not a border bus")
        for s_idx, row in enumerate(series):
            for t, val in enumerate(row):
                total_by_sc[s_idx][t] += val
        _add_load(demands, demand_profiles, f"d_{b}", b, series, ens_cost)
        load_names.append(f"d_{b}")

    shortage = (
        opts.reserve_shortage_cost
        if opts.reserve_shortage_cost is not None
        else ens_cost
    )
    if len(scen) == 1:
        urreq = [[res_up_pct * v for v in total_by_sc[0]]]
        drreq = [[res_dw_pct * v for v in total_by_sc[0]]]
        zone = reserve_zone(
            1, ZONE, urreq=urreq, drreq=drreq, urcost=shortage, drcost=shortage
        )
    else:
        zone = reserve_zone(
            1,
            ZONE,
            urreq_planes=[{"alpha": 0.0, "demand_coef": res_up_pct}],
            drreq_planes=[{"alpha": 0.0, "demand_coef": res_dw_pct}],
            load_term="exogenous",
            demand_load_factor=1.0,
            demands=load_names,
            urcost=shortage,
            drcost=shortage,
        )

    counts: dict[tuple[str, str], int] = {}
    lines: list[dict[str, Any]] = []
    for br in data.branches:
        key = (br.bus_from, br.bus_to)
        counts[key] = counts.get(key, 0) + 1
        lines.append(
            element(
                "line_array",
                len(lines) + 1,
                f"l_{br.bus_from}_{br.bus_to}_{counts[key]}",
                bus_a=br.bus_from,
                bus_b=br.bus_to,
                reactance=br.x,
                tmax_ab=br.pmax,
                tmax_ba=br.pmax,
            )
        )

    system = {
        "name": opts.name,
        "bus_array": buses,
        "generator_array": gens,
        "demand_array": demands,
        "line_array": lines,
        "generator_profile_array": profiles,
        "demand_profile_array": demand_profiles,
        "battery_array": batteries,
        "commitment_array": commitments,
        "reserve_zone_array": [zone],
        "reserve_provision_array": provisions,
    }
    if co2_price > 0:
        system["emission_array"] = [{"uid": 1, "name": "co2"}]
        system["emission_zone_array"] = [
            {"uid": 1, "name": ZONE, "emission": "co2", "price": co2_price}
        ]

    check_commitment_pmin(system)
    simulation = {
        "block_array": [{"uid": b + 1, "duration": block_dur} for b in range(n_blocks)],
        "stage_array": [
            {
                "uid": 1,
                "first_block": 0,
                "count_block": n_blocks,
                "chronological": True,
            }
        ],
        "scenario_array": [
            {"uid": i + 1, "name": sc, "probability_factor": data.scenario_prob[sc]}
            for i, sc in enumerate(scen)
        ],
    }
    use_native_pb = opts.formulation == "power" and not opts.investment
    if opts.formulation == "power" and opts.investment:
        logger.info(
            "gtopt native power_based UC requires fixed capacity; expandable "
            "units use energy_block (pass --no-investment for native power_based)"
        )
    options = {
        "output_format": "csv",
        "output_compression": "uncompressed",
        "model_options": {
            "use_single_bus": False,
            "use_kirchhoff": bool(int(round(data.params.get("pNetworkConst", 1.0)))),
            "line_losses_mode": "none",
            "demand_fail_cost": ens_cost,
            "scale_objective": opts.scale_objective,
            "ac_check_base_mva": data.params.get("pSBase", 100.0),
            "uc_formulation": "power_based" if use_native_pb else "energy_block",
        },
    }
    logger.info(
        "%s: %d buses, %d lines, %d thermal (%d UC), %d batteries, %d RES, "
        "%d blocks (%.2g h each), %d scenarios",
        opts.name,
        len(buses),
        len(lines),
        sum(1 for u in data.thermal if u.enable),
        len(commitments),
        len(batteries),
        sum(1 for r in data.res if r.enable),
        n_blocks,
        block_dur,
        len(scen),
    )
    return {"options": options, "simulation": simulation, "system": system}


def write_case(case: dict[str, Any], out_dir: Path, *, credential: bool = True) -> Path:
    """Write ``<out_dir>/<name>.json``; return its path."""
    return write_planning(
        case, Path(out_dir) / f"{case['system']['name']}.json", credential=credential
    )
