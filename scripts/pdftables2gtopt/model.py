# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Turn the parsed DataGTT tables into the gtopt planning JSON.

Unit conversions (all declared in the case README):

* electric: kW → MW (1e-3); line R/X given in Ω at 12.66 kV; the PDF
  gives no line ratings — a uniform 5 MW rating is declared.
* pressure: psig → bar abs, ``(psig + 14.6959) * 0.0689476``.
* gas flow: 1 kcf/h = 28.3168 m³/h = 0.0283168 km³/h (gtopt "km³" is
  10³ m³, see docs/input-data.md §3.27).  The paper's linear pipe law
  ``f = φ·Δp`` becomes a one-way capacity-only arc with
  ``fmax = φ · (pmax − pmin)`` [kcf/h] (its largest possible flow);
  reverse service and pressure drops are a declared simplification.
* LNG: 450 kg/m³ (declared density); 1 m³ LNG ≈ 600 Sm³ of gas
  (``regas_factor`` 0.6 km³/m³, the gtopt default).

Trailer→station assignment: the four trailers start at transportation
nodes 1, 1, 6, 6 (PDF §4); each becomes a fixed LNG tank at the gas node
of a storage station (Table 9), the assignment of least total travel
time that serves every station (so every gas-fired plant starts with
fuel), see :func:`trailer_assignment`.  Shortest travel times over the Table 13 road
network justify the assignment; the routing itself is NOT modelled
(declared simplification, gtopt has no mobile LNG storage).
"""

from __future__ import annotations

import heapq
import itertools
from typing import Any

from pdftables2gtopt.tables import Tables

# ---------------------------------------------------------------------------
# Declared modelling constants (not in the PDF)
# ---------------------------------------------------------------------------

CASE_NAME = "lng_trailer_pgds33"
HORIZON_H = 12  # 12 blocks of 1 h cover the longest repair (700 min)
BLOCK_H = 1
LINE_RATING_MW = 5.0  # no line ratings in the PDF; uniform, non-binding
SUBSTATION_CAP_MW = 5.0  # bus-1 grid supply; not in the PDF, illustrative
SUBSTATION_GCOST = 50.0  # $/MWh upstream energy, illustrative
SUBSTATION_Q_MVAR = 5.0
GEN_VOM = 0.0  # fuel is priced by the gas balance; no VOM published
GAS_VOLL = 3000.0  # $/km³ city-gas shedding, not published
HEAT_RATE = 0.18  # km³/MWh, as in cases/lng_econ_gas_city_power
COMP_FMAX_KM3H = 300.0  # no compressor capacities published; non-binding
LNG_DENSITY_KG_M3 = 450.0
PSI_TO_BAR = 0.0689476
ATM_PSI = 14.6959
KCFH_TO_KM3H = 0.0283168

# Table 2 "Value ($/kw)" is the paper's load-shedding weight per kW and
# restoration step; the PDF gives no time unit.  Read as $/kWh of energy
# not served (1-h blocks), i.e. x1000 -> demand ``fcost`` in $/MWh.
# Declared assumption (case README); only the ranking of loads matters to
# the restoration, so the scale is illustrative.
LOAD_VALUE_TO_FCOST = 1000.0  # $/kWh -> $/MWh
# PWL loss segments spread over [0, loss_envelope]; the feeder flows are
# kW-scale (max ~4 MW on the substation trunk) and a [0, 5 MW] envelope
# would overestimate the tail losses by an order of magnitude
LOSS_ENVELOPE_MW = 2.0


def psig_to_bar(psig: float) -> float:
    return (psig + ATM_PSI) * PSI_TO_BAR


def stage_of_repair(repair_min: float) -> int:
    """First 1-indexed stage in which a repaired element is back."""
    stage = int(repair_min // 60) + 1
    if stage > HORIZON_H:
        raise ValueError(f"repair at {repair_min} min exceeds the horizon")
    return stage


def active_profile(repair_min: float | None) -> list[int]:
    """Per-stage `active` flag: out until repaired, in afterwards."""
    if repair_min is None:
        return [1] * HORIZON_H
    first = stage_of_repair(repair_min)
    return [0] * (first - 1) + [1] * (HORIZON_H - first + 1)


def in_service_profile(repair_min: float | None) -> list[list[int]] | None:
    """Per-(stage, block) ``in_service`` flag: 0 opens the line while it
    is being repaired (no flow, loss, balance or KVL contribution)."""
    if repair_min is None:
        return None
    first = stage_of_repair(repair_min)
    return [[0]] * (first - 1) + [[1]] * (HORIZON_H - first + 1)


# ---------------------------------------------------------------------------
# Trailer assignment (fixed-tank simplification of the routing)
# ---------------------------------------------------------------------------


def travel_times(t: Tables) -> dict[tuple[int, int], int]:
    """Shortest travel time (min) between every road-node pair (Dijkstra)."""
    adj: dict[int, list[tuple[int, int]]] = {}
    for e in t.road_edges:
        adj.setdefault(e.node_a, []).append((e.node_b, e.travel_min))
        adj.setdefault(e.node_b, []).append((e.node_a, e.travel_min))
    times: dict[tuple[int, int], int] = {}
    for src in sorted(adj):
        dist = {src: 0}
        pq = [(0, src)]
        while pq:
            d, u = heapq.heappop(pq)
            if d > dist.get(u, 1 << 30):
                continue
            for v, w in adj[u]:
                nd = d + w
                if nd < dist.get(v, 1 << 30):
                    dist[v] = nd
                    heapq.heappush(pq, (nd, v))
        for dst, d in dist.items():
            times[(src, dst)] = d
    return times


def trailer_assignment(t: Tables) -> list[tuple[str, int, int]]:
    """Map every trailer to (tank name, gas node, travel time in min).

    Each trailer (start road nodes from PDF §4: 1, 1, 6, 6) becomes a
    fixed tank at the gas node of one storage station of Table 9.  The
    assignment minimises the total travel time over the Table 13 road
    network, with every station served when there are at least as many
    trailers as stations (each station feeds one gas-fired plant, so
    every plant starts with fuel); ties go to the lexicographically
    smallest assignment.  For DataGTT this gives the two node-1 trailers
    stations 1 and 2 (gas nodes 3 and 9) and both node-6 trailers
    station 3 (gas node 11), 20 min each.  The routing itself is NOT
    modelled (declared simplification).
    """
    if t.trailers is None or t.storage is None:
        raise ValueError("trailer assignment needs the trailers and Table 9")
    starts = t.trailers.start_nodes
    stations = t.storage.transport_nodes
    gas_nodes = t.storage.gas_nodes
    times = travel_times(t)
    for start in starts:
        for station in stations:
            if (start, station) not in times:
                raise ValueError(
                    f"road network does not connect node {start} to station {station}"
                )
    cover = len(starts) >= len(stations)
    choices = [
        choice
        for choice in itertools.product(range(len(stations)), repeat=len(starts))
        if not cover or len(set(choice)) == len(stations)
    ]
    if not choices:
        raise ValueError("no trailer assignment found")

    def _cost(choice: tuple[int, ...]) -> tuple[int, int, tuple[int, ...]]:
        legs = [times[(start, stations[k])] for start, k in zip(starts, choice)]
        return (sum(legs), max(legs), choice)

    choice = min(choices, key=_cost)
    per_node = {gn: choice.count(k) for k, gn in enumerate(gas_nodes)}
    seen: dict[int, int] = {}
    out = []
    for start, k in zip(starts, choice):
        gn = gas_nodes[k]
        name = f"tank_gn{gn}"
        if per_node[gn] > 1:
            name += f"_{'abcdefghijklmnopqrstuvwxyz'[seen.get(gn, 0)]}"
        seen[gn] = seen.get(gn, 0) + 1
        out.append((name, gn, times[(start, stations[k])]))
    return out


def damaged_repairs(
    damaged: dict[tuple[int, int], int],
    pairs: list[tuple[int, int]],
    what: str,
    *,
    directed: bool = False,
) -> list[int | None]:
    """Repair time of each element of *pairs* (None = undamaged).

    A damaged ``(a, b)`` key of the PDF matches the element ``(a, b)`` or,
    unless *directed*, ``(b, a)``; a key that matches no element is an
    error (it would silently leave a damaged element in service).
    """
    out: list[int | None] = [None] * len(pairs)
    for (a, b), repair in damaged.items():
        hits = [
            i
            for i, (x, y) in enumerate(pairs)
            if (x, y) == (a, b) or (not directed and (x, y) == (b, a))
        ]
        if not hits:
            raise ValueError(f"damaged {what} ({a},{b}) matches no {what}")
        for i in hits:
            out[i] = repair
    return out


# ---------------------------------------------------------------------------
# The gtopt planning JSON
# ---------------------------------------------------------------------------


def build_case(t: Tables) -> dict[str, Any]:
    pmin_bar = round(psig_to_bar(t.pressure_min_psig), 4)
    pmax_bar = round(psig_to_bar(t.pressure_max_psig), 4)
    dp_psig = t.pressure_max_psig - t.pressure_min_psig

    # ---- electric system ------------------------------------------------
    bus_array = []
    gen_buses = {g.dist_node for g in t.gas_gens}
    for n in range(1, 34):
        bus: dict[str, Any] = {
            "uid": n,
            "name": f"b{n}",
            "voltage": 12.66,
            "vmin_pu": 0.9,
            "vmax_pu": 1.1,
        }
        if n == 1:
            bus["reference_theta"] = 0
            bus["reference_voltage"] = 1.0
        elif n in gen_buses:
            # DistFlow root of each gas-gen island (they are grid-forming
            # while the feeder is islanded)
            bus["reference_voltage"] = 1.0
        bus_array.append(bus)

    line_array = []
    line_repairs = damaged_repairs(
        t.damaged_lines, [(ln.node_a, ln.node_b) for ln in t.dist_lines], "line"
    )
    for i, (ln, repair) in enumerate(zip(t.dist_lines, line_repairs), start=1):
        line = {
            "uid": i,
            "name": f"l{ln.node_a}_{ln.node_b}",
            "bus_a": f"b{ln.node_a}",
            "bus_b": f"b{ln.node_b}",
            "voltage": 12.66,
            "resistance": ln.r_ohm,
            "reactance": ln.x_ohm,
            "tmax_ab": LINE_RATING_MW,
            "tmax_ba": LINE_RATING_MW,
            "loss_envelope": LOSS_ENVELOPE_MW,
        }
        in_service = in_service_profile(repair)
        if in_service is not None:
            line["in_service"] = in_service
        line_array.append(line)

    demand_array = []
    uid = 0
    for ld in t.loads:
        if ld.p_kw == 0 and ld.q_kvar == 0:
            continue
        uid += 1
        demand_array.append(
            {
                "uid": uid,
                "name": f"d{ld.node}",
                "bus": f"b{ld.node}",
                "lmax": round(ld.p_kw / 1000.0, 6),
                "qload": round(ld.q_kvar / 1000.0, 6),
                "capacity": round(ld.p_kw / 1000.0, 6),
                "fcost": round(ld.value_per_kw * LOAD_VALUE_TO_FCOST, 6),
            }
        )

    generator_array = [
        {
            "uid": 1,
            "name": "grid",
            "bus": "b1",
            "gcost": SUBSTATION_GCOST,
            "capacity": SUBSTATION_CAP_MW,
            "qmin": -SUBSTATION_Q_MVAR,
            "qmax": SUBSTATION_Q_MVAR,
        }
    ]
    for g in t.gas_gens:
        generator_array.append(
            {
                "uid": g.gen_id + 1,
                "name": f"u{g.dist_node}",
                "bus": f"b{g.dist_node}",
                "gcost": GEN_VOM,
                "capacity": round(g.pmax_kw / 1000.0, 6),
                "qmin": -round(g.qmax_kvar / 1000.0, 6),
                "qmax": round(g.qmax_kvar / 1000.0, 6),
            }
        )

    # ---- gas system ------------------------------------------------------
    gas_node_array = [
        {"uid": n, "name": f"gn{n}", "pmin": pmin_bar, "pmax": pmax_bar}
        for n in range(1, 21)
    ]

    gas_pipe_array = []
    pipe_repairs = damaged_repairs(
        t.gas_pipe_repairs, [(p.node_a, p.node_b) for p in t.gas_pipes], "pipeline"
    )
    for p, repair in zip(t.gas_pipes, pipe_repairs):
        pipe: dict[str, Any] = {
            "uid": p.pipe_id,
            "name": f"p{p.node_a}_{p.node_b}",
            "gas_node_a": f"gn{p.node_a}",
            "gas_node_b": f"gn{p.node_b}",
            "fmax": round(p.phi_kcfh_per_psig * dp_psig * KCFH_TO_KM3H, 4),
            "weymouth_mode": "none",
        }
        if repair is not None:
            pipe["active"] = active_profile(repair)
        gas_pipe_array.append(pipe)

    gas_compressor_array = []
    for c in t.compressors:
        comp: dict[str, Any] = {
            "uid": c.comp_id,
            "name": f"cmp{c.node_in}_{c.node_out}",
            "gas_node_in": f"gn{c.node_in}",
            "gas_node_out": f"gn{c.node_out}",
            "fmax": COMP_FMAX_KM3H,
            "max_ratio": c.ratio,
            "fuel_model": "none",
        }
        if c.repair_min is not None:
            comp["active"] = active_profile(c.repair_min)
        gas_compressor_array.append(comp)

    gas_supply_array = []
    for s in t.gas_sources:
        gas_supply_array.append(
            {
                "uid": s.source_id,
                "name": f"src{s.node}",
                "gas_node": f"gn{s.node}",
                "fmin": round(s.lower_kcfh * KCFH_TO_KM3H, 4),
                "fmax": round(s.upper_kcfh * KCFH_TO_KM3H, 4),
                "cost": 0.0,
                "active": active_profile(s.repair_min),
            }
        )

    gas_demand_array = []
    uid = 0
    for gn in t.gas_nodes:
        if gn.load_kcfh == 0:
            continue
        uid += 1
        gas_demand_array.append(
            {
                "uid": uid,
                "name": f"gc{gn.node}",
                "gas_node": f"gn{gn.node}",
                "load": round(gn.load_kcfh * KCFH_TO_KM3H, 4),
                "fail_cost": GAS_VOLL,
            }
        )

    gas_turbine_array = [
        {
            "uid": g.gen_id,
            "name": f"u{g.dist_node}_gas",
            "generator": f"u{g.dist_node}",
            "gas_node": f"gn{g.gas_node}",
            "heat_rate": HEAT_RATE,
        }
        for g in t.gas_gens
    ]

    # ---- trailers as fixed LNG tanks --------------------------------------
    if t.trailers is None:
        raise ValueError("the trailer parameters (PDF section 4) are missing")
    tank_m3 = t.trailers.capacity_t * 1000.0 / LNG_DENSITY_KG_M3
    sendout_m3h = t.trailers.rate_tph * 1000.0 / LNG_DENSITY_KG_M3
    lng_terminal_array = []
    for uid, (name, gas_node, _travel) in enumerate(trailer_assignment(t), start=1):
        lng_terminal_array.append(
            {
                "uid": uid,
                "name": name,
                "gas_node": f"gn{gas_node}",
                "regas_factor": 0.6,
                "emin": 0.0,
                "emax": round(tank_m3, 4),
                "eini": round(tank_m3, 4),
                "annual_standing_loss": 0.0,
                "sendout_max": round(sendout_m3h, 4),
                "delivery": [0] * HORIZON_H,
                "delivery_mode": "arrival",
                "surplus_mode": "hard",
                "use_state_variable": True,
                "energy_equivalent_factor": round(1.0 / (0.6 * HEAT_RATE), 4),
            }
        )

    # ---- simulation --------------------------------------------------------
    simulation = {
        "block_array": [{"uid": b + 1, "duration": BLOCK_H} for b in range(HORIZON_H)],
        "stage_array": [
            {
                "uid": s + 1,
                "first_block": s,
                "count_block": 1,
                "active": 1,
            }
            for s in range(HORIZON_H)
        ],
        "scenario_array": [{"uid": 1, "probability_factor": 1.0}],
    }

    options = {
        "annual_discount_rate": 0.0,
        "output_format": "csv",
        "output_compression": "uncompressed",
        "method": "monolithic",
        "model_options": {
            "use_single_bus": False,
            "use_kirchhoff": True,
            "network_model": "lindistflow",
            # damaged lines are opened with per-stage `in_service: 0`
            # (no flow/KVL contribution); a spanning-forest radiality row
            # over switchable lines would needlessly reconfigure the feeder
            "ldf_radiality": False,
            "line_losses_mode": "piecewise",
            "loss_segments": 16,
            "ldf_q_loss_segments": 16,
            "loss_thermal_cost": 0.0,
            "demand_fail_cost": 0,
            "scale_objective": 1,
        },
    }

    return {
        "options": options,
        "simulation": simulation,
        "system": {
            "name": CASE_NAME,
            "bus_array": bus_array,
            "generator_array": generator_array,
            "demand_array": demand_array,
            "line_array": line_array,
            "gas_node_array": gas_node_array,
            "gas_supply_array": gas_supply_array,
            "gas_demand_array": gas_demand_array,
            "gas_pipe_array": gas_pipe_array,
            "gas_compressor_array": gas_compressor_array,
            "gas_turbine_array": gas_turbine_array,
            "lng_terminal_array": lng_terminal_array,
        },
    }
