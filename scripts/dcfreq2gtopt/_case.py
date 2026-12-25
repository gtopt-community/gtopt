# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build the islanded AI data-center microgrid gtopt case (``sfpe-q376``)."""

from __future__ import annotations

import logging
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from gtopt_shared.json_planning import write_planning

from dcfreq2gtopt._freq import (
    GAS_PRICE_USD_MMBTU,
    N_GEN,
    PROFILES,
    STARTUP_COST_USD,
    UNIT_MW,
    cooling_demand_mw,
    ffr_requirement_planes,
    lm2500_heat_rate_curve,
    solar_capacity_factor,
    wind_capacity_factor,
)
from dcfreq2gtopt._reader import DatasetError, DcFreqData

logger = logging.getLogger("dcfreq2gtopt._case")

CAMPUS_BUSES: tuple[str, ...] = (
    "main_13kv",
    "renewables_13kv",
    "inference_hall",
    "training_hall",
    "cooling_plant",
    "auxiliaries",
)

# (uid, name, parent_uid, child_uid, r_pu, x_pu, s_max_mva) on 100 MVA, 13.8 kV.
CAMPUS_BRANCHES: tuple[tuple[int, str, int, int, float, float, float], ...] = (
    (1, "Main-to-Renewables", 1, 2, 0.014, 0.020, 85.0),
    (2, "Main-to-InferenceHall", 1, 3, 0.009, 0.014, 110.0),
    (3, "Inference-to-TrainingHall", 3, 4, 0.011, 0.016, 60.0),
    (4, "Main-to-CoolingPlant", 1, 5, 0.014, 0.020, 35.0),
    (5, "Cooling-to-Auxiliaries", 5, 6, 0.018, 0.024, 15.0),
)

FIXED_IT_MW = 15.0
INFERENCE_BASE_MW = 24.0
INFERENCE_IDLE_MW = 4.0
TRAINING_BASE_MW = 38.0
TRAINING_FLOOR_FRAC = 0.30
TRAINING_CATCHUP_MW = 8.0
TRAINING_DEFERRAL_USD_MWH = 65.0
AUXILIARY_MW = 4.0
BESS_POWER_MW = 25.0
BESS_ENERGY_MWH = 100.0
BESS_SOC_INITIAL_MWH = 55.0
BESS_SOC_MIN_MWH = 15.0
BESS_SOC_MAX_MWH = 90.0
BESS_ETA = 0.96
BESS_DEGRADATION_USD_MWH = 20.0
#: One sustain time per battery (gtopt applies it to the sum of the BESS's
#: up provisions): the FFR share, which only has to last
#: FAST_RESERVE_WINDOW_S, is held for it too -- a bounded conservatism
#: (<= 25 MW x 0.25 h / 0.96 = 6.5 MWh), see docs/scripts/dcfreq2gtopt.md.
BESS_RESERVE_DURATION_H = 0.25
FAST_RESERVE_WINDOW_S = 2.5
CURTAILMENT_COST_USD_MWH = 5.0
POST_TRIP_MARGIN_MW = 5.0


@dataclass(frozen=True)
class CaseOptions:
    """Options of the ``dcfreq2gtopt`` case builder."""

    name: str = "dc_freq_reserve_campus"
    site: str = "Abilene"
    week_start: str | None = None
    day_idx: int = 0
    hours: int = 24
    profile: str = "conservative"
    gpu_session: int | None = 1
    frequency_reserve: bool = True
    f_min_hz: float = 59.35
    relay_margin_mw: float = 1.5
    losses: str = "tangent"
    contingency_mode: str = "off"
    demand_fail_cost: float = 5000.0
    scale_objective: float = 1000.0


def build_case(data: DcFreqData, opts: CaseOptions) -> dict[str, Any]:
    """Return the gtopt planning dict of the islanded AI data-center microgrid."""
    if opts.profile not in PROFILES:
        raise DatasetError(
            f"unknown profile {opts.profile!r}; choose from {sorted(PROFILES)}"
        )
    if opts.losses not in ("none", "tangent", "piecewise"):
        raise DatasetError(f"unknown losses mode {opts.losses!r}")
    if opts.contingency_mode not in ("off", "report", "preventive"):
        raise DatasetError(f"unknown contingency_mode {opts.contingency_mode!r}")
    if opts.hours <= 0 or opts.hours > 168:
        raise DatasetError(f"hours must be in [1, 168], got {opts.hours}")
    if opts.day_idx < 0:
        raise DatasetError(f"day_idx must be >= 0, got {opts.day_idx}")

    week = data.select_week(opts.site, opts.week_start)
    start_h = opts.day_idx * 24
    end_h = start_h + opts.hours
    if end_h > week.n_hours:
        raise DatasetError(
            f"{week.site} {week.start} has {week.n_hours} h; "
            f"day_idx={opts.day_idx} + hours={opts.hours} exceeds it"
        )
    sl = slice(start_h, end_h)
    temps = week.temp_c[sl]
    winds = week.wind_kmh[sl]
    ghis = week.ghi_w_m2[sl]
    training = data.hourly_training_mw(
        opts.gpu_session,
        opts.hours,
        base_mw=TRAINING_BASE_MW,
        floor_fraction=TRAINING_FLOOR_FRAC,
        catchup_mw=TRAINING_CATCHUP_MW,
    )
    it_total = [FIXED_IT_MW + INFERENCE_BASE_MW + tr for tr in training]
    cooling = [
        cooling_demand_mw(it, ta) for it, ta in zip(it_total, temps, strict=True)
    ]
    wind_cf = [wind_capacity_factor(w) for w in winds]
    solar_cf = [solar_capacity_factor(g) for g in ghis]
    profile = PROFILES[opts.profile]

    breakpoints, hr_segments, noload_cost, noload_fuel, vom = lm2500_heat_rate_curve(
        UNIT_MW, n_segments=4
    )
    gen_names = [f"lm2500_{j + 1}" for j in range(N_GEN)]

    gens: list[dict[str, Any]] = []
    commitments: list[dict[str, Any]] = []
    inertia_provs: list[dict[str, Any]] = []
    res_provs: list[dict[str, Any]] = []
    for j, gname in enumerate(gen_names):
        uid = j + 1
        gens.append(
            {
                "uid": uid,
                "name": gname,
                "bus": CAMPUS_BUSES[0],
                "type": "gas_aeroderivative",
                "pmin": 0.0,
                "pmax": UNIT_MW,
                "capacity": UNIT_MW,
                "fuel": "natural_gas",
                "pmax_segments": breakpoints,
                "heat_rate_segments": hr_segments,
                "gcost": vom,
                "inertia_constant": profile.inertia_s,
                "rated_power": UNIT_MW,
            }
        )
        commitments.append(
            {
                "uid": uid,
                "name": f"{gname}_uc",
                "generator": gname,
                "pmin": 5.0,
                "noload_cost": round(noload_cost, 6),
                "noload_fuel": round(noload_fuel, 6),
                "startup_cost": STARTUP_COST_USD,
                "shutdown_cost": 0.0,
                "ramp_up": 48.0,
                "ramp_down": 48.0,
                "startup_ramp": UNIT_MW,
                "shutdown_ramp": UNIT_MW,
                "min_up_time": 1,
                "min_down_time": 1,
                "initial_status": 1,
                "initial_power": 20.0,
                "initial_hours": 4,
            }
        )
        inertia_provs.append(
            {
                "uid": uid,
                "name": f"{gname}_inertia",
                "generator": gname,
                "inertia_zones": ["iz_campus"],
                "inertia_constant": profile.inertia_s,
                "rated_power": UNIT_MW,
                "provision_factor": profile.inertia_s,
                "provision_max": UNIT_MW,
                "cost": 0.0,
            }
        )
        res_provs.append(
            {
                "uid": len(res_provs) + 1,
                "name": f"{gname}_n1_energy",
                "generator": gname,
                "reserve_zones": ["rz_n1_energy"],
                "urmax": UNIT_MW - 5.0,
                "ur_provision_factor": 1.0,
                "urcost": 0.0,
                "shared_headroom": True,
            }
        )
        if opts.frequency_reserve:
            res_provs.append(
                {
                    "uid": len(res_provs) + 1,
                    "name": f"{gname}_fast_slew",
                    "generator": gname,
                    "reserve_zones": ["rz_fast_ffr"],
                    "urmax": round(profile.gov_slew_mw_s * FAST_RESERVE_WINDOW_S, 6),
                    "ur_provision_factor": 1.0,
                    "urcost": 0.0,
                    "shared_headroom": True,
                }
            )

    gens.extend(
        [
            {
                "uid": N_GEN + 1,
                "name": "wind_campus",
                "bus": CAMPUS_BUSES[1],
                "type": "wind",
                "pmin": 0.0,
                "pmax": 35.0,
                "capacity": 35.0,
                "gcost": 0.0,
            },
            {
                "uid": N_GEN + 2,
                "name": "solar_campus",
                "bus": CAMPUS_BUSES[1],
                "type": "solar",
                "pmin": 0.0,
                "pmax": 40.0,
                "capacity": 40.0,
                "gcost": 0.0,
            },
        ]
    )

    res_provs.append(
        {
            "uid": len(res_provs) + 1,
            "name": "gfm_bess_n1_energy",
            "generator": "gfm_bess_gen",
            "reserve_zones": ["rz_n1_energy"],
            "urmax": BESS_POWER_MW,
            "drmax": BESS_POWER_MW,
            "ur_provision_factor": 1.0,
            "dr_provision_factor": 1.0,
            "urmax_response": BESS_POWER_MW,
            "urmax_charge_response": 0.0,
            "urcost": 0.0,
            "drcost": 0.0,
        }
    )
    if opts.frequency_reserve:
        res_provs.append(
            {
                "uid": len(res_provs) + 1,
                "name": "gfm_bess_fast_ffr",
                "generator": "gfm_bess_gen",
                "reserve_zones": ["rz_fast_ffr"],
                "urmax": BESS_POWER_MW,
                "ur_provision_factor": 1.0,
                "urmax_response": BESS_POWER_MW,
                "urmax_charge_response": 0.0,
                "urcost": 0.0,
            }
        )

    reserve_zones: list[dict[str, Any]] = [
        {
            "uid": 1,
            "name": "rz_n1_energy",
            "description": "N-1 largest turbine replacement + 5 MW regulating margin",
            "contingency_generators": gen_names,
            "urreq_planes": [{"alpha": POST_TRIP_MARGIN_MW, "contingency_coef": 1.0}],
            "drreq": 0.0,
            "urcost": opts.demand_fail_cost,
            "drcost": opts.demand_fail_cost,
            "demand_load_factor": 1.0,
            "load_term": "exogenous",
        }
    ]
    if opts.frequency_reserve:
        reserve_zones.append(
            {
                "uid": 2,
                "name": "rz_fast_ffr",
                "description": (
                    f"Swing-equation FFR for nadir >= {opts.f_min_hz} Hz "
                    f"(+{opts.relay_margin_mw} MW filtered-relay margin)"
                ),
                "contingency_generators": gen_names,
                "inertia_zone": "iz_campus",
                "inertia_term": "commitment",
                "urreq_planes": ffr_requirement_planes(
                    profile,
                    f_min_hz=opts.f_min_hz,
                    relay_margin_mw=opts.relay_margin_mw,
                    n_units=N_GEN,
                ),
                "urcost": opts.demand_fail_cost,
                "demand_load_factor": 1.0,
                "load_term": "exogenous",
            }
        )

    system: dict[str, Any] = {
        "name": opts.name,
        "bus_array": [
            {"uid": i + 1, "name": bname, "voltage": 13.8}
            for i, bname in enumerate(CAMPUS_BUSES)
        ],
        "line_array": [
            {
                "uid": uid,
                "name": lname,
                "bus_a": CAMPUS_BUSES[pa - 1],
                "bus_b": CAMPUS_BUSES[ch - 1],
                "resistance": r_pu,
                "reactance": x_pu,
                "tmax_ab": s_max,
                "tmax_ba": s_max,
            }
            for uid, lname, pa, ch, r_pu, x_pu, s_max in CAMPUS_BRANCHES
        ],
        "fuel_array": [{"uid": 1, "name": "natural_gas", "price": GAS_PRICE_USD_MMBTU}],
        "generator_array": gens,
        "commitment_array": commitments,
        "generator_profile_array": [
            {
                "uid": 1,
                "name": "era5_wind_cf",
                "generator": "wind_campus",
                "profile": [[wind_cf]],
                "scost": CURTAILMENT_COST_USD_MWH,
            },
            {
                "uid": 2,
                "name": "era5_solar_cf",
                "generator": "solar_campus",
                "profile": [[solar_cf]],
                "scost": CURTAILMENT_COST_USD_MWH,
            },
        ],
        "battery_array": [
            {
                "uid": 1,
                "name": "gfm_bess",
                "bus": CAMPUS_BUSES[0],
                "type": "bess_gfm_lfp",
                "capacity": BESS_ENERGY_MWH,
                "power_capacity": BESS_POWER_MW,
                "pmax_charge": BESS_POWER_MW,
                "pmax_discharge": BESS_POWER_MW,
                "eini": BESS_SOC_INITIAL_MWH,
                "emin": BESS_SOC_MIN_MWH,
                "emax": BESS_SOC_MAX_MWH,
                "efin": BESS_SOC_INITIAL_MWH,
                "input_efficiency": BESS_ETA,
                "output_efficiency": BESS_ETA,
                "annual_standing_loss": 0.0,
                "discharge_cost": BESS_DEGRADATION_USD_MWH,
                "reserve_sustain_hours": BESS_RESERVE_DURATION_H,
            }
        ],
        "demand_array": [
            {
                "uid": 1,
                "name": "it_fixed",
                "bus": CAMPUS_BUSES[2],
                "type": "critical_it",
                "lmax": [[FIXED_IT_MW] * opts.hours],
                "forced": True,
            },
            {
                "uid": 2,
                "name": "it_inference",
                "bus": CAMPUS_BUSES[2],
                "type": "critical_it",
                "lmax": [[INFERENCE_BASE_MW] * opts.hours],
                "lmin": [[INFERENCE_IDLE_MW] * opts.hours],
                "fcost": opts.demand_fail_cost,
            },
            {
                "uid": 3,
                "name": "it_training",
                "bus": CAMPUS_BUSES[3],
                "type": "elastic_ddl",
                "lmax": [training],
                "lmin": [
                    [round(TRAINING_BASE_MW * TRAINING_FLOOR_FRAC, 6)] * opts.hours
                ],
                "fcost": TRAINING_DEFERRAL_USD_MWH,
            },
            {
                "uid": 4,
                "name": "liquid_cooling",
                "bus": CAMPUS_BUSES[4],
                "type": "cooling",
                "lmax": [[round(v, 6) for v in cooling]],
                "lmin": [[3.0] * opts.hours],
                "fcost": opts.demand_fail_cost,
            },
            {
                "uid": 5,
                "name": "campus_auxiliary",
                "bus": CAMPUS_BUSES[5],
                "type": "auxiliary",
                "lmax": [[AUXILIARY_MW] * opts.hours],
                "forced": True,
            },
        ],
        "inertia_zone_array": [
            {"uid": 1, "name": "iz_campus", "requirement": 0.0, "cost": 0.0}
        ],
        "inertia_provision_array": inertia_provs,
        "reserve_zone_array": reserve_zones,
        "reserve_provision_array": res_provs,
    }

    simulation = {
        "block_array": [{"uid": b + 1, "duration": 1.0} for b in range(opts.hours)],
        "stage_array": [
            {
                "uid": 1,
                "first_block": 0,
                "count_block": opts.hours,
                "chronological": True,
            }
        ],
        "scenario_array": [{"uid": 1, "probability_factor": 1.0}],
    }
    options = {
        "output_format": "csv",
        "output_compression": "uncompressed",
        "model_options": {
            "use_single_bus": False,
            "use_kirchhoff": True,
            "line_impedance_units": "pu",
            "ac_check_base_mva": 100.0,
            "line_losses_mode": (
                "tangent_signed_flow" if opts.losses == "tangent" else opts.losses
            ),
            "loss_segments": 4,
            "line_losses_pwl": "secant",
            "demand_fail_cost": opts.demand_fail_cost,
            "reserve_shortage_cost": opts.demand_fail_cost,
            "scale_objective": opts.scale_objective,
            "contingency_mode": opts.contingency_mode,
            "contingency_rating": "normal",
        },
    }
    logger.info(
        "%s: %s %s day %d (%d h), profile=%s, peak load %.2f MW, "
        "wind %.1f MW avg, solar %.1f MW avg, freq_reserve=%s",
        opts.name,
        week.site,
        week.start,
        opts.day_idx,
        opts.hours,
        opts.profile,
        max(
            f + c + a for f, c, a in zip(it_total, cooling, [AUXILIARY_MW] * opts.hours)
        ),
        sum(wind_cf) / opts.hours * 35.0,
        sum(solar_cf) / opts.hours * 40.0,
        opts.frequency_reserve,
    )
    return {"options": options, "simulation": simulation, "system": system}


def write_case(case: dict[str, Any], out_dir: Path, *, credential: bool = True) -> Path:
    """Write ``<out_dir>/<name>.json``; return its path."""
    return write_planning(
        case, Path(out_dir) / f"{case['system']['name']}.json", credential=credential
    )
