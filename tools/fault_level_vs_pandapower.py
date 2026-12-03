#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Validate the fault-level (system strength) calibration against pandapower.

gtopt's `ac_check_calibrate = strength` computes the fault level at a
zone's bus from the Z-bus of the block: the network's series admittances
plus every source as ``-j S / x''d`` (provisions, and online synchronous
units at x''d = 0.2), ``S_k = 1 / |Z_kk|`` on 1 MVA.  This script builds
the same network in pandapower and runs its IEC 60909 three-phase
short-circuit (``pandapower.shortcircuit.calc_sc``, case "max"), with the
IEC corrections neutralised so both compute the classic Thevenin fault
level: generators at cos phi = 1 and x''d / c_max (so K_G * x''d = x''d),
no external grid, line capacitances and loads ignored (as IEC 60909), and
the result divided by c_max = 1.1.

Networks: WSCC 9-bus (``pandapower.networks.case9``, lines only) and
Garver's 6-bus with the Rahmani & Rashidinejad (2009) Test-2 plan.  For
each bus k a one-block gtopt case with a zone pilot at k is calibrated;
the fault level is the ``deficit`` column of
``ac_check_calibration_*`` (quantity ``fault_level``; Parquet or CSV per
``output_format``).

usage: python tools/fault_level_vs_pandapower.py <gtopt> <workdir>
"""

import csv
import json
import os
import subprocess
import sys
from pathlib import Path

import pandapower as pp
import pandapower.networks as pn
import pyarrow.csv as pacsv
import pyarrow.parquet as pq
from pandapower.shortcircuit import calc_sc

C_MAX = 1.1
XDPP = 0.2


def wscc9():
    """(kv, buses, lines [a, b, r_ohm, x_ohm], gens [bus, S_mva])."""
    net = pn.case9()
    kv = float(net.bus.vn_kv.iloc[0])
    buses = [int(b) + 1 for b in net.bus.index]
    lines = [
        (
            int(r.from_bus) + 1,
            int(r.to_bus) + 1,
            r.r_ohm_per_km * r.length_km,
            r.x_ohm_per_km * r.length_km,
        )
        for r in net.line.itertuples()
    ]
    gens = [(int(net.ext_grid.bus.iloc[0]) + 1, 250.0)]
    gens += [(int(g.bus) + 1, float(g.max_p_mw)) for g in net.gen.itertuples()]
    return kv, buses, lines, gens


def garver():
    kv = 230.0
    zb = kv * kv / 100.0
    xpu = {
        (1, 2): 0.40,
        (1, 4): 0.60,
        (1, 5): 0.20,
        (2, 3): 0.20,
        (2, 4): 0.40,
        (3, 5): 0.20,
        (2, 6): 0.30,
        (4, 6): 0.30,
    }
    circuits = [(1, 2), (1, 4), (1, 5), (2, 3), (2, 4), (3, 5), (2, 6), (3, 5)]
    circuits += [(4, 6), (4, 6)]
    lines = [(a, b, xpu[(a, b)] * zb / 10, xpu[(a, b)] * zb) for a, b in circuits]
    gens = [(1, 160.0), (3, 370.0), (6, 610.0)]
    return kv, list(range(1, 7)), lines, gens


def pandapower_fault_levels(kv, buses, lines, gens):
    net = pp.create_empty_network(sn_mva=100.0)
    idx = {b: pp.create_bus(net, vn_kv=kv, name=f"b{b}") for b in buses}
    for a, b, r, x in lines:
        pp.create_line_from_parameters(
            net,
            idx[a],
            idx[b],
            length_km=1.0,
            r_ohm_per_km=r,
            x_ohm_per_km=x,
            c_nf_per_km=0.0,
            max_i_ka=10.0,
        )
    for k, (b, s) in enumerate(gens):
        pp.create_gen(
            net,
            idx[b],
            p_mw=0.0,
            vn_kv=kv,
            sn_mva=s,
            xdss_pu=XDPP / C_MAX,
            rdss_ohm=0.0,
            cos_phi=1.0,
            slack=k == 0,
        )
    calc_sc(net, case="max", ip=False, ith=False, branch_results=False)
    return {
        b: 3**0.5 * kv * float(net.res_bus_sc.ikss_ka.iloc[i]) / C_MAX
        for i, b in enumerate(buses)
    }


def gtopt_case(kv, buses, lines, gens, pilot):
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "use_line_losses": False,
                "scale_objective": 1,
                "demand_fail_cost": 1000,
                "ac_check": "report",
                "ac_check_calibrate": "strength",
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "fault_level",
            "bus_array": [
                {
                    "uid": b,
                    "name": f"b{b}",
                    "voltage": kv,
                    **({"reference_theta": 0} if b == gens[0][0] else {}),
                }
                for b in buses
            ],
            "line_array": [
                {
                    "uid": i,
                    "name": f"l{i}",
                    "bus_a": f"b{a}",
                    "bus_b": f"b{b}",
                    "voltage": kv,
                    "resistance": r,
                    "reactance": x,
                    "tmax_ab": 10000,
                    "tmax_ba": 10000,
                }
                for i, (a, b, r, x) in enumerate(lines, start=1)
            ],
            "generator_array": [
                {
                    "uid": i,
                    "name": f"g{i}",
                    "bus": f"b{b}",
                    "gcost": 10.0,
                    "pmax": s,
                    "smax": s,
                    "vset": 1.0,
                }
                for i, (b, s) in enumerate(gens, start=1)
            ],
            "demand_array": [
                {"uid": 1, "name": "d", "bus": f"b{buses[-1]}", "lmax": 10.0}
            ],
            "reserve_zone_array": [
                {
                    "uid": 1,
                    "name": "sz",
                    "fault_level_req": 1.0,
                    "fault_level_cost": 1000.0,
                    "pilot_bus": f"b{pilot}",
                    "auto_calibrate": True,
                }
            ],
            "reserve_provision_array": [
                {
                    "uid": i,
                    "name": f"p{i}",
                    "generator": f"g{i}",
                    "reserve_zones": ["sz"],
                    "xdpp": XDPP,
                }
                for i in range(1, len(gens) + 1)
            ],
        },
    }


def gtopt_fault_level(gtopt, work, net, pilot):
    d = work / f"pilot_{pilot}"
    d.mkdir(parents=True, exist_ok=True)
    f = d / "case.json"
    f.write_text(json.dumps(gtopt_case(*net, pilot), indent=1))
    env = dict(os.environ)
    subprocess.run(
        [gtopt, str(f), "--output-directory", str(d / "out")],
        check=True,
        capture_output=True,
        env=env,
    )
    for row in read_calibration(d / "out"):
        if row["quantity"] == "fault_level":
            return row["bus"], float(row["deficit"])
    raise RuntimeError(f"no fault_level record in {d / 'out'}")


def read_calibration(out_dir: Path) -> list[dict]:
    """Rows of every ``ac_check_calibration_s*_p*`` file in @p out_dir.

    The log follows ``output_format``: Parquet (default) or CSV (plain,
    ``.csv.zst`` or ``.csv.gz``).
    """
    rows: list[dict] = []
    for p in sorted(out_dir.glob("ac_check_calibration_*")):
        name = p.name
        if name.endswith(".parquet"):
            rows += pq.read_table(p).to_pylist()
        elif name.endswith(".csv"):
            with p.open(encoding="utf-8", newline="") as fh:
                rows += list(csv.DictReader(fh))
        elif name.endswith((".csv.zst", ".csv.gz")):
            rows += pacsv.read_csv(p).to_pylist()
    return rows


def main():
    gtopt, work = sys.argv[1], Path(sys.argv[2])
    print("| Network | Bus | pandapower IEC 60909 [MVA] | gtopt [MVA] | rel. diff |")
    print("|---|---|---:|---:|---:|")
    worst = 0.0
    for name, net in (("WSCC 9-bus", wscc9()), ("Garver 6-bus", garver())):
        ref = pandapower_fault_levels(*net)
        for b in net[1]:
            bus, s = gtopt_fault_level(gtopt, work / name.split()[0], net, b)
            assert bus == f"b{b}", (bus, b)
            rel = abs(s - ref[b]) / ref[b]
            worst = max(worst, rel)
            print(f"| {name} | {b} | {ref[b]:.3f} | {s:.3f} | {rel:.1e} |")
    print(f"\nmax relative difference {worst:.2e}")


if __name__ == "__main__":
    main()
