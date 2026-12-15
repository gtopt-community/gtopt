#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Validate gtopt `model_options.ac_check` against pandapower.

Each MATPOWER case of ``pandapower.networks`` is solved by pandapower
(Newton, flat start, ``trafo_model="pi"`` = the MATPOWER branch model),
then rebuilt as a one-block gtopt DC Kirchhoff case with the AC fields
(per-unit lines on ``ac_check_base_mva``, ``shunt_q``, taps, ``vset``,
``qmin`` / ``qmax``, ``qload``) and the dispatch fixed to pandapower's
(the slack unit free).  gtopt's AC check of that dispatch must give
pandapower's voltages.  Prints a Markdown table.

usage: python tools/ac_check_vs_pandapower.py <gtopt> <workdir>
           [case14 case57 case118]
"""

import csv
import json
import subprocess
import sys
import time
from pathlib import Path

import gtopt_result_stream
import numpy as np
import pandapower as pp
import pandapower.networks as pn
from pandapower.pypower.idx_brch import (
    BR_B,
    BR_G,
    BR_R,
    BR_STATUS,
    BR_X,
    F_BUS,
    SHIFT,
    T_BUS,
    TAP,
)
from pandapower.pypower.idx_bus import BS, BUS_TYPE, GS, PD, QD, VA, VM
from pandapower.pypower.idx_gen import GEN_BUS, GEN_STATUS, PG, QMAX, QMIN, VG


def build(name, qlims):
    net = getattr(pn, name)()
    pp.runpp(
        net,
        algorithm="nr",
        tolerance_mva=1e-11,
        enforce_q_lims=qlims,
        calculate_voltage_angles=True,
        init="flat",
        max_iteration=50,
        trafo_model="pi",
    )
    ppc = net._ppc
    bus, br, gen = ppc["bus"], ppc["branch"], ppc["gen"]
    base = ppc["baseMVA"]
    nb = bus.shape[0]
    assert np.all(np.abs(bus[:, GS]) < 1e-12)
    assert np.all(np.abs(br[:, BR_G]) < 1e-15)
    slack = int(np.where(bus[:, BUS_TYPE] == 3)[0][0])
    j_bus = []
    for i in range(nb):
        b = {"uid": i + 1, "name": f"b{i + 1}"}
        if i == slack:
            b["reference_theta"] = 0
        if abs(bus[i, BS]) > 0:
            b["shunt_q"] = float(bus[i, BS])
        j_bus.append(b)
    j_line = []
    for k in range(br.shape[0]):
        if br[k, BR_STATUS].real == 0:
            continue
        tap = br[k, TAP].real or 1.0
        ln = {
            "uid": k + 1,
            "name": f"l{k + 1}",
            "bus_a": int(br[k, F_BUS].real) + 1,
            "bus_b": int(br[k, T_BUS].real) + 1,
            "resistance": float(br[k, BR_R].real),
            "reactance": float(br[k, BR_X].real),
            "tmax_ab": 1e5,
            "tmax_ba": 1e5,
        }
        if abs(br[k, BR_B].real) > 0:
            ln["shunt_q"] = float(br[k, BR_B].real) * base
        if abs(tap - 1.0) > 1e-12:
            ln["tap_ratio"] = float(tap)
        if abs(br[k, SHIFT].real) > 0:
            ln["phase_shift_deg"] = float(br[k, SHIFT].real)
        j_line.append(ln)
    j_gen = []
    for g in range(gen.shape[0]):
        if gen[g, GEN_STATUS] <= 0:
            continue
        bi = int(gen[g, GEN_BUS])
        u = {
            "uid": g + 1,
            "name": f"g{g + 1}",
            "bus": bi + 1,
            "gcost": 1,
            "vset": float(gen[g, VG]),
            "qmin": float(gen[g, QMIN]),
            "qmax": float(gen[g, QMAX]),
        }
        if bi == slack:
            u.update(pmin=-1e5, pmax=1e5)
        else:
            u.update(pmin=float(gen[g, PG]), pmax=float(gen[g, PG]))
        j_gen.append(u)
    j_dem = []
    for i in range(nb):
        if bus[i, PD] == 0 and bus[i, QD] == 0:
            continue
        assert bus[i, PD] >= 0
        j_dem.append(
            {
                "uid": i + 1,
                "name": f"d{i + 1}",
                "bus": i + 1,
                "lmax": float(bus[i, PD]),
                "qload": float(bus[i, QD]),
            }
        )
    pg_slack = float(
        gen[(gen[:, GEN_BUS] == slack) & (gen[:, GEN_STATUS] > 0), PG].sum()
    )
    p_dc_slack = float(
        bus[:, PD].sum()
        - gen[(gen[:, GEN_BUS] != slack) & (gen[:, GEN_STATUS] > 0), PG].sum()
    )
    planning = {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "output_round_decimals": 14,
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "use_line_losses": False,
                "scale_objective": 1,
                "demand_fail_cost": 1000,
                "ac_check": "report",
                "ac_check_blocks": "all",
                "ac_check_slack": "single",
                "ac_check_tolerance": 1e-11,
                "ac_check_base_mva": base,
                "ac_check_q_limits": qlims,
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": name,
            "bus_array": j_bus,
            "generator_array": j_gen,
            "demand_array": j_dem,
            "line_array": j_line,
        },
    }
    ref = {
        "vm": bus[:, VM].real.copy(),
        "va": np.deg2rad(bus[:, VA].real) - np.deg2rad(bus[slack, VA].real),
        "slack_mw": pg_slack - p_dc_slack,
        "nb": nb,
        "nl": len(j_line),
        "ng": len(j_gen),
    }
    return planning, ref


def read_sol(out, cls, field):
    """``{uid: value}`` of ``<cls>/<field>`` in any output layout."""
    return gtopt_result_stream.uid_values(out, f"{cls}/{field}")


def main():
    gtopt, work = sys.argv[1], Path(sys.argv[2])
    cases = sys.argv[3:] or ["case14", "case57", "case118"]
    rows = []
    for name in cases:
        for qlims in (False, True):
            planning, ref = build(name, qlims)
            d = work / f"{name}_q{int(qlims)}"
            d.mkdir(parents=True, exist_ok=True)
            planning["options"]["output_directory"] = str(d / "out")
            jf = d / f"{name}.json"
            jf.write_text(json.dumps(planning, indent=1))
            t0 = time.perf_counter()
            r = subprocess.run(
                [gtopt, str(jf)], check=False, cwd=d, capture_output=True, text=True
            )
            wall = time.perf_counter() - t0
            (d / "log.txt").write_text(r.stdout + r.stderr)
            if r.returncode != 0:
                print(name, qlims, "gtopt rc", r.returncode, r.stderr[-2000:])
                continue
            vac = read_sol(d / "out", "Bus", "vac_sol")
            th = read_sol(d / "out", "Bus", "thetaac_sol")
            vm, va = vac, th
            dv = max(abs(vm.get(i + 1, 0.0) - ref["vm"][i]) for i in range(ref["nb"]))
            da = max(abs(va.get(i + 1, 0.0) - ref["va"][i]) for i in range(ref["nb"]))
            with (d / "out" / "ac_check_blocks_s0_p0.csv").open() as fb:
                blk = next(csv.DictReader(fb))
            rows.append(
                (
                    name,
                    qlims,
                    ref["nb"],
                    ref["nl"],
                    ref["ng"],
                    dv,
                    da,
                    float(blk["slack_mw"]),
                    ref["slack_mw"],
                    blk["iterations"],
                    blk["q_limited"],
                    float(blk["seconds"]),
                    wall,
                )
            )
            print(rows[-1], flush=True)
    print(
        "\n| case | Q lims | buses | lines | gens | max dV [p.u.] "
        "| max dtheta [rad] | slack dP gtopt / pp [MW] | NR it | PV->PQ "
        "| AC s | gtopt wall s |"
    )
    print("|---|---|---|---|---|---|---|---|---|---|---|---|")
    for n, q, nb, nl, ng, dv, da, sg, sp, it, ql, sec, wall in rows:
        print(
            f"| {n} | {'on' if q else 'off'} | {nb} | {nl} | {ng} | {dv:.1e} "
            f"| {da:.1e} | {sg:.6f} / {sp:.6f} | {it} | {ql} | {sec:.4f} "
            f"| {wall:.2f} |"
        )


if __name__ == "__main__":
    main()
