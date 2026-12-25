# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""scipy-HiGHS mirror of the gilda-opts LP for the converter's subset.

Rebuilds the LP of gilda_opts ``grid_lp`` / ``demand_lp`` /
``local_source_lp`` / ``bess_lp`` (same columns, rows and costs,
including the grid ``power_tariff`` peak column and the bess
``efin_price`` terminal value) and solves it with scipy HiGHS.  It is the
parity target of the gtopt solves; its values for the gilda-opts example
cases equal the objectives gilda-opts itself reports (see
``GILDA_OPTS_OBJECTIVES`` in the tests).
"""

from __future__ import annotations

from typing import Any

import numpy as np
from scipy.optimize import linprog


def _sched(value: Any, nblocks: int, default: float) -> list[float]:
    if value is None:
        return [float(default)] * nblocks
    if isinstance(value, (int, float)):
        return [float(value)] * nblocks
    out = [float(v) for v in value][:nblocks]
    out.extend([float(default)] * (nblocks - len(out)))
    return out


def _flow(b: dict, key: str, fallback: str, default: float) -> float:
    value = float(b.get(key, -1.0))
    return value if value >= 0 else float(b.get(fallback, default))


class _LP:
    """Column / row collector with per-bus balance terms."""

    def __init__(self, bus_names: list[str], nblocks: int) -> None:
        self.c: list[float] = []
        self.bounds: list[tuple[float, float]] = []
        self.rows: list[tuple[dict[int, float], float, float]] = []
        self.balance = {name: [{} for _ in range(nblocks)] for name in bus_names}

    def col(self, lb: float, ub: float, cost: float = 0.0) -> int:
        self.c.append(cost)
        self.bounds.append((lb, ub))
        return len(self.c) - 1

    def row(self, coeffs: dict[int, float], lb: float, ub: float) -> None:
        self.rows.append((coeffs, lb, ub))

    def load(self, bus: str, bid: int, col: int, coeff: float = 1.0) -> None:
        self.balance[bus][bid][col] = coeff

    def solve(self) -> float:
        for per_block in self.balance.values():
            for terms in per_block:
                if terms:
                    self.row(terms, 0.0, 0.0)
        eq = [r for r in self.rows if r[1] == r[2]]
        ineq = [r for r in self.rows if r[1] != r[2]]
        n = len(self.c)

        def mat(rows: list[tuple[dict[int, float], float, float]]) -> np.ndarray:
            out = np.zeros((len(rows), n))
            for i, (coeffs, _, _) in enumerate(rows):
                for j, v in coeffs.items():
                    out[i, j] = v
            return out

        a_ub, b_ub = [], []
        for coeffs, lb, ub in ineq:
            if ub != np.inf:
                a_ub.append(coeffs)
                b_ub.append(ub)
            if lb != -np.inf:
                a_ub.append({j: -v for j, v in coeffs.items()})
                b_ub.append(-lb)
        res = linprog(
            self.c,
            A_eq=mat(eq) if eq else None,
            b_eq=[r[1] for r in eq] if eq else None,
            A_ub=mat([(r, 0.0, 0.0) for r in a_ub]) if a_ub else None,
            b_ub=b_ub if a_ub else None,
            bounds=self.bounds,
            method="highs",
        )
        assert res.status == 0, res.message
        return float(res.fun)


def _blocks(gilda: dict) -> tuple[list[float], list[float]]:
    blocks = gilda.get("blocks") or []
    if blocks:
        return (
            [float(b.get("duration", 1.0)) for b in blocks],
            [float(b.get("discount", 1.0)) for b in blocks],
        )
    durations = [float(d) for d in gilda["block_durations"]]
    return durations, [1.0] * len(durations)


def reference_objective(gilda: dict) -> float:
    """Objective of the gilda-opts LP of *gilda* (LP relaxation)."""
    durations, discounts = _blocks(gilda)
    n = len(durations)
    bus_of = {int(b["uid"]): str(b["name"]) for b in gilda["buses"]}
    lp = _LP(list(bus_of.values()), n)
    energy = [d * f for d, f in zip(durations, discounts, strict=True)]

    for d in gilda.get("demands", []):
        bus = bus_of[int(d["bus_uid"])]
        load = _sched(d.get("load_sched"), n, 0.0)
        cfail = _sched(d.get("cfail_sched"), n, -1.0)
        for b in range(n):
            cost = cfail[b] * energy[b]
            served = lp.col(0.0 if cost > 0 else load[b], load[b])
            lp.load(bus, b, served)
            if cost > 0:
                fail = lp.col(0.0, load[b], cost)
                lp.row({served: 1.0, fail: 1.0}, load[b], np.inf)

    for g in gilda.get("grids", []):
        bus = bus_of[int(g["bus_uid"])]
        cap = float(g.get("capacity", 0.0))
        buy = _sched(g.get("energy_buy_price_sched"), n, 0.0)
        sell = _sched(g.get("energy_sell_price_sched"), n, 0.0)
        wp = _sched(g.get("withdrawn_profile_sched"), n, 1.0)
        ip = _sched(g.get("injection_profile_sched"), n, 1.0)
        emisf = _sched(g.get("emission_factor_sched"), n, 0.0)
        pfact = _sched(g.get("power_factor_sched"), n, 0.0)
        emisc = float(g.get("emission_cost", 0.0))
        tariff = float(g.get("power_tariff", 0.0))
        pmax = lp.col(0.0, cap, tariff) if tariff > 0 else -1
        for b in range(n):
            cost = (buy[b] + emisc * emisf[b]) * energy[b]
            wcol = lp.col(0.0, cap * wp[b], cost)
            lp.load(bus, b, wcol, -1.0)
            price = sell[b] * energy[b]
            if price > 0:
                icol = lp.col(0.0, cap * ip[b], -price)
                lp.load(bus, b, icol, 1.0)
            if pmax >= 0 and pfact[b] > 0:
                lp.row({pmax: 1.0, wcol: -pfact[b]}, 0.0, np.inf)

    for s in gilda.get("local_sources", []):
        bus = bus_of[int(s["bus_uid"])]
        cap = float(s.get("capacity", 0.0))
        prof = _sched(s.get("generation_profile_sched"), n, 1.0)
        for b in range(n):
            lp.load(bus, b, lp.col(0.0, cap * prof[b]), -1.0)

    for bt in gilda.get("besss", []):
        bus = bus_of[int(bt["bus_uid"])]
        cap = float(bt.get("capacity", 0.0))
        ein = _flow(bt, "efficiency_in", "efficiency", 1.0)
        eout = _flow(bt, "efficiency_out", "efficiency", 1.0)
        emin = _sched(bt.get("emin_profile_sched"), n, 0.0)
        emax = _sched(bt.get("emax_profile_sched"), n, 1.0)
        dcost = float(bt.get("discharge_cost", 0.0))
        prev = -1
        for b in range(n):
            fin = lp.col(0.0, _flow(bt, "max_flow_in", "max_flow", 0.0))
            fout = lp.col(
                0.0, _flow(bt, "max_flow_out", "max_flow", 0.0), dcost * energy[b]
            )
            lp.load(bus, b, fin, 1.0)
            lp.load(bus, b, fout, -1.0)
            lb = cap * emin[b]
            cost = 0.0
            if b == n - 1:
                lb = float(bt.get("efin", 0.0))  # gilda overrides the lb
                cost = -float(bt.get("efin_price", 0.0))
            ecol = lp.col(lb, cap * emax[b], cost)
            row = {ecol: 1.0, fin: -durations[b] * ein, fout: durations[b] / eout}
            if prev >= 0:
                row[prev] = -1.0
                lp.row(row, 0.0, 0.0)
            else:
                eini = float(bt.get("eini", 0.0))
                lp.row(row, eini, eini)
            prev = ecol

    return lp.solve()
