"""Write the lng_trailer_pgds33 gtopt JSON from data/*.csv.

    python make_case.py [outdir]   (default: this directory)

Integrated power-gas distribution system after a disaster (33-bus
feeder, 20-node gas network, three LNG satellite stations, four LNG tube
trailers), restored over 14 h in 30-min stages.  Damaged lines, pipes,
the compressor and both gas sources come back at their repair times
(``active`` schedules).  Mobile storage routing is replaced by trailer
cargoes unloaded at the stations (``LngTerminal`` spot cargoes, a
fleet budget in user-constraint text).  See README.md for the mapping,
units and every assumption.
"""

import csv
import json
import math
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
DATA = HERE / "data"

STAGE_MIN = 30.0  # stage length [min]
N_STAGES = 28  # 14 h
KCF_TO_KM3 = 0.0283168  # 1 kcf = 28.3168 m³
LNG_DENSITY = 450.0  # kg/m³ LNG (assumption)
REGAS_FACTOR = 0.6  # km³ gas per m³ LNG (gtopt default, 1 m³ LNG ≈ 600 Sm³)
HEAT_RATE = 0.28  # km³/MWh of the gas-fired DGs (assumption, ≈ 10 MMBtu/MWh)
GAS_FAIL_COST = 10000.0  # USD/km³ shed gas load (assumption)
ELEC_VALUE_SCALE = 1000.0  # value [USD/kW] -> fcost [USD/MWh]
TRAILER_EARLIEST_MIN = 60.0  # every origin-station pair is <= 50 min apart
PSI_TO_BAR = 0.0689476
ATM_PSI = 14.696


def _rows(name: str) -> list[dict[str, str]]:
    with (DATA / name).open(newline="", encoding="utf-8") as fh:
        return list(csv.DictReader(fh))


def first_stage_after(minutes: float) -> int:
    """1-based uid of the first stage that starts at or after ``minutes``."""
    return math.ceil(minutes / STAGE_MIN - 1e-9) + 1


def active_from(minutes: float) -> list[int]:
    s0 = first_stage_after(minutes)
    return [1 if s >= s0 else 0 for s in range(1, N_STAGES + 1)]


def bar_abs(psig: float) -> float:
    return (psig + ATM_PSI) * PSI_TO_BAR


def build() -> dict:
    buses = _rows("buses.csv")
    damaged_lines = {
        frozenset((int(r["bus_a"]), int(r["bus_b"]))): float(r["repair_min"])
        for r in _rows("damaged_lines.csv")
    }
    damaged_pipes = {
        frozenset((int(r["from_node"]), int(r["to_node"]))): float(r["repair_min"])
        for r in _rows("damaged_pipes.csv")
    }
    damaged_comps = {
        frozenset((int(r["from_node"]), int(r["to_node"]))): float(r["repair_min"])
        for r in _rows("damaged_compressors.csv")
    }
    damaged_srcs = {
        int(r["gas_node"]): float(r["repair_min"]) for r in _rows("damaged_sources.csv")
    }

    bus_array = [{"uid": int(r["bus"]), "name": f"b{r['bus']}"} for r in buses]
    demand_array = []
    for r in buses:
        p_mw = float(r["p_kw"]) / 1000.0
        if p_mw <= 0.0:
            continue
        demand_array.append(
            {
                "uid": int(r["bus"]),
                "name": f"d{r['bus']}",
                "bus": f"b{r['bus']}",
                "lmax": p_mw,
                "capacity": p_mw,
                "fcost": float(r["value_usd_per_kw"]) * ELEC_VALUE_SCALE,
            }
        )

    line_array = []
    for k, r in enumerate(_rows("lines.csv"), start=1):
        a, b = int(r["bus_a"]), int(r["bus_b"])
        line = {
            "uid": k,
            "name": f"l{a}_{b}",
            "bus_a": f"b{a}",
            "bus_b": f"b{b}",
            "resistance": float(r["r_ohm"]),
            "reactance": float(r["x_ohm"]),
            "voltage": 12.66,
            "tmax_ab": 10.0,
            "tmax_ba": 10.0,
        }
        key = frozenset((a, b))
        if key in damaged_lines:
            line["active"] = active_from(damaged_lines[key])
        line_array.append(line)

    gas_node_array = [
        {
            "uid": int(r["gas_node"]),
            "name": f"g{r['gas_node']}",
            "pmin": round(bar_abs(float(r["pmin_psig"])), 4),
            "pmax": round(bar_abs(float(r["pmax_psig"])), 4),
        }
        for r in _rows("gas_nodes.csv")
    ]
    gas_demand_array = [
        {
            "uid": int(r["gas_node"]),
            "name": f"gd{r['gas_node']}",
            "gas_node": f"g{r['gas_node']}",
            "load": round(float(r["load_kcfh"]) * KCF_TO_KM3, 6),
            "fail_cost": GAS_FAIL_COST,
        }
        for r in _rows("gas_nodes.csv")
        if float(r["load_kcfh"]) > 0.0
    ]
    dp_max = max(
        float(r["pmax_psig"]) - float(r["pmin_psig"]) for r in _rows("gas_nodes.csv")
    )
    gas_pipe_array = []
    for r in _rows("gas_pipes.csv"):
        a, b = int(r["from_node"]), int(r["to_node"])
        pipe = {
            "uid": int(r["pipe"]),
            "name": f"gp{a}_{b}",
            "gas_node_a": f"g{a}",
            "gas_node_b": f"g{b}",
            "weymouth_mode": "none",
            "fmax": round(float(r["phi_kcf_per_psig"]) * dp_max * KCF_TO_KM3, 4),
        }
        key = frozenset((a, b))
        if key in damaged_pipes:
            pipe["active"] = active_from(damaged_pipes[key])
        gas_pipe_array.append(pipe)
        # `none` arcs carry flow a -> b only; a distribution pipe fed by
        # LNG mid-network flows either way, so add the reverse arc
        rev = dict(pipe)
        rev.update(
            uid=100 + int(r["pipe"]),
            name=f"gp{b}_{a}",
            gas_node_a=f"g{b}",
            gas_node_b=f"g{a}",
        )
        gas_pipe_array.append(rev)
    gas_compressor_array = []
    for r in _rows("gas_compressors.csv"):
        a, b = int(r["from_node"]), int(r["to_node"])
        comp = {
            "uid": int(r["compressor"]),
            "name": f"gc{a}_{b}",
            "gas_node_in": f"g{a}",
            "gas_node_out": f"g{b}",
            "max_ratio": float(r["ratio"]),
            "fuel_model": "none",
            # capacity not given: the largest source rate (non-binding)
            "fmax": round(6000.0 * KCF_TO_KM3, 4),
        }
        key = frozenset((a, b))
        if key in damaged_comps:
            comp["active"] = active_from(damaged_comps[key])
        gas_compressor_array.append(comp)
    gas_supply_array = []
    for r in _rows("gas_sources.csv"):
        node = int(r["gas_node"])
        sup = {
            "uid": int(r["source"]),
            "name": f"src{node}",
            "gas_node": f"g{node}",
            "fmin": float(r["fmin_kcfh"]) * KCF_TO_KM3,
            "fmax": round(float(r["fmax_kcfh"]) * KCF_TO_KM3, 4),
            "cost": 0.0,
        }
        if node in damaged_srcs:
            sup["active"] = active_from(damaged_srcs[node])
        gas_supply_array.append(sup)

    generator_array = []
    gas_turbine_array = []
    for r in _rows("gas_generators.csv"):
        k = int(r["gen"])
        generator_array.append(
            {
                "uid": k,
                "name": f"dg{k}",
                "bus": f"b{r['bus']}",
                "gcost": 0.0,
                "capacity": float(r["pmax_kw"]) / 1000.0,
            }
        )
        gas_turbine_array.append(
            {
                "uid": k,
                "name": f"dg{k}_gas",
                "generator": f"dg{k}",
                "gas_node": f"g{r['gas_node']}",
                "heat_rate": HEAT_RATE,
            }
        )

    trailers = _rows("trailers.csv")
    cargo_m3 = float(trailers[0]["capacity_t"]) * 1000.0 / LNG_DENSITY
    lng_terminal_array = []
    for r in _rows("lng_storages.csv"):
        s = int(r["storage"])
        vmax = float(r["smax_kg"]) / LNG_DENSITY
        # per stage: unload rate min(station port c_RP, trailer rate) [kg/h]
        rate_kgh = min(
            float(r["c_rp_max_kgh"]), float(trailers[0]["rate_t_per_h"]) * 1000.0
        )
        slots = rate_kgh * STAGE_MIN / 60.0 / (cargo_m3 * LNG_DENSITY)
        s0 = first_stage_after(TRAILER_EARLIEST_MIN)
        lng_terminal_array.append(
            {
                "uid": s,
                "name": f"lng{s}",
                "gas_node": f"g{int(float(r['gas_node']))}",
                "regas_factor": REGAS_FACTOR,
                "emin": 0.0,
                "emax": round(vmax, 6),
                "eini": round(vmax, 6),
                "sendout_max": round(float(r["d_rp_max_kgh"]) / LNG_DENSITY, 4),
                "spot_cargo_volume": round(cargo_m3, 6),
                "spot_cargo_max": [
                    round(slots, 6) if st >= s0 else 0.0
                    for st in range(1, N_STAGES + 1)
                ],
                "spot_cost": 0.0,
                # a trailer unloads at a rate inside the stage (slots
                # above), not as a cargo landing at the stage start
                "room_bound": False,
                "surplus_mode": "hard",
                "use_state_variable": True,
            }
        )

    fleet = len(trailers)
    decision_variable_array = [
        {
            "uid": 1,
            "name": "fleet",
            "scope": "block",
            "lower_bound": 0.0,
            "upper_bound": float(fleet),
            "link": True,
            "block_state": True,
            "initial_value": float(fleet),
        }
    ]
    user_constraint_array = [
        {
            "uid": 1,
            "name": "fleet_balance",
            "expression": (
                "decision_variable('fleet').value - prev(decision_variable('fleet').value)"
                " + sum(lng_terminal(all).spot) = 0"
            ),
        }
    ]

    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "method": "monolithic",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": False,
                "line_losses_mode": "none",
                "scale_objective": 1000,
                "demand_fail_cost": 1000,
            },
        },
        "simulation": {
            "block_array": [
                {"uid": s + 1, "duration": STAGE_MIN / 60.0} for s in range(N_STAGES)
            ],
            "stage_array": [
                {"uid": s + 1, "first_block": s, "count_block": 1}
                for s in range(N_STAGES)
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "lng_trailer_pgds33_spot",
            "bus_array": bus_array,
            "demand_array": demand_array,
            "generator_array": generator_array,
            "line_array": line_array,
            "gas_node_array": gas_node_array,
            "gas_demand_array": gas_demand_array,
            "gas_pipe_array": gas_pipe_array,
            "gas_compressor_array": gas_compressor_array,
            "gas_supply_array": gas_supply_array,
            "gas_turbine_array": gas_turbine_array,
            "lng_terminal_array": lng_terminal_array,
            "decision_variable_array": decision_variable_array,
            "user_constraint_array": user_constraint_array,
        },
    }


def main() -> None:
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else HERE
    path = out / "lng_trailer_pgds33_spot.json"
    path.write_text(json.dumps(build(), indent=1) + "\n", encoding="utf-8")
    print(path)


if __name__ == "__main__":
    main()
