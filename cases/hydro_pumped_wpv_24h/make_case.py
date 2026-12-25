"""Write the hydro_pumped_wpv_24h gtopt JSONs from data/*.csv.

    python make_case.py [outdir]   (default: this directory)

Objective of every variant: minimise the peak-valley difference of the
residual load (load - hydro - wind - PV + pumping), the second objective
of the source study, with the daily water fixed by the inflow.  See
README.md for the mapping and the declared assumptions.
"""

import json
import sys
from pathlib import Path

import model

HOURS = 24

#: Variants with the zones as native ``Commitment.prohibited_zones``.
NATIVE_VARIANTS = {"hp_full_fz_native": ("full", True, True)}


def _sched(values: list[float]) -> list[list[float]]:
    """One stage, 24 blocks: [stage][block]."""
    return [[round(v, 6) for v in values]]


def _native_zones(units: list, chronological_stages: list[dict]) -> list[dict]:
    """Commitments carrying ``prohibited_zones`` (native form of the zones).

    The zones apply only to integer chronological commitments, so the
    stages are marked ``chronological``.
    """
    for st in chronological_stages:
        st["chronological"] = True
    return [
        {
            "uid": i + 1,
            "name": f"uc_{u.name}",
            "generator": u.name,
            "prohibited_zones": [{"lower": lo, "upper": hi} for lo, hi in u.zones_mw],
        }
        for i, u in enumerate(units)
        if u.zones_mw
    ]


def build(name: str, day: str, pump: bool, zones: bool, native: bool = False) -> dict:
    plants = model.plants()
    units = model.units()
    prof = model.profiles(day)

    junctions = [{"uid": i + 1, "name": f"j{p}"} for i, p in enumerate(model.CASCADE)]
    reservoirs = []
    for i, p in enumerate(model.CASCADE):
        vol = plants[p].volume_hm3
        reservoirs.append(
            {
                "uid": i + 1,
                "name": f"r{p}",
                "junction": f"j{p}",
                "emin": 0.0,
                "emax": vol,
                "capacity": vol,
                "eini": vol / 2.0,
                "use_state_variable": False,
                "spillway_capacity": 0.0,
                "flow_conversion_rate": model.FCR,
            }
        )

    gens = [
        {
            "uid": 1,
            "name": "grid",
            "bus": 1,
            "gcost": 0.0,
            "capacity": model.GRID_CAPACITY,
        },
        {
            "uid": 2,
            "name": "wind",
            "bus": 1,
            "gcost": 0.0,
            "capacity": max(prof["wind"]),
            "pmin": _sched(prof["wind"]),
            "pmax": _sched(prof["wind"]),
        },
        {
            "uid": 3,
            "name": "pv",
            "bus": 1,
            "gcost": 0.0,
            "capacity": max(max(prof["pv"]), 1.0),
            "pmin": _sched(prof["pv"]),
            "pmax": _sched(prof["pv"]),
        },
    ]
    waterways = []
    turbines = []
    for k, u in enumerate(units):
        rho = plants[u.plant].rho
        idx = model.CASCADE.index(u.plant)
        ww = {
            "uid": 101 + k,
            "name": f"ww_{u.name}",
            "junction_a": f"j{u.plant}",
            "fmin": 0.0,
            "fmax": u.pmax_mw / rho,
        }
        if idx + 1 < len(model.CASCADE):
            ww["junction_b"] = f"j{model.CASCADE[idx + 1]}"
        waterways.append(ww)
        gens.append(
            {
                "uid": 11 + k,
                "name": u.name,
                "bus": 1,
                "gcost": 0.0,
                "capacity": u.pmax_mw,
            }
        )
        turbines.append(
            {
                "uid": 1 + k,
                "name": f"t_{u.name}",
                "waterway": f"ww_{u.name}",
                "generator": u.name,
                "production_factor": rho,
            }
        )

    demands = [{"uid": 1, "name": "load", "bus": 1, "lmax": _sched(prof["load"])}]
    pumps = []
    dvs = [
        {
            "uid": 1,
            "name": "peak",
            "lower_bound": 0.0,
            "upper_bound": model.GRID_CAPACITY,
            "cost": 1.0,
            "scope": "stage",
        },
        {
            "uid": 2,
            "name": "valley",
            "lower_bound": 0.0,
            "upper_bound": model.GRID_CAPACITY,
            "cost": -1.0,
            "scope": "stage",
        },
    ]
    ucs = [
        {
            "uid": 1,
            "name": "peak_def",
            "expression": "generator('grid').generation <= decision_variable('peak').value",
        },
        {
            "uid": 2,
            "name": "valley_def",
            "expression": "generator('grid').generation >= decision_variable('valley').value",
        },
    ]

    pump_units = [u for u in units if u.pump_mw > 0.0]
    if pump:
        for u in pump_units:
            k_mw = plants[u.plant].rho / model.PUMP_EFFICIENCY  # MW per m³/s
            idx = model.CASCADE.index(u.plant)
            lower = model.CASCADE[idx + 1]
            demands.append(
                {
                    "uid": 2,
                    "name": f"pump_{u.name}",
                    "bus": 1,
                    "lmax": u.pump_mw,
                    "fcost": 0.0,
                }
            )
            waterways.append(
                {
                    "uid": 201,
                    "name": f"wwp_{u.name}",
                    "junction_a": f"j{lower}",
                    "junction_b": f"j{u.plant}",
                    "fmin": 0.0,
                    "fmax": u.pump_mw / k_mw,
                }
            )
            pumps.append(
                {
                    "uid": 1,
                    "name": f"p_{u.name}",
                    "waterway": f"wwp_{u.name}",
                    "demand": f"pump_{u.name}",
                    "pump_factor": plants[u.plant].rho,
                    "efficiency": model.PUMP_EFFICIENCY,
                    "capacity": u.pump_mw / k_mw,
                }
            )
            # Pump row is load >= k·flow; close it to an equality so the
            # pump load cannot burn power without lifting water.
            ucs.append(
                {
                    "uid": 3,
                    "name": f"pump_eq_{u.name}",
                    "expression": (
                        f"demand('pump_{u.name}').load - {k_mw!r} * "
                        f"waterway('wwp_{u.name}').flow <= 0"
                    ),
                }
            )

    if zones and not native:
        uid_dv, uid_uc = 10, 10
        for u in units:
            # y_k = 1 -> g >= hi_k ; y_k = 0 -> g <= lo_k ; y_{k+1} <= y_k
            prev = None
            for z, (lo, hi) in enumerate(u.zones_mw, start=1):
                y = f"fz_{u.name}_{z}"
                dvs.append(
                    {
                        "uid": uid_dv,
                        "name": y,
                        "lower_bound": 0,
                        "upper_bound": 1,
                        "integer": True,
                    }
                )
                uid_dv += 1
                g = f"generator('{u.name}').generation"
                ucs.append(
                    {
                        "uid": uid_uc,
                        "name": f"{y}_lo",
                        "expression": f"{g} - {u.pmax_mw - lo!r} * decision_variable('{y}').value <= {lo!r}",
                    }
                )
                ucs.append(
                    {
                        "uid": uid_uc + 1,
                        "name": f"{y}_hi",
                        "expression": f"{g} - {hi!r} * decision_variable('{y}').value >= 0",
                    }
                )
                uid_uc += 2
                if prev is not None:
                    ucs.append(
                        {
                            "uid": uid_uc,
                            "name": f"{y}_order",
                            "expression": f"decision_variable('{y}').value <= decision_variable('{prev}').value",
                        }
                    )
                    uid_uc += 1
                prev = y
        if pump:
            for u in pump_units:
                m = f"mode_{u.name}"
                dvs.append(
                    {
                        "uid": uid_dv,
                        "name": m,
                        "lower_bound": 0,
                        "upper_bound": 1,
                        "integer": True,
                    }
                )
                uid_dv += 1
                ucs.append(
                    {
                        "uid": uid_uc,
                        "name": f"{m}_gen",
                        "expression": f"generator('{u.name}').generation + {u.pmax_mw!r} * decision_variable('{m}').value <= {u.pmax_mw!r}",
                    }
                )
                ucs.append(
                    {
                        "uid": uid_uc + 1,
                        "name": f"{m}_pump",
                        "expression": f"demand('pump_{u.name}').load - {u.pump_mw!r} * decision_variable('{m}').value <= 0",
                    }
                )
                uid_uc += 2

    system = {
        "name": name,
        "bus_array": [{"uid": 1, "name": "b1"}],
        "demand_array": demands,
        "generator_array": gens,
        "junction_array": junctions,
        "waterway_array": waterways,
        "turbine_array": turbines,
        "reservoir_array": reservoirs,
        "flow_array": [
            {
                "uid": 1,
                "name": "inflow_A",
                "direction": 1,
                "junction": "jA",
                "discharge": [[[model.INFLOW_A] * HOURS]],
            }
        ],
        "decision_variable_array": dvs,
        "user_constraint_array": ucs,
    }
    if pumps:
        system["pump_array"] = pumps
    case = {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": True,
                "scale_objective": 1000,
                "demand_fail_cost": 1000,
            },
        },
        "simulation": {
            "block_array": [{"uid": b + 1, "duration": 1.0} for b in range(HOURS)],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": HOURS}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": system,
    }
    if zones and native:
        system["commitment_array"] = _native_zones(
            units, case["simulation"]["stage_array"]
        )
    return case


def build_fz_demo(zones: bool, native: str = "") -> dict:
    """Hand-solvable check of the forbidden-zone rows on unit D4 alone.

    D4 (210 MW, zones (56, 64) and (112, 136) MW) at 10 $/MWh against a
    50 $/MWh grid, three 1-h stages with loads 60, 120 and 100 MW.  LP:
    D4 serves all (2 800 USD).  With the zones D4 stops at 56 and 112 MW
    and the grid supplies 4 and 8 MW: 2 680 + 600 = 3 280 USD.

    ``native = "on"`` states the zones as ``Commitment.prohibited_zones``
    (same optimum); ``"off"`` adds ``use_prohibited_zones = false`` (the
    LP optimum).
    """
    unit = next(u for u in model.units() if u.name == "D4")
    loads = [60.0, 120.0, 100.0]
    dvs: list[dict] = []
    ucs: list[dict] = []
    if zones and not native:
        prev = None
        for z, (lo, hi) in enumerate(unit.zones_mw, start=1):
            y = f"fz_{unit.name}_{z}"
            dvs.append(
                {
                    "uid": z,
                    "name": y,
                    "lower_bound": 0,
                    "upper_bound": 1,
                    "integer": True,
                }
            )
            g = f"generator('{unit.name}').generation"
            ucs.append(
                {
                    "uid": 10 * z,
                    "name": f"{y}_lo",
                    "expression": f"{g} - {unit.pmax_mw - lo!r} * decision_variable('{y}').value <= {lo!r}",
                }
            )
            ucs.append(
                {
                    "uid": 10 * z + 1,
                    "name": f"{y}_hi",
                    "expression": f"{g} - {hi!r} * decision_variable('{y}').value >= 0",
                }
            )
            if prev is not None:
                ucs.append(
                    {
                        "uid": 10 * z + 2,
                        "name": f"{y}_order",
                        "expression": f"decision_variable('{y}').value <= decision_variable('{prev}').value",
                    }
                )
            prev = y
    system: dict = {
        "name": (
            f"fz_d4_3h_native{'_off' if native == 'off' else ''}"
            if native
            else ("fz_d4_3h" if zones else "fz_d4_3h_lp")
        ),
        "bus_array": [{"uid": 1, "name": "b1"}],
        "demand_array": [
            {"uid": 1, "name": "load", "bus": 1, "lmax": [[v] for v in loads]}
        ],
        "generator_array": [
            {"uid": 1, "name": "grid", "bus": 1, "gcost": 50.0, "capacity": 1000.0},
            {
                "uid": 2,
                "name": unit.name,
                "bus": 1,
                "gcost": 10.0,
                "capacity": unit.pmax_mw,
            },
        ],
    }
    if zones and not native:
        system["decision_variable_array"] = dvs
        system["user_constraint_array"] = ucs
    case = {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": True,
                "scale_objective": 1000,
                "demand_fail_cost": 1000,
            },
        },
        "simulation": {
            "block_array": [{"uid": b + 1, "duration": 1.0} for b in range(3)],
            "stage_array": [
                {"uid": b + 1, "first_block": b, "count_block": 1} for b in range(3)
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": system,
    }
    if native:
        system["commitment_array"] = _native_zones(
            [unit], case["simulation"]["stage_array"]
        )
        system["commitment_array"][0]["uid"] = 1
        if native == "off":
            case["options"]["model_options"]["use_prohibited_zones"] = False
    return case


def main() -> None:
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent
    for name, (day, pump, zones) in model.VARIANTS.items():
        path = out / f"{name}.json"
        path.write_text(
            json.dumps(build(name, day, pump, zones), indent=1) + "\n", encoding="utf-8"
        )
        print(path)
    for name, (day, pump, zones) in NATIVE_VARIANTS.items():
        path = out / f"{name}.json"
        path.write_text(
            json.dumps(build(name, day, pump, zones, native=True), indent=1) + "\n",
            encoding="utf-8",
        )
        print(path)
    for zones, native in ((True, ""), (False, ""), (True, "on"), (True, "off")):
        case = build_fz_demo(zones, native)
        path = out / f"{case['system']['name']}.json"
        path.write_text(json.dumps(case, indent=1) + "\n", encoding="utf-8")
        print(path)


if __name__ == "__main__":
    main()
