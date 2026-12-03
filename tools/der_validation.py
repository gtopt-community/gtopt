#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Literature validation of the DER / LinDistFlow layer on Baran–Wu.

Reproduces published results on the IEEE 33-bus Baran–Wu feeder
(pandapower ``case33bw``) with gtopt's LinDistFlow model and with an AC
power flow (pandapower) of the same injections:

* base case: active losses 202.67 kW, minimum voltage 0.9131 p.u. at
  bus 18 (Baran & Wu 1989, as tabulated by Saxena et al. 2024);
* three fixed DGs at unity power factor and at 0.866 (P + Q injection,
  the inverter Q-capability effect), rows of Table 4 of Saxena, Pandit,
  Srivastava, "Multi-objective DG placement in radial distribution
  systems using the IbI logic algorithm", Front. Energy Res. 2024,
  doi:10.3389/fenrg.2024.1453715 (which tabulates the cited methods);
* hosting capacity of the feeder (gtopt LP, per-bus PV candidates,
  0.95–1.05 p.u.) at minimum load, checked with AC.

Usage: ``der_validation.py --gtopt PATH --out DIR``; prints the
paper-vs-gtopt table (Markdown) and writes ``DIR/validation.json``.
"""

from __future__ import annotations

import argparse
import json
import math
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any

#: (label, source, buses 1-based, MW, pf, published loss kW, published Vmin)
DG_ROWS: list[tuple[str, str, list[int], list[float], float, float, float]] = [
    (
        "3 DG upf, LSF",
        "Hung et al.",
        [18, 33, 25],
        [0.72, 0.81, 0.9],
        1.0,
        85.07,
        0.9690,
    ),
    (
        "3 DG upf, KH",
        "Sultana et al.",
        [13, 25, 30],
        [0.8107, 0.8368, 0.841],
        1.0,
        75.412,
        0.9610,
    ),
    (
        "3 DG upf, ILA",
        "Saxena et al.",
        [13, 24, 30],
        [0.841, 0.999, 0.97],
        1.0,
        71.89,
        0.9655,
    ),
    (
        "3 DG pf 0.866, KH",
        "Sultana et al.",
        [13, 24, 30],
        [0.853, 0.9, 0.899],
        0.866,
        19.578,
        0.9816,
    ),
    (
        "3 DG pf 0.866, ILA",
        "Saxena et al.",
        [13, 24, 30],
        [0.679, 0.756, 1.168],
        0.866,
        14.49,
        0.9922,
    ),
]


def net33() -> Any:
    import pandapower.networks as pn

    return pn.case33bw()


def ac_run(
    dgs: list[tuple[int, float, float]], load_scale: float = 1.0
) -> dict[str, float]:
    """pandapower AC power flow; *dgs* = (bus 0-based, P MW, Q Mvar)."""
    import pandapower as pp

    net = net33()
    net.load["p_mw"] *= load_scale
    net.load["q_mvar"] *= load_scale
    for b, p, q in dgs:
        pp.create_sgen(net, b, p_mw=p, q_mvar=q)
    pp.runpp(net)
    vm = net.res_bus.vm_pu
    return {
        "loss_kw": float(net.res_line.pl_mw.sum() * 1000.0),
        "vmin": float(vm.min()),
        "vmin_bus": int(vm.idxmin()) + 1,
        "vmax": float(vm.max()),
    }


def gtopt_case(
    dgs: list[tuple[int, float, float]],
    *,
    load_scale: float = 1.0,
    hosting: bool = False,
) -> dict[str, Any]:
    """case33bw as a gtopt LinDistFlow case (one block)."""
    net = net33()
    vkv = float(net.bus.vn_kv.iloc[0])
    buses: list[dict[str, Any]] = [
        {
            "uid": 1,
            "name": "src",
            "voltage": vkv,
            "reference_theta": 0.0,
            "reference_voltage": 1.0,
        },
    ]
    for i in range(len(net.bus)):
        buses.append(
            {
                "uid": i + 2,
                "name": f"b{i + 1}",
                "voltage": vkv,
                "vmin_pu": 0.5 if not hosting else 0.9,
                "vmax_pu": 1.5 if not hosting else 1.05,
            }
        )
    lines: list[dict[str, Any]] = [
        {
            "uid": 1,
            "name": "tie",
            "bus_a": "src",
            "bus_b": "b1",
            "voltage": vkv,
            "resistance": 0.0,
            "reactance": 1e-6,
            "tmax_ab": 1000.0,
            "tmax_ba": 1000.0,
        },
    ]
    for k, ln in net.line.iterrows():
        lines.append(
            {
                "uid": int(k) + 2,
                "name": f"l{int(k) + 1}",
                "bus_a": f"b{int(ln.from_bus) + 1}",
                "bus_b": f"b{int(ln.to_bus) + 1}",
                "voltage": vkv,
                "resistance": round(float(ln.r_ohm_per_km * ln.length_km), 9),
                "reactance": round(float(ln.x_ohm_per_km * ln.length_km), 9),
                "loss_envelope": 15.0,
                "tmax_ab": 1000.0,
                "tmax_ba": 1000.0,
            }
        )
    # the 5 normally-open tie switches of case33bw are out of service
    lines = [
        ln
        for ln in lines
        if ln["uid"] == 1 or bool(net.line.in_service.iloc[ln["uid"] - 2])
    ]
    dems = []
    for k, ld in net.load.iterrows():
        p = float(ld.p_mw) * load_scale
        q = float(ld.q_mvar) * load_scale
        if p <= 0.0:
            continue
        dems.append(
            {
                "uid": int(k) + 1,
                "name": f"d{int(k) + 1}",
                "bus": f"b{int(ld.bus) + 1}",
                "lmax": round(p, 9),
                "power_factor": round(p / math.hypot(p, q), 9),
                "forced": True,
            }
        )
    gens: list[dict[str, Any]] = [
        {
            "uid": 1,
            "name": "source",
            "bus": "src",
            "gcost": 50.0,
            "pmin": -100.0,
            "pmax": 100.0,
            "qmin": -100.0,
            "qmax": 100.0,
        },
    ]
    for j, (b, p, q) in enumerate(dgs):
        gens.append(
            {
                "uid": j + 2,
                "name": f"dg{j + 1}",
                "bus": f"b{b + 1}",
                "gcost": 0.0,
                "pmin": p,
                "pmax": p,
                "qmin": q,
                "qmax": q,
            }
        )
    if hosting:  # zero-cost PV candidates at every load bus, 0.1 MW roofs x 20
        for i in range(1, len(net.bus)):
            u = len(gens) + 1
            gens.append(
                {
                    "uid": u,
                    "name": f"pv{i + 1}",
                    "bus": f"b{i + 1}",
                    "gcost": 0.0,
                    "capacity": 0.0,
                    "expcap": 2.0,
                    "expmod": 1,
                    "annual_capcost": 1e-3,
                    "type": "pv",
                }
            )
    if hosting:  # reverse flow: a Generator cannot go below 0
        dems.append(
            {
                "uid": 1000,
                "name": "export_sink",
                "bus": "src",
                "type": "export",
                "lmax": 100.0,
                "sink_price": 49.95,
            }
        )
    sysd: dict[str, Any] = {
        "name": "case33bw",
        "bus_array": buses,
        "line_array": lines,
        "demand_array": dems,
        "generator_array": gens,
    }
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "demand_fail_cost": 1000.0,
                "scale_objective": 1,
                "network_model": "lindistflow",
                "loss_segments": 16,
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1}],
        },
        "system": sysd,
    }


def _col(out: Path, cls: str, fld: str) -> dict[int, float]:
    path = out / cls / f"{fld}_sol_s0_p0.csv"
    vals: dict[int, float] = {}
    if not path.exists():
        path = out / cls / f"{fld}_sol.csv"
    for row in path.read_text().splitlines()[1:]:
        parts = row.split(",")
        vals[int(float(parts[-2]))] = float(parts[-1])
    return vals


def gtopt_run(gtopt: str, case: dict[str, Any], d: Path) -> dict[str, Any]:
    d.mkdir(parents=True, exist_ok=True)
    (d / "case.json").write_text(json.dumps(case, indent=1))
    runq = shutil.which("runq")
    wrap = [runq, "--"] if runq else ["nice", "-n", "10"]
    r = subprocess.run(
        [*wrap, gtopt, str(d / "case.json"), "-d", str(d / "out")],
        check=False,
        capture_output=True,
        text=True,
    )
    if r.returncode:
        raise RuntimeError(r.stderr[-800:])
    out = d / "out"
    sysd = case["system"]
    gen = _col(out, "Generator", "generation")
    served = _col(out, "Demand", "load")
    load = sum(served.values())
    inj = sum(gen.values())
    vsq = _col(out, "Bus", "vsq")
    names = {b["uid"]: b["name"] for b in sysd["bus_array"]}
    v = {names[u]: math.sqrt(max(w, 0.0)) for u, w in vsq.items() if u != 1}
    worst = min(v, key=lambda k: v[k])
    res: dict[str, Any] = {
        "loss_kw": (inj - load) * 1000.0,
        "vmin": v[worst],
        "vmin_bus": int(worst[1:]),
        "vmax": max(v.values()),
        "gen": gen,
    }
    if (out / "Generator" / "capainst_sol_s0_p0.csv").exists() or (
        out / "Generator" / "capainst_sol.csv"
    ).exists():
        res["capainst"] = _col(out, "Generator", "capainst")
    return res


def main() -> int:
    ap = argparse.ArgumentParser(
        description=(__doc__ or "").split("\n\n", maxsplit=1)[0]
    )
    ap.add_argument("--gtopt", required=True)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()
    rows: list[dict[str, Any]] = []
    cases: list[tuple[Any, ...]] = [
        ("base case", "Baran & Wu", [], [], 1.0, 202.67, 0.9131)
    ] + DG_ROWS
    for label, src, bb, mw, pf, ploss, pvmin in cases:
        q = math.tan(math.acos(pf)) if pf < 1.0 else 0.0
        dgs = [(b - 1, p, p * q) for b, p in zip(bb, mw, strict=True)]
        ac = ac_run(dgs)
        g = gtopt_run(args.gtopt, gtopt_case(dgs), args.out / label.replace(" ", "_"))
        rows.append(
            {
                "case": label,
                "source": src,
                "paper_loss_kw": ploss,
                "paper_vmin": pvmin,
                "ac": ac,
                "gtopt": {k: v for k, v in g.items() if k != "gen"},
            }
        )
    # hosting capacity at 50 % load (midday PV, light load): gtopt LP
    # with zero-cost PV candidates; AC of the result
    hc = gtopt_run(
        args.gtopt, gtopt_case([], load_scale=0.5, hosting=True), args.out / "hosting"
    )
    # installed = dispatched: a positive capacity cost keeps the LP from
    # building PV it would curtail
    built = {u: c for u, c in hc["gen"].items() if u > 1 and c > 1e-6}
    net = gtopt_case([], hosting=True)["system"]["generator_array"]
    bus_of = {g["uid"]: int(g["bus"][1:]) - 1 for g in net if g["bus"] != "src"}
    hc_ac = ac_run([(bus_of[u], c, 0.0) for u, c in built.items()], 0.5)
    rows.append(
        {
            "case": "hosting capacity (50 % load)",
            "source": "-",
            "paper_loss_kw": None,
            "paper_vmin": None,
            "ac": hc_ac,
            "gtopt": {
                "hc_mw": sum(built.values()),
                "vmax": hc["vmax"],
                "loss_kw": hc["loss_kw"],
                "vmin": hc["vmin"],
                "vmin_bus": hc["vmin_bus"],
            },
        }
    )
    (args.out / "validation.json").write_text(json.dumps(rows, indent=1))
    print("| case | source | loss kW paper / AC / gtopt | Vmin paper / AC / gtopt |")
    print("|---|---|---|---|")
    for r in rows:
        pl = r["paper_loss_kw"]
        pv = r["paper_vmin"]
        print(
            f"| {r['case']} | {r['source']} "
            f"| {pl if pl is not None else '-'} / {r['ac']['loss_kw']:.2f} / "
            f"{r['gtopt']['loss_kw']:.2f} "
            f"| {pv if pv is not None else '-'} / {r['ac']['vmin']:.4f} "
            f"(b{r['ac']['vmin_bus']}) / {r['gtopt']['vmin']:.4f} "
            f"(b{r['gtopt']['vmin_bus']}) |"
        )
    print("hosting:", json.dumps(rows[-1]["gtopt"]), "AC vmax", round(hc_ac["vmax"], 4))
    return 0


if __name__ == "__main__":
    sys.exit(main())
