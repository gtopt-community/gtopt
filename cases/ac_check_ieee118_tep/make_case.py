#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build ac_check_ieee118_tep.json from pandapower's MATPOWER case118.

The network, AC data (taps, charging, shunts, set-points, Q limits) and
loads are MATPOWER case118 (pandapower π branch model).  Added for a
two-stage expansion study: line ratings at 110 % of the base-case flow
magnitude (at least 40 MW), each line expandable by up to two modules of
50 % of its rating, load blocks of 100 / 85 / 65 % and 20 % load growth
in stage 2, linear generation costs 10-40 $/MWh by unit size.

usage: python make_case.py  (needs pandapower)
"""

import json
from pathlib import Path

import numpy as np
import pandapower as pp
import pandapower.networks as pn
from pandapower.pypower.idx_brch import (
    BR_B,
    BR_R,
    BR_STATUS,
    BR_X,
    F_BUS,
    PF,
    PT,
    QF,
    QT,
    T_BUS,
    TAP,
)
from pandapower.pypower.idx_bus import BASE_KV, BS, BUS_TYPE, PD, QD
from pandapower.pypower.idx_gen import GEN_BUS, GEN_STATUS, PMAX, QMAX, QMIN, VG

LEVELS = (1.0, 0.85, 0.65)
GROWTH = (1.0, 1.2)
HOURS = (1000, 4000, 3760)


def main() -> None:
    net = pn.case118()
    pp.runpp(net, trafo_model="pi", calculate_voltage_angles=True)
    ppc = net._ppc  # pylint: disable=protected-access
    bus, br, gen = ppc["bus"], ppc["branch"], ppc["gen"]
    base = ppc["baseMVA"]
    nb = bus.shape[0]
    slack = int(np.where(bus[:, BUS_TYPE] == 3)[0][0])
    buses = []
    for i in range(nb):
        b = {"uid": i + 1, "name": f"b{i + 1}", "voltage": float(bus[i, BASE_KV])}
        b.update(vmin_pu=0.94, vmax_pu=1.06)
        if i == slack:
            b["reference_theta"] = 0
        if bus[i, BS] != 0:
            b["shunt_q"] = float(bus[i, BS])
        buses.append(b)
    lines = []
    for k in range(br.shape[0]):
        if br[k, BR_STATUS].real == 0:
            continue
        f, t = int(br[k, F_BUS].real), int(br[k, T_BUS].real)
        kv = float(bus[f, BASE_KV])
        zb = kv * kv / base
        flow = max(
            abs(complex(br[k, PF].real, br[k, QF].real)),
            abs(complex(br[k, PT].real, br[k, QT].real)),
        )
        rating = round(max(1.1 * flow, 40.0), 1)
        x = float(br[k, BR_X].real)
        ln = {
            "uid": k + 1,
            "name": f"l{f + 1}_{t + 1}_{k + 1}",
            "bus_a": f + 1,
            "bus_b": t + 1,
            "voltage": kv,
            "resistance": round(float(br[k, BR_R].real) * zb, 6),
            "reactance": round(x * zb, 6),
            "tmax_ab": 3 * rating,
            "tmax_ba": 3 * rating,
            "capacity": rating,
            "expcap": round(0.5 * rating, 1),
            "expmod": 2,
            "annual_capcost": round(2000.0 * (1.0 + 20.0 * x), 1),
        }
        if br[k, BR_B].real != 0:
            ln["shunt_q"] = round(float(br[k, BR_B].real) * base, 6)
        tap = br[k, TAP].real
        if tap not in (0.0, 1.0):
            ln["tap_ratio"] = float(tap)
        lines.append(ln)
    gens = []
    for g in range(gen.shape[0]):
        if gen[g, GEN_STATUS] <= 0:
            continue
        pmax = float(gen[g, PMAX])
        gens.append(
            {
                "uid": g + 1,
                "name": f"g{g + 1}",
                "bus": int(gen[g, GEN_BUS]) + 1,
                "pmin": 0,
                "pmax": pmax,
                "gcost": round(40.0 - 30.0 * min(pmax, 700.0) / 700.0, 2),
                "vset": float(gen[g, VG]),
                "qmin": float(gen[g, QMIN]),
                "qmax": float(gen[g, QMAX]),
            }
        )
    dems = []
    for i in range(nb):
        if bus[i, PD] == 0 and bus[i, QD] == 0:
            continue
        p, q = float(bus[i, PD]), float(bus[i, QD])
        dems.append(
            {
                "uid": i + 1,
                "name": f"d{i + 1}",
                "bus": i + 1,
                "lmax": [[round(p * g * lv, 3) for lv in LEVELS] for g in GROWTH],
                "qload": [[round(q * g * lv, 3) for lv in LEVELS] for g in GROWTH],
            }
        )
    blocks = [
        {"uid": (s * 3) + j + 1, "duration": h}
        for s in range(2)
        for j, h in enumerate(HOURS)
    ]
    case = {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "scale_objective": 1000,
                "demand_fail_cost": 10000,
                "ac_check": "report",
                "ac_check_blocks": "all",
            },
        },
        "simulation": {
            "annual_discount_rate": 0.0,
            "block_array": blocks,
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 3},
                {"uid": 2, "first_block": 3, "count_block": 3},
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "ac_check_ieee118_tep",
            "bus_array": buses,
            "generator_array": gens,
            "demand_array": dems,
            "line_array": lines,
        },
    }
    out = Path(__file__).with_name("ac_check_ieee118_tep.json")
    out.write_text(json.dumps(case, indent=1) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
