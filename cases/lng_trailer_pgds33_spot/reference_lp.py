"""Independent scipy/HiGHS LP of the lng_trailer_pgds33 case.

Written from the equations of README.md (not from gtopt): per 30-min
stage t (duration h = 0.5),

    electric: sum(gen at bus) - sum(lines out) + sum(lines in) + shed = load
              |line flow| <= 10 MW while the line is active, else 0
    gas:      supply + 0.6 regas + pipes in - pipes out + comp in - comp out
              + gas shed = gas load + 0.28 gen(DGs at the node)
              0 <= pipe arc flow <= fmax (one arc each way), 0 <= comp flow <= fmax (when active)
    LNG:      v_t = v_{t-1} + V_cargo * spot_t - h * regas_t,  0 <= v_t <= vmax
              0 <= spot_t <= slots_t,  sum_{t,stations} spot_t <= 4
    min  sum_t h (sum_d fcost_d shed_dt + fail_cost * sum_n gas_shed_nt)

It reads the case JSON only for the data (topology, bounds, schedules).

    python reference_lp.py [expected.json]
"""

import json
import sys
from pathlib import Path

import numpy as np
from scipy.optimize import linprog
from scipy.sparse import lil_matrix

HERE = Path(__file__).resolve().parent


def _sched(v: object, t: int) -> float:
    if isinstance(v, list):
        return float(v[t])
    return float(v)  # type: ignore[arg-type]


def _active(e: dict, t: int) -> bool:
    a = e.get("active", 1)
    return bool(a[t]) if isinstance(a, list) else bool(a)


def solve(case: dict) -> dict[str, float]:
    sysd = case["system"]
    T = len(case["simulation"]["stage_array"])
    h = case["simulation"]["block_array"][0]["duration"]
    buses = [b["name"] for b in sysd["bus_array"]]
    gnodes = [g["name"] for g in sysd["gas_node_array"]]
    dem = sysd["demand_array"]
    gens = sysd["generator_array"]
    lines = sysd["line_array"]
    gdem = sysd["gas_demand_array"]
    pipes = sysd["gas_pipe_array"]
    comps = sysd["gas_compressor_array"]
    sups = sysd["gas_supply_array"]
    gts = {g["generator"]: g for g in sysd["gas_turbine_array"]}
    lngs = sysd["lng_terminal_array"]
    fleet = sysd["decision_variable_array"][0]["initial_value"]

    idx: dict[tuple, int] = {}
    lb: list[float] = []
    ub: list[float] = []
    cost: list[float] = []

    def var(key: tuple, lo: float, hi: float, c: float = 0.0) -> int:
        idx[key] = len(lb)
        lb.append(lo)
        ub.append(hi)
        cost.append(c)
        return idx[key]

    for t in range(T):
        for d in dem:
            var(("shed", d["name"], t), 0.0, d["lmax"], h * d["fcost"])
        for g in gens:
            var(("gen", g["name"], t), 0.0, g["capacity"])
        for ln in lines:
            cap = ln["tmax_ab"] if _active(ln, t) else 0.0
            var(("line", ln["name"], t), -cap, cap)
        for gd in gdem:
            var(("gshed", gd["name"], t), 0.0, gd["load"], h * gd["fail_cost"])
        for p in pipes:
            cap = p["fmax"] if _active(p, t) else 0.0
            var(("pipe", p["name"], t), 0.0, cap)
        for c in comps:
            cap = c["fmax"] if _active(c, t) else 0.0
            var(("comp", c["name"], t), 0.0, cap)
        for s in sups:
            hi = s["fmax"] if _active(s, t) else 0.0
            var(("sup", s["name"], t), 0.0, hi)
        for k in lngs:
            var(("regas", k["name"], t), 0.0, k["sendout_max"])
            var(("spot", k["name"], t), 0.0, _sched(k["spot_cargo_max"], t))
            var(("vol", k["name"], t), k["emin"], k["emax"])

    n = len(lb)
    rows_eq: list[tuple[dict[int, float], float]] = []
    for t in range(T):
        for b in buses:
            r: dict[int, float] = {}
            rhs = 0.0
            for d in dem:
                if d["bus"] == b:
                    r[idx[("shed", d["name"], t)]] = 1.0
                    rhs += d["lmax"]
            for g in gens:
                if g["bus"] == b:
                    r[idx[("gen", g["name"], t)]] = 1.0
            for ln in lines:
                j = idx[("line", ln["name"], t)]
                if ln["bus_a"] == b:
                    r[j] = r.get(j, 0.0) - 1.0
                if ln["bus_b"] == b:
                    r[j] = r.get(j, 0.0) + 1.0
            rows_eq.append((r, rhs))
        for gn in gnodes:
            r = {}
            rhs = 0.0
            for gd in gdem:
                if gd["gas_node"] == gn:
                    r[idx[("gshed", gd["name"], t)]] = 1.0
                    rhs += gd["load"]
            for g in gens:
                gt = gts.get(g["name"])
                if gt and gt["gas_node"] == gn:
                    r[idx[("gen", g["name"], t)]] = -gt["heat_rate"]
            for p in pipes:
                j = idx[("pipe", p["name"], t)]
                if p["gas_node_a"] == gn:
                    r[j] = r.get(j, 0.0) - 1.0
                if p["gas_node_b"] == gn:
                    r[j] = r.get(j, 0.0) + 1.0
            for c in comps:
                j = idx[("comp", c["name"], t)]
                if c["gas_node_in"] == gn:
                    r[j] = r.get(j, 0.0) - 1.0
                if c["gas_node_out"] == gn:
                    r[j] = r.get(j, 0.0) + 1.0
            for s in sups:
                if s["gas_node"] == gn:
                    r[idx[("sup", s["name"], t)]] = 1.0
            for k in lngs:
                if k["gas_node"] == gn:
                    r[idx[("regas", k["name"], t)]] = k["regas_factor"]
            rows_eq.append((r, rhs))
        for k in lngs:
            r = {
                idx[("vol", k["name"], t)]: 1.0,
                idx[("spot", k["name"], t)]: -k["spot_cargo_volume"],
                idx[("regas", k["name"], t)]: h,
            }
            if t == 0:
                rhs = k["eini"]
            else:
                r[idx[("vol", k["name"], t - 1)]] = -1.0
                rhs = 0.0
            rows_eq.append((r, rhs))

    a_eq = lil_matrix((len(rows_eq), n))
    b_eq = np.zeros(len(rows_eq))
    for i, (r, rhs) in enumerate(rows_eq):
        for j, v in r.items():
            a_eq[i, j] = v
        b_eq[i] = rhs
    a_ub = lil_matrix((1, n))
    for t in range(T):
        for k in lngs:
            a_ub[0, idx[("spot", k["name"], t)]] = 1.0
    res = linprog(
        np.array(cost),
        A_ub=a_ub.tocsr(),
        b_ub=[fleet],
        A_eq=a_eq.tocsr(),
        b_eq=b_eq,
        bounds=list(zip(lb, ub, strict=True)),
        method="highs",
    )
    if res.status != 0:
        raise RuntimeError(res.message)
    x = res.x
    out = {"objective": float(res.fun)}
    out["elec_shed_mwh"] = float(
        sum(h * x[j] for k, j in idx.items() if k[0] == "shed")
    )
    out["gas_shed_km3"] = float(
        sum(h * x[j] for k, j in idx.items() if k[0] == "gshed")
    )
    for k, j in idx.items():
        if k[0] in ("shed", "gshed", "spot", "comp", "pipe") and abs(x[j]) > 1e-9:
            out[f"{k[0]}|{k[1]}|{k[2] + 1}"] = float(x[j])
    out["trailers_used"] = float(sum(x[j] for k, j in idx.items() if k[0] == "spot"))
    return out


def main() -> None:
    case = json.loads((HERE / "lng_trailer_pgds33_spot.json").read_text(encoding="utf-8"))
    r = solve(case)
    print({k: round(v, 6) for k, v in r.items() if "|" not in k})
    if len(sys.argv) > 1:
        expected = {
            "lng_trailer_pgds33_spot": {
                "description": "restoration LP, trailers as spot cargoes (reference_lp.py)",
                "objective": r["objective"],
                "rtol": 1e-6,
                "checks": [
                    {
                        "file": file,
                        "uid": uid,
                        "stages": list(range(1, 29)),
                        "sum": sum(
                            r.get(f"{kind}|{name}|{t}", 0.0) for t in range(1, 29)
                        ),
                        "atol": 1e-5,
                    }
                    # unique by topology: these loads sit in islands whose
                    # only supply is fixed by the repair times
                    for file, uid, kind, name in (
                        ("GasDemand/fail_sol", 2, "gshed", "gd2"),
                        ("GasDemand/fail_sol", 16, "gshed", "gd16"),
                        ("Demand/fail_sol", 2, "shed", "d2"),
                    )
                ],
            }
        }
        with open(sys.argv[1], "w", encoding="utf-8") as fh:
            json.dump(expected, fh, indent=2)
            fh.write("\n")


if __name__ == "__main__":
    main()
