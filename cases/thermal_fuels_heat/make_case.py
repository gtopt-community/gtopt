# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Generate thermal_fuels_heat.json: three household heat nodes (Araucanía,
Los Ríos, Aysén) on a 3-bus network, 12 monthly stages.

Every coefficient is in ``PARAMS`` / the README table with its source or
the word "assumption".  Re-run after a change:
``python3 make_case.py > thermal_fuels_heat.json``.
"""

from __future__ import annotations

import calendar
import json
import math
import sys

YEAR = 2027
MONTH_DAYS = [calendar.monthrange(YEAR, m)[1] for m in range(1, 13)]
HOURS = [24 * d for d in MONTH_DAYS]

# ── physics ────────────────────────────────────────────────────────
MWH_PER_GJ = 1 / 3.6
NCV_DRY_WOOD = 18.5  # GJ/t dry matter (IPCC 2006 T1.2 15.6 at ~14 % w)
MOISTURE_WB = 0.25  # reference moisture of the firewood tonne (assumption)
NCV_FIREWOOD = NCV_DRY_WOOD * (1 - MOISTURE_WB) - 2.443 * MOISTURE_WB  # ISO 18125
NCV_PELLET = 16.5  # GJ/t, ISO 17225-2 A1
NCV_KEROSENE = 43.8 * 0.81  # GJ/m3, IPCC 2006 T1.2 × BNE 2024 density
NCV_LPG = 47.3  # GJ/t, IPCC 2006 T1.2
ETA = {  # seasonal efficiency of the aggregate device park
    "wood_stove": 0.50,  # MMA recambio calls: park ~0.5
    "pellet_stove": 0.85,  # MMA: certified pellet >= 0.85
    "kerosene_heater": 0.80,  # MMA: forced-draft > 0.75 (assumption 0.80)
    "lpg_heater": 0.80,  # same
    "resistive": 1.0,
}
T_SINK = 45.0  # °C heat-pump sink (assumption; PyPSA-Eur uses 55 radiators)
DIST_CHARGE = 60.0  # $/MWh_e distribution charge on household electricity (assumption)


def cop(t_source: float) -> float:
    """Staffell et al. (2012) ASHP regression, as PyPSA-Eur."""
    dt = T_SINK - t_source
    return 6.81 - 0.121 * dt + 0.000630 * dt * dt


# ── regions ────────────────────────────────────────────────────────
REGIONS = {
    # hdd15: annual HDD base 15 °C (MINVU/OGUC thermal zones: zone 5 = 1361;
    # Coyhaique 2334).  t_amp: half annual range of the monthly mean
    # temperature (assumption).  dwellings: assumption (Censo 2017 order).
    "araucania": {
        "bus": "b_temuco",
        "hdd15": 1361,
        "t_amp": 5.0,
        "dwellings": 300_000,
        "firewood": (120.0, 45_000.0),  # $/t, t per month (assumptions)
        "pellet": (280.0, 5_000.0),
        "kerosene": 1050.0,  # $/m3
        "lpg": 1550.0,  # $/t
        "hp_mw": 40.0,
        "res_mw": 20.0,
    },
    "los_rios": {
        "bus": "b_valdivia",
        "hdd15": 1361,
        "t_amp": 4.5,
        "dwellings": 130_000,
        "firewood": (110.0, 60_000.0),
        "pellet": (290.0, 2_000.0),
        "kerosene": 1060.0,
        "lpg": 1560.0,
        "hp_mw": 30.0,
        "res_mw": 10.0,
    },
    "aysen": {
        "bus": "b_coyhaique",
        "hdd15": 2334,
        "t_amp": 5.5,
        "dwellings": 35_000,
        "firewood": (140.0, 12_000.0),
        "pellet": (320.0, 500.0),
        "kerosene": 1150.0,
        "lpg": 1700.0,
        "hp_mw": 8.0,
        "res_mw": 5.0,
    },
}
UA_KWH_PER_HDD = 3.6  # useful kWh_th per dwelling per degree-day (assumption)

# Heat demand curve (TIMES elastic demand): P0 near the firewood-stove
# cost; E = -0.55 (Fercovic et al.: firewood -0.546 per capita).
ELASTIC = {
    "reference_price": 70.0,
    "elasticity": -0.55,
    "steps": 2,
    "max_down": 0.2,
    "elasticity_up": -0.55,
    "steps_up": 1,
    "max_up": 0.1,
}
HEAT_FAIL_COST = 500.0  # $/MWh_th beyond the curve (assumption)

BUSES = {
    "b_temuco": {"load": 250.0, "gens": [("g_sen", 50.0, 900.0)]},
    "b_valdivia": {"load": 110.0, "gens": [("g_valdivia_peak", 200.0, 200.0)]},
    "b_coyhaique": {
        "load": 20.0,
        "gens": [("g_aysen_hydro", 10.0, 25.0), ("g_aysen_diesel", 250.0, 60.0)],
    },
}
ELEC_SEASON = 0.15  # winter / summer swing of the electric load (assumption)


def monthly_temps(hdd: float, amp: float) -> list[float]:
    """Monthly mean temperatures T_m = T̄ + A cos(2π(m−1)/12) (January warmest)
    with T̄ fitted so that Σ days_m · max(0, 15 − T_m) = annual HDD15."""

    def total(tbar: float) -> float:
        return sum(
            d * max(0.0, 15.0 - (tbar + amp * math.cos(2 * math.pi * m / 12)))
            for m, d in enumerate(MONTH_DAYS)
        )

    lo, hi = -20.0, 30.0
    for _ in range(200):
        mid = 0.5 * (lo + hi)
        if total(mid) > hdd:
            lo = mid
        else:
            hi = mid
    tbar = 0.5 * (lo + hi)
    return [tbar + amp * math.cos(2 * math.pi * m / 12) for m in range(12)]


def tb(values: list[float], nd: int = 4) -> list[list[float]]:
    return [[round(v, nd)] for v in values]


def build() -> dict:
    sys_: dict = {"name": "thermal_fuels_heat"}
    buses, gens, demands, lines = [], [], [], []
    winter = [1 - ELEC_SEASON * math.cos(2 * math.pi * m / 12) for m in range(12)]
    for i, (b, spec) in enumerate(BUSES.items(), 1):
        buses.append({"uid": i, "name": b})
        demands.append(
            {
                "uid": i,
                "name": f"d_{b[2:]}",
                "bus": b,
                "lmax": tb([spec["load"] * w for w in winter], 2),
                # elastic electric demand: stepwise VoLL (fail_segments)
                "fail_segments": [
                    {"fraction": 0.05, "cost": 150.0},
                    {"fraction": 0.05, "cost": 300.0},
                    {"cost": 1000.0},
                ],
            }
        )
        for name, cost, pmax in spec["gens"]:
            gens.append(
                {
                    "uid": len(gens) + 1,
                    "name": name,
                    "bus": b,
                    "gcost": cost,
                    "pmax": pmax,
                    "capacity": pmax,
                }
            )
    lines.append(
        {
            "uid": 1,
            "name": "l_temuco_valdivia",
            "bus_a": "b_temuco",
            "bus_b": "b_valdivia",
            "reactance": 0.05,
            "tmax_ab": 130.0,
            "tmax_ba": 130.0,
        }
    )
    sys_ |= {
        "bus_array": buses,
        "generator_array": gens,
        "demand_array": demands,
        "line_array": lines,
    }
    arr: dict[str, list] = {
        k: []
        for k in (
            "thermal_node_array",
            "thermal_demand_array",
            "firewood_node_array",
            "firewood_supply_array",
            "kerosene_node_array",
            "kerosene_supply_array",
            "lpg_node_array",
            "lpg_supply_array",
            "carrier_converter_array",
        )
    }

    def add(a: str, item: dict) -> None:
        arr[a].append({"uid": len(arr[a]) + 1, **item})

    for r, spec in REGIONS.items():
        temps = monthly_temps(spec["hdd15"], spec["t_amp"])
        hdd_m = [d * max(0.0, 15.0 - t) for d, t in zip(MONTH_DAYS, temps)]
        heat_mw = [
            spec["dwellings"] * UA_KWH_PER_HDD * h / 1000.0 / hh
            for h, hh in zip(hdd_m, HOURS)
        ]
        heat = f"heat_{r}"
        add("thermal_node_array", {"name": heat})
        add(
            "thermal_demand_array",
            {
                "name": f"heat_res_{r}",
                "thermal_node": heat,
                "load": tb(heat_mw, 3),
                "fail_cost": HEAT_FAIL_COST,
                "elastic": ELASTIC,
                "sector": "residential",
                "end_use": "space_heating",
                "region": r,
            },
        )
        fw_price, fw_cap = spec["firewood"]
        pel_price, pel_cap = spec["pellet"]
        for node, price, cap, typ in (
            (f"firewood_{r}", fw_price, fw_cap, "forest"),
            (f"pellet_{r}", pel_price, pel_cap, "pellet_plant"),
        ):
            add("firewood_node_array", {"name": node})
            add(
                "firewood_supply_array",
                {
                    "name": f"supply_{node}",
                    "type": typ,
                    "firewood_node": node,
                    "cost": price,
                    "volume": cap,
                },
            )
        for carrier, price in (("kerosene", spec["kerosene"]), ("lpg", spec["lpg"])):
            node = f"{carrier}_{r}"
            add(f"{carrier}_node_array", {"name": node})
            add(
                f"{carrier}_supply_array",
                {
                    "name": f"retail_{node}",
                    "type": "retail",
                    f"{carrier}_node": node,
                    "cost": price,
                },
            )
        conv = [
            ("wood_stove", "firewood", f"firewood_{r}", NCV_FIREWOOD, None),
            ("pellet_stove", "firewood", f"pellet_{r}", NCV_PELLET, None),
            ("kerosene_heater", "kerosene", f"kerosene_{r}", NCV_KEROSENE, None),
            ("lpg_heater", "lpg", f"lpg_{r}", NCV_LPG, None),
        ]
        for typ, carrier, node, ncv, _ in conv:
            add(
                "carrier_converter_array",
                {
                    "name": f"{typ}_{r}",
                    "type": typ,
                    "from_carrier": carrier,
                    "from_node": node,
                    "to_carrier": "thermal",
                    "to_node": heat,
                    "efficiency": round(ETA[typ] * ncv * MWH_PER_GJ, 4),
                },
            )
        add(
            "carrier_converter_array",
            {
                "name": f"heat_pump_{r}",
                "type": "heat_pump",
                "from_carrier": "electric",
                "from_node": spec["bus"],
                "to_carrier": "thermal",
                "to_node": heat,
                "efficiency": tb([cop(t) for t in temps], 3),
                "ocost": DIST_CHARGE,
                "capacity": spec["hp_mw"],
            },
        )
        add(
            "carrier_converter_array",
            {
                "name": f"resistive_{r}",
                "type": "resistive",
                "from_carrier": "electric",
                "from_node": spec["bus"],
                "to_carrier": "thermal",
                "to_node": heat,
                "efficiency": 1.0,
                "ocost": DIST_CHARGE,
                "capacity": spec["res_mw"],
            },
        )
    sys_ |= arr
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "scale_objective": 1000,
                "demand_fail_cost": 1000,
            },
        },
        "simulation": {
            "block_array": [{"uid": m + 1, "duration": h} for m, h in enumerate(HOURS)],
            "stage_array": [
                {"uid": m + 1, "first_block": m, "count_block": 1} for m in range(12)
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": sys_,
    }


if __name__ == "__main__":
    json.dump(build(), sys.stdout, indent=1, ensure_ascii=False)
    sys.stdout.write("\n")
