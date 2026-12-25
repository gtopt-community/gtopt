"""Independent LP reference of a :class:`~gtopt_lng_econ.model.Case`.

The LP is rebuilt from the documented formulation
(``docs/elements/gas.md``, formulation §5.14) and solved with scipy's
HiGHS; the duals are converted to gtopt's output units and signs:

* ``lmp[bus][b]`` [USD/MWh]: bus balance dual / block duration;
* ``value[t][b]`` [USD/m³]: tank balance dual, "gas is valuable" > 0
  (``LngTerminal/energy_dual``);
* ``room[t][s]`` [USD/m³]: dual of the room row ``V_start + cargo ≤
  emax`` (≤ 0, ``LngTerminal/room_dual``);
* ``sendout_dual[t][b]`` [USD/m³]: send-out row dual / duration (≤ 0);
* ``gas_price[n][b]`` [USD/km³]: gas balance dual / duration.

The network is a lossless DC flow (B-θ); line losses are only checked
on the gtopt side (:mod:`gtopt_lng_econ.checks`).
"""

from __future__ import annotations

from dataclasses import dataclass, field

import numpy as np
from scipy.optimize import linprog
from scipy.sparse import lil_matrix

from gtopt_lng_econ.model import Case, Terminal

INF = float("inf")


@dataclass
class Result:  # pylint: disable=too-many-instance-attributes
    """Primal / dual solution in gtopt output units."""

    status: str
    objective: float = float("nan")
    gen: dict[str, list[float]] = field(default_factory=dict)
    fail: dict[str, list[float]] = field(default_factory=dict)
    lmp: dict[str, list[float]] = field(default_factory=dict)
    volume: dict[str, list[float]] = field(default_factory=dict)
    value: dict[str, list[float]] = field(default_factory=dict)
    flare: dict[str, list[float]] = field(default_factory=dict)
    regas: dict[str, list[float]] = field(default_factory=dict)
    release: dict[str, list[float]] = field(default_factory=dict)
    spot: dict[str, list[float]] = field(default_factory=dict)
    room: dict[str, list[float | None]] = field(default_factory=dict)
    sendout_dual: dict[str, list[float]] = field(default_factory=dict)
    efin_slack: dict[str, float] = field(default_factory=dict)
    gas_price: dict[str, list[float]] = field(default_factory=dict)
    pipe_flow: dict[str, list[float]] = field(default_factory=dict)
    supply: dict[str, list[float]] = field(default_factory=dict)
    gas_fail: dict[str, list[float]] = field(default_factory=dict)
    line_flow: dict[str, list[float]] = field(default_factory=dict)
    #: Objective terms [USD] by kind (each must be ≥ 0).
    costs: dict[str, float] = field(default_factory=dict)
    #: The LP primal (column order of the builder; for ``anchor``).
    x: list[float] = field(default_factory=list)


class _Lp:
    """Named-column LP accumulator (min c·x, A_eq x = b, A_ub x ≤ b)."""

    def __init__(self) -> None:
        self.cost: list[float] = []
        self.lo: list[float] = []
        self.hi: list[float] = []
        self.kind: list[str] = []
        self.eq: list[tuple[dict[int, float], float]] = []
        self.ub: list[tuple[dict[int, float], float]] = []

    def col(self, lo: float, hi: float, cost: float, kind: str) -> int:
        self.cost.append(cost)
        self.lo.append(lo)
        self.hi.append(hi)
        self.kind.append(kind)
        return len(self.cost) - 1

    def add_eq(self, row: dict[int, float], rhs: float) -> int:
        self.eq.append((row, rhs))
        return len(self.eq) - 1

    def add_ub(self, row: dict[int, float], rhs: float) -> int:
        self.ub.append((row, rhs))
        return len(self.ub) - 1

    @staticmethod
    def _mat(rows: list[tuple[dict[int, float], float]], n: int):
        a = lil_matrix((max(len(rows), 1), n))
        for i, (r, _) in enumerate(rows):
            for j, v in r.items():
                a[i, j] += v
        b = np.array([rhs for _, rhs in rows] or [0.0])
        return a.tocsr(), b

    def nearest(self, res, anchor: list[float], rel_tol: float = 1.0e-11):
        """Among the optima of ``res``, the primal nearest ``anchor`` (L1).

        A degenerate LP has a face of optima; a finite difference must
        stay on the vertex nearest the base solution, not jump across
        the face.  ``min Σ|x − anchor|`` s.t. the constraints and
        ``c·x ≤ c·x* + tol``.  Returns ``res`` with the new primal (the
        duals stay those of the cost LP), or ``res`` unchanged when the
        second LP fails.
        """
        n = len(self.cost)
        cost, lo, hi = list(self.cost), list(self.lo), list(self.hi)
        eq = list(self.eq)
        ub = list(self.ub)
        tol = rel_tol * max(1.0, abs(float(res.fun))) + 1.0e-9
        ub.append(
            ({j: c for j, c in enumerate(cost) if c != 0.0}, float(res.fun) + tol)
        )
        dev: list[int] = []
        for j, a in enumerate(anchor):
            d = n + len(dev)
            dev.append(d)
            ub.append(({j: 1.0, d: -1.0}, a))
            ub.append(({j: -1.0, d: -1.0}, -a))
        m = n + len(dev)
        aeq, beq = self._mat(eq, m)
        aub, bub = self._mat(ub, m)
        obj = np.zeros(m)
        obj[n:] = 1.0
        out = linprog(
            obj,
            A_eq=aeq if eq else None,
            b_eq=beq if eq else None,
            A_ub=aub,
            b_ub=bub,
            bounds=list(zip(lo, hi)) + [(0.0, None)] * len(dev),
            method="highs",
        )
        if out.status != 0:
            return res
        res.x = out.x[:n]
        return res

    def solve(self):
        n = len(self.cost)
        aeq, beq = self._mat(self.eq, n)
        kw = {}
        if self.ub:
            aub, bub = self._mat(self.ub, n)
            kw = {"A_ub": aub, "b_ub": bub}
        return linprog(
            np.array(self.cost),
            A_eq=aeq if self.eq else None,
            b_eq=beq if self.eq else None,
            bounds=list(zip(self.lo, self.hi)),
            method="highs",
            **kw,
        )


def _add(row: dict[int, float], col: int, coef: float) -> None:
    row[col] = row.get(col, 0.0) + coef


@dataclass
class _Tank:  # pylint: disable=too-many-instance-attributes
    """Column / row indices of one terminal."""

    vol: list[int]
    rows: list[int]
    flare: list[int] = field(default_factory=list)
    regas: list[int] = field(default_factory=list)
    release: dict[int, int] = field(default_factory=dict)
    spot: dict[int, int] = field(default_factory=dict)
    room: dict[int, int] = field(default_factory=dict)
    sendout: dict[int, int] = field(default_factory=dict)
    efin_slack: int | None = None


@dataclass
class _Gas:
    """Column / row indices of the gas network."""

    pipes: dict[str, list[int]]
    sup: dict[str, list[int]]
    gfail: dict[str, list[int]]
    rows: dict[str, list[int]]


class _Builder:  # pylint: disable=too-many-instance-attributes
    def __init__(self, case: Case) -> None:
        self.case = case
        self.lp = _Lp()
        self.dur = case.durations
        self.nb = len(self.dur)
        self.first = case.first_blocks()
        self.sob = case.stage_of_block
        self.const = 0.0
        self.p: dict[str, list[int]] = {}
        self.fail: dict[str, list[int]] = {}
        self.bus_rows: dict[str, list[int]] = {}
        self.tank: dict[str, _Tank] = {}
        self.gas: _Gas | None = None
        self.lines: dict[str, list[int]] = {}

    # ── power ──────────────────────────────────────────────────────────
    def power(self) -> None:
        case, lp = self.case, self.lp
        for g in case.gens:
            caps = case.per_block(g.cap)
            unit = g.gcost + case.co2_price * g.co2_rate
            self.p[g.name] = [
                lp.col(0.0, caps[b], unit * self.dur[b], f"gen:{g.name}")
                for b in range(self.nb)
            ]
        for bus in case.buses:
            dem = case.demand_of(bus)
            self.fail[bus] = [
                lp.col(0.0, dem[b], case.voll * self.dur[b], "fail")
                for b in range(self.nb)
            ]
        theta = {}
        if case.lines:
            for bus in case.buses:
                theta[bus] = [
                    lp.col(0.0, 0.0, 0.0, "theta")
                    if bus == case.buses[0]
                    else lp.col(-INF, INF, 0.0, "theta")
                    for _ in range(self.nb)
                ]
            for ln in case.lines:
                self.lines[ln.name] = [
                    lp.col(-ln.tmax, ln.tmax, 0.0, "flow") for _ in range(self.nb)
                ]
                for b in range(self.nb):
                    lp.add_eq(
                        {
                            self.lines[ln.name][b]: ln.x,
                            theta[ln.a][b]: -1.0,
                            theta[ln.b][b]: 1.0,
                        },
                        0.0,
                    )
        for bus in case.buses:
            dem = case.demand_of(bus)
            rows = []
            for b in range(self.nb):
                row: dict[int, float] = {self.fail[bus][b]: 1.0}
                for g in case.gens:
                    if g.bus == bus:
                        _add(row, self.p[g.name][b], 1.0)
                for ln in case.lines:
                    if ln.a == bus:
                        _add(row, self.lines[ln.name][b], -1.0)
                    if ln.b == bus:
                        _add(row, self.lines[ln.name][b], 1.0)
                rows.append(lp.add_eq(row, dem[b]))
            self.bus_rows[bus] = rows

    # ── LNG terminals ──────────────────────────────────────────────────
    def terminal(self, t: Terminal) -> None:  # pylint: disable=too-many-locals
        case, lp, dur = self.case, self.lp, self.dur
        nb = self.nb
        vol = [lp.col(t.emin, t.emax, t.ecost, "tank") for _ in range(nb)]
        flare = []
        if t.surplus_mode == "flare" and t.flare_capacity() > 0:
            flare = [
                lp.col(0.0, t.flare_capacity(), t.flare_cost() * dur[b], "flare")
                for b in range(nb)
            ]
        regas = []
        if t.gas_node is not None:
            hi = INF if t.sendout_max is None else t.sendout_max
            regas = [lp.col(0.0, hi, 0.0, "regas") for _ in range(nb)]
        release: dict[int, int] = {}
        spot: dict[int, int] = {}
        arrival = t.delivery_mode == "arrival"
        for s, d in enumerate(t.delivery):
            self.const += t.delivery_cost * d
            if d > 0 and t.surplus_mode == "reroute":
                release[s] = lp.col(0.0, 1.0, t.reroute_cost() * d, "release")
        if t.spot_volume > 0 and t.spot_max is not None:
            for s, m in enumerate(t.spot_max):
                if m > 0:
                    spot[s] = lp.col(0.0, m, t.spot_cost * t.spot_volume, "spot")
        k_loss = [1.0 - t.annual_standing_loss / 8760.0 * dur[b] for b in range(nb)]
        rows = []
        for b in range(nb):
            s = self.sob[b]
            first = self.first[s] == b
            span = sum(case.stages[s])
            row: dict[int, float] = {vol[b]: 1.0}
            rhs = 0.0
            # Boil-off handling cost on the stock the loss reads.
            bog = t.bog_cost() * (1.0 - k_loss[b])
            if b == 0:
                rhs += k_loss[b] * t.eini
                self.const += bog * t.eini
            else:
                _add(row, vol[b - 1], -k_loss[b])
                lp.cost[vol[b - 1]] += bog
            for lk in t.links:
                _add(row, self.p[lk.gen][b], lk.hr * dur[b])
            if flare:
                _add(row, flare[b], dur[b])
            if regas:
                _add(row, regas[b], dur[b])
            d = t.delivery[s]
            share = (1.0 if first else 0.0) if arrival else dur[b] / span
            rhs += d * share
            if first:
                rhs += t.probe_inflow.get(s, 0.0)
            if s in release:
                _add(row, release[s], d * share)
            if first and s in spot:
                _add(row, spot[s], -t.spot_volume)
            rows.append(lp.add_eq(row, rhs))
        room: dict[int, int] = {}
        if arrival and t.room_bound:
            for s, d in enumerate(t.delivery):
                if d <= 0 and s not in spot:
                    continue
                b0 = self.first[s]
                row = {}
                rhs = t.emax - d
                if b0 == 0:
                    rhs -= t.eini
                else:
                    row[vol[b0 - 1]] = 1.0
                if s in release:
                    _add(row, release[s], -d)
                if s in spot:
                    _add(row, spot[s], t.spot_volume)
                room[s] = lp.add_ub(row, rhs)
        sendout: dict[int, int] = {}
        if t.sendout_max is not None and (t.links or flare):
            # The vaporizer capacity: the flare is on the gas side, so the
            # LNG it burns is vaporized first, like the plants' and the
            # network's.
            for b in range(nb):
                row = {}
                for lk in t.links:
                    _add(row, self.p[lk.gen][b], lk.hr)
                if regas:
                    _add(row, regas[b], 1.0)
                if flare:
                    _add(row, flare[b], 1.0)
                sendout[b] = lp.add_ub(row, t.sendout_max)
        efin_slack: int | None = None
        if t.efin is not None:
            row = {vol[-1]: -1.0}
            if t.efin_cost is not None:
                efin_slack = lp.col(0.0, INF, t.efin_cost, "efin")
                row[efin_slack] = -1.0
            lp.add_ub(row, -t.efin)
        self.tank[t.name] = _Tank(
            vol=vol,
            rows=rows,
            flare=flare,
            regas=regas,
            release=release,
            spot=spot,
            room=room,
            sendout=sendout,
            efin_slack=efin_slack,
        )

    # ── gas network ────────────────────────────────────────────────────
    def gas_network(self) -> None:
        case, lp, nb, dur = self.case, self.lp, self.nb, self.dur
        if not case.gas_nodes:
            return
        pipes = {
            p.name: [lp.col(0.0, p.fmax, 0.0, "pipe") for _ in range(nb)]
            for p in case.gas_pipes
        }
        sup = {
            s.name: [lp.col(0.0, s.fmax, s.cost * dur[b], "supply") for b in range(nb)]
            for s in case.gas_supplies
        }
        gfail = {
            d.name: [
                lp.col(0.0, d.load, d.fail_cost * dur[b], "gas_fail") for b in range(nb)
            ]
            for d in case.gas_demands
        }
        rows: dict[str, list[int]] = {}
        for node in case.gas_nodes:
            rows[node.name] = []
            for b in range(nb):
                row: dict[int, float] = {}
                rhs = 0.0
                for t in case.terminals:
                    if t.gas_node == node.name:
                        _add(row, self.tank[t.name].regas[b], t.regas_factor)
                for p in case.gas_pipes:
                    if p.b == node.name:
                        _add(row, pipes[p.name][b], 1.0)
                    if p.a == node.name:
                        _add(row, pipes[p.name][b], -1.0)
                for s in case.gas_supplies:
                    if s.node == node.name:
                        _add(row, sup[s.name][b], 1.0)
                for gt in case.gas_turbines:
                    if gt.node == node.name:
                        _add(row, self.p[gt.gen][b], -gt.hr)
                for d in case.gas_demands:
                    if d.node == node.name:
                        _add(row, gfail[d.name][b], 1.0)
                        rhs += d.load
                rows[node.name].append(lp.add_eq(row, rhs))
        self.gas = _Gas(pipes=pipes, sup=sup, gfail=gfail, rows=rows)


def _collect(bld: _Builder, res) -> Result:  # pylint: disable=too-many-locals
    case, x = bld.case, res.x
    dur = bld.dur
    eqm = res.eqlin.marginals
    ubm = res.ineqlin.marginals if bld.lp.ub else []
    out = Result(
        status="optimal",
        objective=float(res.fun) + bld.const,
        x=[float(v) for v in x],
    )
    for g in case.gens:
        out.gen[g.name] = [float(x[c]) for c in bld.p[g.name]]
    for bus in case.buses:
        out.fail[bus] = [float(x[c]) for c in bld.fail[bus]]
        out.lmp[bus] = [float(eqm[r]) / dur[b] for b, r in enumerate(bld.bus_rows[bus])]
    for ln, cols in bld.lines.items():
        out.line_flow[ln] = [float(x[c]) for c in cols]
    nst = len(case.stages)
    for t in case.terminals:
        tk = bld.tank[t.name]
        out.volume[t.name] = [float(x[c]) for c in tk.vol]
        out.value[t.name] = [-float(eqm[r]) for r in tk.rows]
        out.flare[t.name] = [float(x[c]) for c in tk.flare]
        out.regas[t.name] = [float(x[c]) for c in tk.regas]
        out.release[t.name] = [
            float(x[tk.release[s]]) if s in tk.release else 0.0 for s in range(nst)
        ]
        out.spot[t.name] = [
            float(x[tk.spot[s]]) if s in tk.spot else 0.0 for s in range(nst)
        ]
        out.room[t.name] = [
            float(ubm[tk.room[s]]) if s in tk.room else None for s in range(nst)
        ]
        out.sendout_dual[t.name] = [
            float(ubm[tk.sendout[b]]) / dur[b] if b in tk.sendout else 0.0
            for b in range(bld.nb)
        ]
        if tk.efin_slack is not None:
            out.efin_slack[t.name] = float(x[tk.efin_slack])
    if bld.gas is not None:
        for node, rws in bld.gas.rows.items():
            out.gas_price[node] = [float(eqm[r]) / dur[b] for b, r in enumerate(rws)]
        for cols_g, target in (
            (bld.gas.pipes, out.pipe_flow),
            (bld.gas.sup, out.supply),
            (bld.gas.gfail, out.gas_fail),
        ):
            for name, cols in cols_g.items():
                target[name] = [float(x[c]) for c in cols]
    costs: dict[str, float] = {"delivery": bld.const}
    for j, kind in enumerate(bld.lp.kind):
        term = bld.lp.cost[j] * float(x[j])
        if term != 0.0:
            costs[kind] = costs.get(kind, 0.0) + term
    out.costs = costs
    return out


def _build(case: Case) -> _Builder:
    bld = _Builder(case)
    bld.power()
    for t in case.terminals:
        bld.terminal(t)
    bld.gas_network()
    return bld


def solve(case: Case, anchor: list[float] | None = None) -> Result:
    """Solve the reference LP of ``case`` (status ``infeasible`` if so).

    With ``anchor`` (the ``x`` of a solution of the same LP structure)
    the primal is the optimum nearest it (:meth:`_Lp.nearest`).
    """
    bld = _build(case)
    res = bld.lp.solve()
    if res.status == 2:
        return Result(status="infeasible")
    if res.status != 0:
        return Result(status=f"error:{res.message}")
    if anchor is not None and len(anchor) == len(bld.lp.cost):
        res = bld.lp.nearest(res, anchor)
    return _collect(bld, res)


#: RHS steps of the one-sided derivatives: 0.1 MW (bus rows), 1 m³ (tanks).
DELTA_MW = 0.1
DELTA_M3 = 1.0

Interval = tuple[float, float]


def _rhs_slopes(lp: _Lp, row: int, delta: float, base: float) -> Interval:
    """(left, right) derivative of the optimal cost in the RHS of eq row
    ``row`` (``inf`` where a step is infeasible)."""
    coefs, rhs = lp.eq[row]
    slopes = []
    for step in (-delta, delta):
        lp.eq[row] = (coefs, rhs + step)
        res = lp.solve()
        lp.eq[row] = (coefs, rhs)
        fun = float(res.fun) if res.status == 0 else INF
        if fun < INF:
            slopes.append((fun - base) / step)
        else:  # the step leaves the feasible set: an infinite one-sided slope
            slopes.append(INF if step > 0 else -INF)
    return slopes[0], slopes[1]


def _intervals_of(
    bld: _Builder, blocks: list[int]
) -> dict[str, dict[str, dict[int, Interval]]] | None:
    """Intervals of the LMP / tank-value rows of ``blocks`` in ``bld``."""
    res = bld.lp.solve()
    if res.status != 0:
        return None
    base = float(res.fun)
    out: dict[str, dict[str, dict[int, Interval]]] = {"lmp": {}, "value": {}}
    for bus, rows in bld.bus_rows.items():
        spans = out["lmp"].setdefault(bus, {})
        for b in blocks:
            left, right = _rhs_slopes(bld.lp, rows[b], DELTA_MW, base)
            spans[b] = (left / bld.dur[b], right / bld.dur[b])
    for name, tk in bld.tank.items():
        spans = out["value"].setdefault(name, {})
        for b in blocks:
            # value = − d cost / d (gas injected into the tank)
            left, right = _rhs_slopes(bld.lp, tk.rows[b], DELTA_M3, base)
            spans[b] = (-right, -left)
    return out


def dual_intervals(
    case: Case, states: dict[str, list[float]] | None = None
) -> dict[str, dict[str, list[Interval]]]:
    """Projection of the optimal dual set on every LMP and tank value.

    At a primal-degenerate optimum (a unit or a tank exactly at a bound
    when the load / the volume is met) the dual is not unique: every
    subgradient of the optimal cost in the row's RHS is a valid price.
    For an LP the one-sided derivatives ``f'(b; ±e_r)`` give exactly
    ``[min, max]`` of the dual ``y_r`` over the optimal dual face, so an
    LMP or a tank value of any optimal basis lies in this interval.

    ``states`` (tank volume per block, e.g. gtopt's ``energy_sol``) gives
    the *phase-local* intervals of an SDDP run with one phase per stage:
    the rows of stage ``s`` are differentiated with the incoming volumes
    (end of stage ``s − 1``) fixed, every later stage free.  That is the
    phase LP with the exact future cost; a converged SDDP phase LP has a
    tight, valid cut, whose subdifferential is a subset of the exact one,
    so its LMPs and tank values must lie in these intervals.

    Returns ``{"lmp": {bus: [(lo, hi)]}, "value": {terminal: [(lo, hi)]}}``
    in output units (USD/MWh, USD/m³); ``{}`` for an infeasible case.
    """
    bld = _build(case)
    nb = len(bld.dur)
    groups: list[list[int]] = [list(range(nb))]
    if states is not None:
        groups = [
            [b for b in range(nb) if bld.sob[b] == s] for s in range(len(case.stages))
        ]
    out: dict[str, dict[str, list[Interval]]] = {"lmp": {}, "value": {}}
    for s, blocks in enumerate(groups):
        saved = (list(bld.lp.lo), list(bld.lp.hi))
        if states is not None and s > 0:
            for t in case.terminals:
                if t.name not in states:  # e.g. written as a reservoir
                    continue
                col = bld.tank[t.name].vol[blocks[0] - 1]
                v = min(max(states[t.name][blocks[0] - 1], t.emin), t.emax)
                bld.lp.lo[col] = bld.lp.hi[col] = v
        part = _intervals_of(bld, blocks)
        bld.lp.lo, bld.lp.hi = saved
        if part is None:
            return {}
        for kind, per in part.items():
            for name, spans in per.items():
                out[kind].setdefault(name, []).extend(spans[b] for b in blocks)
    return out
