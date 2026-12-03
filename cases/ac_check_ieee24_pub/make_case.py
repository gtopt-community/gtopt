#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build the IEEE 24-bus (RTS, 8550 MW) AC-TEP case as gtopt JSON.

Downloads the MATPOWER-form AC-TEP data distributed by
github.com/EdgarMorquecho/STNEP (case24IEEE_P_Glo_cost_r.m: dispatchable
generation, the instance of the UNESP AC-TEP literature) at a pinned
commit and converts it; the data is not redistributed here.

- the 38 existing branches with their charging (b) and ratings;
- every one of the 41 candidate corridors gets `--circuits` (default 3)
  separate integer circuits, so parallel circuits add admittance;
  investment cost per circuit in 10^6 US$ (annual_capcost = cost /
  rating over one 8760 h block);
- generators at cost 0 (redispatch free), the bus 14 synchronous
  condenser and the bus 6 reactor kept; the file's fictitious reactive
  compensators (buses 3 and 9 at +-9999 Mvar and the +1000 / -100 Mvar
  pairs) are left out: reactive support comes from the AC check.

usage: python make_case.py [--circuits N]  -> ac_check_ieee24_pub.json
"""

import argparse
import json
import re
import urllib.request
from pathlib import Path

URL = (
    "https://raw.githubusercontent.com/EdgarMorquecho/STNEP/"
    "8626a719807f8b70be9d1bb6af34a245c43a200a/STNEP/case24IEEE_P_Glo_cost_r.m"
)


def matrix(text: str, name: str) -> list[list[float]]:
    """Rows of `mpc.<name> = [ ... ];` (comments stripped)."""
    m = re.search(rf"mpc\.{name}\s*=\s*\[(.*?)\];", text, re.DOTALL)
    if m is None:
        raise ValueError(f"no mpc.{name}")
    rows = []
    for raw in m.group(1).splitlines():
        line = raw.split("%")[0].strip().rstrip(";")
        if line:
            rows.append([float(v) for v in line.split()])
    return rows


def line(uid, name, a, b, kv, row, **extra):
    """One circuit from a MATPOWER branch row (p.u. on 100 MVA)."""
    zb = kv * kv / 100.0
    out = {
        "uid": uid,
        "name": name,
        "bus_a": a,
        "bus_b": b,
        "voltage": kv,
        "resistance": round(row[2] * zb, 6),
        "reactance": round(row[3] * zb, 6),
        "tmax_ab": row[5],
        "tmax_ba": row[5],
        "smax": row[5],
        **extra,
    }
    if row[4] != 0.0:
        out["shunt_q"] = round(row[4] * 100.0, 4)
    return out


def build(text: str, circuits: int) -> dict:
    """The planning JSON from the MATPOWER text."""
    bus = matrix(text, "bus")
    kv = {int(r[0]): r[9] for r in bus}
    lines = [
        line(
            k + 1,
            f"e{int(r[0])}_{int(r[1])}_{k + 1}",
            int(r[0]),
            int(r[1]),
            kv[int(r[0])],
            r,
            capacity=r[5],
        )
        for k, r in enumerate(matrix(text, "branch"))
    ]
    for r in matrix(text, "ne_branch"):
        a, b, cost = int(r[0]), int(r[1]), r[13]
        for n in range(1, circuits + 1):
            lines.append(
                line(
                    len(lines) + 1,
                    f"c{a}_{b}_{n}",
                    a,
                    b,
                    kv[a],
                    r,
                    capacity=0,
                    expcap=r[5],
                    expmod=1,
                    integer_expmod=True,
                    annual_capcost=round(cost / r[5], 9),
                )
            )
    gens = []
    for r in matrix(text, "gen"):
        b, qmax, qmin, vg, pmax = int(r[0]), r[3], r[4], r[5], r[8]
        fictitious = abs(qmax) >= 9999 or abs(qmin) >= 9999 or pmax == 1000
        fictitious = fictitious or (pmax == 0 and qmax == 0 and qmin == -100)
        if fictitious:
            continue
        gens.append(
            {
                "uid": len(gens) + 1,
                "name": f"g{b}_{len(gens) + 1}",
                "bus": b,
                "gcost": 0,
                "pmin": 0,
                "pmax": pmax,
                "vset": vg,
                "qmin": qmin,
                "qmax": qmax,
            }
        )
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "line_losses_mode": "none",
                # unbuilt candidates must not tie angles (the published
                # DC / AC TEP models); the gtopt default is the plain KVL
                "candidate_line_kvl_disjunctive": True,
                "scale_objective": 1,
                "demand_fail_cost": 1e6,
                "ac_check": "report",
                "ac_check_blocks": "all",
            },
        },
        "simulation": {
            "annual_discount_rate": 0.0,
            "block_array": [{"uid": 1, "duration": 8760}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "ac_check_ieee24_pub",
            "bus_array": [
                {
                    "uid": int(r[0]),
                    "name": f"b{int(r[0])}",
                    "voltage": r[9],
                    "vmin_pu": r[12],
                    "vmax_pu": r[11],
                    **({"reference_theta": 0} if int(r[1]) == 3 else {}),
                }
                for r in bus
            ],
            "generator_array": gens,
            "demand_array": [
                {
                    "uid": int(r[0]),
                    "name": f"d{int(r[0])}",
                    "bus": int(r[0]),
                    "lmax": [[r[2]]],
                    "qload": [[r[3]]],
                }
                for r in bus
                if r[2] > 0
            ],
            "line_array": lines,
        },
    }


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--circuits", type=int, default=3)
    args = ap.parse_args()
    with urllib.request.urlopen(URL, timeout=60) as resp:
        text = resp.read().decode("utf-8")
    out = Path(__file__).with_name("ac_check_ieee24_pub.json")
    case = build(text, args.circuits)
    out.write_text(json.dumps(case, indent=1) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
