#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build the IEEE 300-bus LMP validation case (gtopt + AC-OPF reference input).

Replicates the setting of Eldridge, O'Neill and Castillo (FERC staff
paper, 2016, https://www.osti.gov/servlets/purl/1340633, and TPWRS
33(4):3779-3788, 2018, doi:10.1109/TPWRS.2017.2776081): MATPOWER
`case300` (no line ratings: uncongested), one snapshot, LMPs of DC
dispatch models compared with the AC-OPF LMPs.

Downloads `case300.m` from MATPOWER 8.0 (github.com/MATPOWER/matpower,
data/) into a cache directory (not redistributed) and writes, in the
output directory,

- `ac_lmp_ieee300.json`: the gtopt case (one 1-hour block);
- `case300_lmp.m`: the same network for the AC-OPF reference
  (`acopf_reference.jl`, PowerModels + Ipopt).

Both share two edits that keep the models identical:

- the quadratic costs become K-segment convex piecewise-linear costs
  (`--segments`, MATPOWER gencost model 1 for the AC-OPF; gtopt units
  split into K sub-units at the segment slopes);
- bus shunt conductances GS become constant-power load (GS MW at
  1 p.u.), since gtopt buses carry only a reactive shunt;

loads with PD < 0 are fixed injections (a gtopt PQ unit with
pmin = pmax = -PD and Q = -QD).  The branches have no rating; their
gtopt `tmax` (which only sizes the loss segments / tangents) is
5 x |f| + 200 MW of the DC power flow at the MATPOWER dispatch, so no
flow limit binds.

usage: python make_case.py [--segments 20] [--out-dir .]
"""

import argparse
import json
import re
import urllib.request
from pathlib import Path

import numpy as np

HERE = Path(__file__).parent
URL = "https://raw.githubusercontent.com/MATPOWER/matpower/8.0/data/case300.m"


def fetch(cache: Path) -> str:
    cache.mkdir(parents=True, exist_ok=True)
    path = cache / "case300.m"
    if not path.exists():
        with urllib.request.urlopen(URL, timeout=120) as resp:
            path.write_bytes(resp.read())
    return path.read_text(encoding="utf-8")


def matrix(text: str, name: str) -> list[list[float]]:
    m = re.search(rf"mpc\.{name}\s*=\s*\[(.*?)\];", text, re.DOTALL)
    if m is None:
        raise ValueError(f"mpc.{name} not found")
    rows = []
    for line in m.group(1).split("\n"):
        line = line.split("%")[0].strip().rstrip(";")
        if line:
            rows.append([float(x) for x in line.split()])
    return rows


def base_mva(text: str) -> float:
    m = re.search(r"mpc\.baseMVA\s*=\s*([0-9.eE+-]+)", text)
    if m is None:
        raise ValueError("mpc.baseMVA not found")
    return float(m.group(1))


def segments(cost: list[float], pmax: float, k: int) -> list[tuple[float, float]]:
    """(width MW, slope $/MWh) of the K-segment chord of c2 p^2 + c1 p."""
    ncost = int(cost[3])
    coef = cost[4 : 4 + ncost]
    c2, c1 = (coef[0], coef[1]) if ncost == 3 else (0.0, coef[0])
    w = pmax / k
    return [(w, c1 + c2 * w * (2 * j + 1)) for j in range(k)]


def dc_flows(
    bus: list[list[float]], gen: list[list[float]], br: list[list[float]]
) -> list[float]:
    """|f| [MW] of each branch in the DC power flow at the MATPOWER PG."""
    idx = {int(b[0]): i for i, b in enumerate(bus)}
    nb = len(bus)
    p = np.zeros(nb)
    for b in bus:
        p[idx[int(b[0])]] -= b[2]
    for g in gen:
        if g[7] > 0:
            p[idx[int(g[0])]] += g[1]
    slack = next(i for i, b in enumerate(bus) if int(b[1]) == 3)
    bmat = np.zeros((nb, nb))
    on = [r for r in br if r[10] > 0]
    for r in on:
        f, t = idx[int(r[0])], idx[int(r[1])]
        y = 1.0 / (r[3] * (r[8] if r[8] else 1.0))
        bmat[f, f] += y
        bmat[t, t] += y
        bmat[f, t] -= y
        bmat[t, f] -= y
    keep = [i for i in range(nb) if i != slack]
    theta = np.zeros(nb)
    theta[keep] = np.linalg.solve(bmat[np.ix_(keep, keep)], p[keep])
    out = []
    for r in br:
        if r[10] <= 0:
            out.append(0.0)
            continue
        f, t = idx[int(r[0])], idx[int(r[1])]
        # |f| of the whole ratio: case300 has negative-reactance branches
        out.append(abs((theta[f] - theta[t]) / (r[3] * (r[8] if r[8] else 1.0))))
    return out


def fmt_rows(rows: list[list[float]]) -> str:
    return "\n".join("\t" + "\t".join(f"{v:.10g}" for v in r) + ";" for r in rows)


def build(text: str, k: int) -> tuple[dict, str]:
    base = base_mva(text)
    bus = matrix(text, "bus")
    gen = matrix(text, "gen")
    br = matrix(text, "branch")
    gc = matrix(text, "gencost")
    idx = {int(b[0]): i for i, b in enumerate(bus)}
    flows = dc_flows(bus, gen, br)
    # shared edit: GS -> constant P load
    for b in bus:
        b[2] += b[4]
        b[4] = 0.0

    buses, dems, units, lines = [], [], [], []
    for b in bus:
        n = int(b[0])
        e = {
            "uid": n,
            "name": f"b{n}",
            "voltage": b[9],
            "vmin_pu": b[12],
            "vmax_pu": b[11],
        }
        if int(b[1]) == 3:
            e["reference_theta"] = 0
        if b[5] != 0:
            e["shunt_q"] = b[5]
        buses.append(e)
        pd, qd = b[2], b[3]
        if pd > 0 or (pd == 0 and qd != 0):
            dems.append({"uid": n, "name": f"d{n}", "bus": n, "lmax": pd, "qload": qd})
        elif pd < 0:
            units.append(
                {
                    "uid": 100000 + n,
                    "name": f"inj{n}",
                    "bus": n,
                    "pmin": -pd,
                    "pmax": -pd,
                    "gcost": 0,
                    "qmin": -qd,
                    "qmax": -qd,
                }
            )
    pwl = []
    for g, (row, cost) in enumerate(zip(gen, gc)):
        if row[7] <= 0:
            continue
        n = int(row[0])
        pmax, qmin, qmax, vg = row[8], row[4], row[3], row[5]
        segs = segments(cost, pmax, k) if pmax > 0 else [(0.0, 0.0)]
        # the AC-OPF cost: MATPOWER model 1 through the same breakpoints
        pts, p, c = [0.0, 0.0], 0.0, 0.0
        for w, s in segs:
            p, c = p + w, c + w * s
            pts += [p, c]
        if pmax <= 0:
            pts = [0.0, 0.0, 1.0, 0.0]
        pwl.append([1, 0, 0, len(pts) // 2] + pts)
        for j, (w, s) in enumerate(segs):
            units.append(
                {
                    "uid": (g + 1) * 100 + j,
                    "name": f"g{g + 1}_{j}",
                    "bus": n,
                    "pmin": 0,
                    "pmax": round(w, 6),
                    "gcost": round(s, 6),
                    "vset": vg,
                    "qmin": qmin / len(segs),
                    "qmax": qmax / len(segs),
                }
            )
    for k_br, r in enumerate(br):
        if r[10] <= 0:
            continue
        f, t = int(r[0]), int(r[1])
        kv = bus[idx[f]][9]
        zb = kv * kv / base
        ln = {
            "uid": k_br + 1,
            "name": f"l{f}_{t}_{k_br + 1}",
            "bus_a": f,
            "bus_b": t,
            "voltage": kv,
            "resistance": r[2] * zb,
            "reactance": r[3] * zb,
            "tmax_ab": round(5 * flows[k_br] + 200, 1),
            "tmax_ba": round(5 * flows[k_br] + 200, 1),
        }
        if r[4] != 0:
            ln["shunt_q"] = r[4] * base
        if r[8] not in (0.0, 1.0):
            ln["tap_ratio"] = r[8]
        if r[9] != 0:
            ln["phase_shift_deg"] = r[9]
        lines.append(ln)
    case = {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "use_line_losses": True,
                "line_losses_mode": "tangent_signed_flow",
                "loss_segments": 12,
                "scale_objective": 1000,
                "demand_fail_cost": 10000,
                "ac_check": "off",
                "ac_check_blocks": "all",
            },
        },
        "simulation": {
            "annual_discount_rate": 0.0,
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "ac_lmp_ieee300",
            "bus_array": buses,
            "generator_array": units,
            "demand_array": dems,
            "line_array": lines,
        },
    }
    # the AC-OPF input: case300 with the same two edits
    out = re.sub(
        r"(mpc\.bus\s*=\s*\[)(.*?)(\];)",
        lambda m: m.group(1) + "\n" + fmt_rows(bus) + "\n" + m.group(3),
        text,
        flags=re.DOTALL,
    )
    out = re.sub(
        r"(mpc\.gencost\s*=\s*\[)(.*?)(\];)",
        lambda m: m.group(1) + "\n" + fmt_rows(pwl) + "\n" + m.group(3),
        out,
        flags=re.DOTALL,
    )
    return case, out


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--segments", type=int, default=20)
    ap.add_argument("--cache", type=Path, default=Path.home() / ".cache/gtopt/matpower")
    ap.add_argument("--out-dir", type=Path, default=HERE)
    args = ap.parse_args()
    case, mfile = build(fetch(args.cache), args.segments)
    args.out_dir.mkdir(parents=True, exist_ok=True)
    (args.out_dir / "ac_lmp_ieee300.json").write_text(
        json.dumps(case, indent=1) + "\n", encoding="utf-8"
    )
    (args.out_dir / "case300_lmp.m").write_text(mfile, encoding="utf-8")
    s = case["system"]
    print(
        f"{args.out_dir}: {len(s['bus_array'])} buses, {len(s['line_array'])} "
        f"branches, {len(s['generator_array'])} units"
    )


if __name__ == "__main__":
    main()
