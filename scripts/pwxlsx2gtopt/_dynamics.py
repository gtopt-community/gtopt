# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt-dynamics inputs of the TSCOPF transient check.

Writes the stability network case (``<name>.net.json``), its side-car
(``<name>.dyn.json``, schema version 2, see gtopt-dynamics
``docs/dyn-json.md``) and the reference limits of the TSCOPF model
(``<name>.tscopf_reference.json``).  Nothing is simulated here.

The dynamic model is the one of the GAMS TSCOPF data (re-implemented
from its description, no code copied):

* classical machines (GENCLS, power form of the swing equation
  ``2H dΔω/dt = Pm − Pe − D Δω``) for every non-wind unit, with ``H``,
  ``D`` and ``x'd`` of the GAMS tables on the 100 MVA system base
  (``mbase`` = system base);
* wind units without a machine model: constant P and Q
  (``unmodeled_generator = constant_power``);
* constant-impedance loads (ZIP ``pz = qz = 1``);
* a bolted three-phase fault at the bus whose diagonal changes in the
  fault matrix (``Y_f``), cleared after ``clearing time`` by opening the
  branches that disappear from the post-fault matrix (``Y_pf``);
* the stability limit is a rotor-angle deviation from the centre of
  inertia (COI) of at most ``angle_limit`` degrees for every machine
  except the exchange equivalents (units with a negative base output).
"""

from __future__ import annotations

import csv
import logging
from pathlib import Path
from typing import Any

from gtopt_shared.json_planning import build_json_item

from pwxlsx2gtopt._case import CaseOptions, _is_wind, bus_name, gen_name, line_name
from pwxlsx2gtopt._gams import GamsData
from pwxlsx2gtopt._reader import PwWorkbook

logger = logging.getLogger(__name__)

#: Fault reactance of a bolted fault [p.u.] (``Y_f`` adds 1e6 p.u.).
FAULT_X_PU = 1e-6


def read_dispatch(output_dir: Path, case: dict[str, Any]) -> dict[str, float]:
    """Generator MW of block 1 of a gtopt run, keyed by generator name.

    Reads ``Generator/generation_sol.csv`` or the per-scene
    ``generation_sol_s<k>.csv`` of a run.  gtopt writes no row for a zero
    value, so every generator of *case* starts at 0 MW.
    """
    names = {g["uid"]: g["name"] for g in case["system"]["generator_array"]}
    hits = sorted((Path(output_dir) / "Generator").glob("generation_sol*.csv"))
    if not hits:
        raise FileNotFoundError(f"{output_dir}: no Generator/generation_sol*.csv")
    out: dict[str, float] = dict.fromkeys(names.values(), 0.0)
    with hits[0].open(encoding="utf-8", newline="") as fh:
        for row in csv.DictReader(fh):
            if int(row.get("block", 1)) != 1 or int(row.get("scenario", 1)) != 1:
                continue
            uid = int(row["uid"])
            if uid in names:
                out[names[uid]] = float(row["value"])
    return out


def _machine_params(gams: GamsData, bus: int) -> tuple[float, float, float] | None:
    key = str(bus)
    h, d, xdp = gams.param("H"), gams.param("D"), gams.param("xd_p")
    if key not in h or key not in xdp:
        return None
    return h[key], d.get(key, 0.0), xdp[key]


def build_dynamics(  # pylint: disable=too-many-locals,too-many-branches
    book: PwWorkbook,
    opts: CaseOptions,
    gams: GamsData,
    dispatch: dict[str, float] | None = None,
    *,
    fault_time: float = 0.1,
    f_base: float = 50.0,
) -> tuple[dict[str, Any], dict[str, Any], dict[str, Any]]:
    """``(net, dyn, reference)`` dicts of the transient check."""
    sb = opts.s_base
    shunts = gams.shunts_pu()
    machines = {b: m for b in book.bus_numbers() if (m := _machine_params(gams, b))}
    slack = opts.slack_bus if opts.slack_bus is not None else _largest_machine(book)

    gens: list[dict[str, Any]] = []
    gencls: list[dict[str, Any]] = []
    unmodeled: list[str] = []
    exchange: list[str] = []
    pv_buses: set[int] = set()
    for g in book.gens:
        if not g.closed:
            continue
        uid = len(gens) + 1
        name = gen_name(g)
        if g.gen_mw < 0:
            pgen = g.gen_mw
            exchange.append(name)
        elif dispatch is not None and name in dispatch:
            pgen = dispatch[name]
        elif opts.wind_fraction is not None and _is_wind(g):
            pgen = opts.wind_fraction * g.pmax
        else:
            pgen = g.gen_mw
        gens.append(
            build_json_item(
                uid=uid,
                name=name,
                bus=g.bus,
                pgen=round(pgen, 6),
                v_set=opts.flat_vset or g.vset,
                qmin=g.qmin,
                qmax=g.qmax,
            )
        )
        params = machines.get(g.bus)
        if _is_wind(g) or params is None:
            unmodeled.append(name)
            continue
        pv_buses.add(g.bus)
        h, d, xdp = params
        gencls.append(
            {
                "uid": uid,
                "name": f"{name}.gencls",
                "generator": uid,
                "mbase": sb,
                "h": h,
                "d": d,
                "xdp": xdp,
                "swing": "power",
            }
        )

    buses = []
    for b in sorted(book.buses, key=lambda x: x.number):
        btype = (
            "slack" if b.number == slack else ("pv" if b.number in pv_buses else "pq")
        )
        bsh = shunts.get(str(b.number))
        buses.append(
            build_json_item(
                uid=b.number,
                name=bus_name(b.number),
                type=btype,
                voltage=b.nom_kv or None,
                b_shunt=round(bsh * sb, 6) if bsh else None,
            )
        )

    lines: list[dict[str, Any]] = []
    pair_lines: dict[tuple[int, int], list[int]] = {}
    for ln in book.lines:
        if not ln.closed:
            continue
        uid = len(lines) + 1
        lines.append(
            build_json_item(
                uid=uid,
                name=line_name(ln),
                bus_a=ln.from_bus,
                bus_b=ln.to_bus,
                r=ln.r,
                x=ln.x,
                b=ln.b,
            )
        )
        key = (min(ln.from_bus, ln.to_bus), max(ln.from_bus, ln.to_bus))
        pair_lines.setdefault(key, []).append(uid)

    pl, ql = gams.param("Pl"), gams.param("Ql")
    demands: list[dict[str, Any]] = []
    zip_loads = []
    for bus, p in sorted(pl.items(), key=lambda kv: int(kv[0])):
        if p == 0 and ql.get(bus, 0.0) == 0:
            continue
        uid = len(demands) + 1
        demands.append(
            {
                "uid": uid,
                "name": f"d{bus}",
                "bus": int(bus),
                "p": round(p * sb, 6),
                "q": round(ql.get(bus, 0.0) * sb, 6),
            }
        )
        zip_loads.append(
            {"uid": uid, "name": f"d{bus}.zip", "demand": uid, "pz": 1.0, "qz": 1.0}
        )

    clearing = gams.notes.get("clearing time", 0.2)
    events: list[dict[str, Any]] = []
    fault = gams.fault()
    if fault is not None:
        fbus = int(fault[0])
        events.append(
            {
                "uid": 1,
                "name": f"fault_b{fbus}",
                "time": fault_time,
                "type": "bus_fault",
                "bus": fbus,
                "x": FAULT_X_PU,
            }
        )
        events.append(
            {
                "uid": 2,
                "name": f"clear_b{fbus}",
                "time": fault_time + clearing,
                "type": "clear_fault",
                "bus": fbus,
            }
        )
    for i, j, _db in gams.outage_pairs():
        for luid in pair_lines.get((min(int(i), int(j)), max(int(i), int(j))), []):
            events.append(
                {
                    "uid": len(events) + 1,
                    "name": f"open_{lines[luid - 1]['name']}",
                    "time": fault_time + clearing,
                    "type": "line_trip",
                    "line": luid,
                }
            )

    net = {
        "options": {"name": opts.name, "s_base": sb, "f_base": f_base},
        "bus_array": buses,
        "line_array": lines,
        "generator_array": gens,
        "demand_array": demands,
    }
    dyn: dict[str, Any] = {
        "version": 2,
        "source": {
            "format": "GAMS TSCOPF data (IEEE DataPort jmrt-dh93)",
            "file": "system constraints.gms",
        },
        "network": f"{opts.name}.net.json",
        "options": {
            "frequency_reference": "coi",
            "unmodeled_generator": "constant_power",
        },
        "gencls_array": gencls,
        "zip_load_array": zip_loads,
        "event_array": events,
    }
    reference = {
        "case": opts.name,
        "simulation_time_s": gams.notes.get("simulation time", 2.0),
        "fault_time_s": fault_time,
        "clearing_time_s": clearing,
        "fault_bus": int(fault[0]) if fault is not None else None,
        "tripped_lines": [e["name"] for e in events if e["type"] == "line_trip"],
        "time_step_s": gams.scalars.get("Dt"),
        "angle_limit_deg": gams.scalars.get("angle_limit"),
        "speed_limit_rad_s": gams.scalars.get("speed_limit"),
        "angle_reference": "COI (H-weighted) of the GENCLS machines",
        "coi_excluded": exchange,
        "unmodeled_generators": unmodeled,
        "dispatch": "gtopt OPF output"
        if dispatch is not None
        else "workbook base case",
    }
    logger.info(
        "dynamics: %d GENCLS machines, %d unmodeled units, %d loads, %d events",
        len(gencls),
        len(unmodeled),
        len(demands),
        len(events),
    )
    return net, dyn, reference


def _largest_machine(book: PwWorkbook) -> int:
    best = max(
        (g for g in book.gens if g.closed and g.gen_mw >= 0 and not _is_wind(g)),
        key=lambda g: (g.pmax, -g.bus),
    )
    return best.bus
