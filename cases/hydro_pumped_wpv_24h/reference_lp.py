"""Independent scipy/HiGHS model of the hydro_pumped_wpv_24h variants.

Written from the equations in README.md, not from gtopt:

    min  P - V
    s.t. r_t = L_t - W_t - S_t - sum_u rho_u q_ut + k p_t      (residual)
         V <= r_t <= P,  0 <= r_t <= grid capacity
         v_jt = v_j,t-1 + 0.0036 (in_jt - out_jt),  v_j,24 = v_j,0
         0 <= q_ut <= pmax_u / rho_u,  0 <= p_t <= pump_mw / k
    forbidden zones (MIP): q-space form of g <= lo + (pmax-lo) y,
         g >= hi y, y_{k+1} <= y_k; A4 mode m: g <= pmax (1-m),
         k p <= pump_mw m.

    python reference_lp.py [expected.json]

prints the optimum of every variant and (with a path) writes the
``expected.json`` of ``add_expected_values_case``.
"""

import json
import sys

import model
import numpy as np
from scipy.optimize import Bounds, LinearConstraint, milp

T = 24


def solve(day: str, pump: bool, zones: bool) -> dict[str, float]:
    plants = model.plants()
    units = model.units()
    prof = model.profiles(day)
    pump_units = [u for u in units if u.pump_mw > 0.0] if pump else []

    # column layout
    cols: dict[str, int] = {}

    def col(key: str) -> int:
        cols.setdefault(key, len(cols))
        return cols[key]

    for u in units:
        for t in range(T):
            col(f"q|{u.name}|{t}")
    for u in pump_units:
        for t in range(T):
            col(f"p|{u.name}|{t}")
    for p in model.CASCADE:
        for t in range(T):
            col(f"v|{p}|{t}")
    col("P")
    col("V")
    integer_keys = []
    if zones:
        for u in units:
            for z in range(len(u.zones_mw)):
                for t in range(T):
                    integer_keys.append(col(f"y|{u.name}|{z}|{t}"))
        for u in pump_units:
            for t in range(T):
                integer_keys.append(col(f"m|{u.name}|{t}"))

    n = len(cols)
    lb = np.zeros(n)
    ub = np.full(n, np.inf)
    rows: list[np.ndarray] = []
    rlo: list[float] = []
    rhi: list[float] = []

    def add(coef: dict[int, float], lo: float, hi: float) -> None:
        r = np.zeros(n)
        for j, c in coef.items():
            r[j] += c
        rows.append(r)
        rlo.append(lo)
        rhi.append(hi)

    kmw = {u.name: plants[u.plant].rho / model.PUMP_EFFICIENCY for u in pump_units}
    for u in units:
        for t in range(T):
            ub[cols[f"q|{u.name}|{t}"]] = u.pmax_mw / plants[u.plant].rho
    for u in pump_units:
        for t in range(T):
            ub[cols[f"p|{u.name}|{t}"]] = u.pump_mw / kmw[u.name]
    for p in model.CASCADE:
        for t in range(T):
            ub[cols[f"v|{p}|{t}"]] = plants[p].volume_hm3
    ub[cols["P"]] = ub[cols["V"]] = model.GRID_CAPACITY
    for j in integer_keys:
        ub[j] = 1.0

    for t in range(T):
        net = prof["load"][t] - prof["wind"][t] - prof["pv"][t]
        resid: dict[int, float] = {}
        for u in units:
            resid[cols[f"q|{u.name}|{t}"]] = -plants[u.plant].rho
        for u in pump_units:
            resid[cols[f"p|{u.name}|{t}"]] = kmw[u.name]
        # 0 <= net + resid <= grid
        add(resid, -net, model.GRID_CAPACITY - net)
        add({**resid, cols["P"]: -1.0}, -np.inf, -net)  # r - P <= 0
        add({**resid, cols["V"]: -1.0}, -net, np.inf)  # r - V >= 0

    for i, p in enumerate(model.CASCADE):
        v0 = plants[p].volume_hm3 / 2.0
        for t in range(T):
            coef = {cols[f"v|{p}|{t}"]: 1.0}
            if t > 0:
                coef[cols[f"v|{p}|{t - 1}"]] = -1.0
            rhs = v0 if t == 0 else 0.0
            inflow = model.INFLOW_A if p == "A" else 0.0
            rhs += model.FCR * inflow
            for u in units:
                qc = cols[f"q|{u.name}|{t}"]
                if u.plant == p:
                    coef[qc] = coef.get(qc, 0.0) + model.FCR
                elif i > 0 and u.plant == model.CASCADE[i - 1]:
                    coef[qc] = coef.get(qc, 0.0) - model.FCR
            for u in pump_units:
                pc = cols[f"p|{u.name}|{t}"]
                if u.plant == p:
                    coef[pc] = coef.get(pc, 0.0) - model.FCR
                elif model.CASCADE.index(u.plant) + 1 == i:
                    coef[pc] = coef.get(pc, 0.0) + model.FCR
            add(coef, rhs, rhs)
        add({cols[f"v|{p}|{T - 1}"]: 1.0}, v0, v0)  # cyclic close

    if zones:
        for u in units:
            rho = plants[u.plant].rho
            for t in range(T):
                q = cols[f"q|{u.name}|{t}"]
                for z, (lo, hi) in enumerate(u.zones_mw):
                    y = cols[f"y|{u.name}|{z}|{t}"]
                    add({q: rho, y: -(u.pmax_mw - lo)}, -np.inf, lo)
                    add({q: rho, y: -hi}, 0.0, np.inf)
                    if z > 0:
                        add(
                            {y: 1.0, cols[f"y|{u.name}|{z - 1}|{t}"]: -1.0},
                            -np.inf,
                            0.0,
                        )
        for u in pump_units:
            rho = plants[u.plant].rho
            for t in range(T):
                m = cols[f"m|{u.name}|{t}"]
                add({cols[f"q|{u.name}|{t}"]: rho, m: u.pmax_mw}, -np.inf, u.pmax_mw)
                add({cols[f"p|{u.name}|{t}"]: kmw[u.name], m: -u.pump_mw}, -np.inf, 0.0)

    c = np.zeros(n)
    c[cols["P"]] = 1.0
    c[cols["V"]] = -1.0
    integrality = np.zeros(n)
    integrality[integer_keys] = 1
    res = milp(
        c,
        constraints=LinearConstraint(np.array(rows), rlo, rhi),
        bounds=Bounds(lb, ub),
        integrality=integrality,
        options={"mip_rel_gap": 1e-9},
    )
    if res.status != 0:
        raise RuntimeError(f"reference solve failed: {res.message}")
    x = res.x
    hydro = sum(
        plants[u.plant].rho * x[cols[f"q|{u.name}|{t}"]]
        for u in units
        for t in range(T)
    )
    pumped = sum(
        kmw[u.name] * x[cols[f"p|{u.name}|{t}"]] for u in pump_units for t in range(T)
    )
    re_energy = sum(prof["wind"]) + sum(prof["pv"])
    return {
        "pvd_mw": float(res.fun),
        "hydro_mwh": float(hydro),
        "pump_mwh": float(pumped),
        "joint_output_mwh": float(hydro + re_energy),
    }


def main() -> None:
    expected = {}
    for name, (day, pump, zones) in model.VARIANTS.items():
        r = solve(day, pump, zones)
        print(name, {k: round(v, 4) for k, v in r.items()})
        checks = []
        if not pump:
            # without pumping the daily hydro energy is fixed by the
            # inflow, so the grid (residual) energy is unique
            prof = model.profiles(day)
            grid = sum(prof["load"]) - r["joint_output_mwh"]
            checks.append(
                {"file": "Generator/generation_sol", "uid": 1, "stage": 1, "sum": grid}
            )
        expected[name] = {
            "description": f"min residual peak-valley, {day} day",
            "objective": r["pvd_mw"],
            "checks": checks,
        }
    # unit D4 forbidden-zone demo: hand solution (make_case.build_fz_demo)
    for name, gen, obj in (
        ("fz_d4_3h", [56.0, 112.0, 100.0], 3280.0),
        ("fz_d4_3h_lp", [60.0, 120.0, 100.0], 2800.0),
    ):
        expected[name] = {
            "description": "D4 alone, loads 60/120/100 MW, zones (56,64) (112,136)",
            "objective": obj,
            "checks": [
                {
                    "file": "Generator/generation_sol",
                    "uid": 2,
                    "stage": s + 1,
                    "value": g,
                }
                for s, g in enumerate(gen)
            ],
        }
    if len(sys.argv) > 1:
        with open(sys.argv[1], "w", encoding="utf-8") as fh:
            json.dump(expected, fh, indent=2)
            fh.write("\n")


if __name__ == "__main__":
    main()
