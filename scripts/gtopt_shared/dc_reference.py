# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Independent DC-OPF + zonal reserve LP of a small gtopt planning dict.

A reference solver for converter validation: it re-states the textbook
DC OPF with zonal up/down reserves directly from the planning JSON and
solves it with SciPy's HiGHS, without any gtopt code.  Converters use it
to check gtopt's dispatch, nodal prices and reserve prices on the cases
they write.

Supported subset (anything else raises :class:`UnsupportedCase`):

* one scenario, one stage, blocks with ``duration``;
* ``Bus`` (``reference_theta``), ``Line`` (``reactance`` [Ω with
  ``voltage`` kV, else p.u. on ``ac_check_base_mva``], ``tmax_ab`` /
  ``tmax_ba``, ``active``), ``Generator`` (``pmin``, ``pmax`` or
  ``capacity``, ``gcost``), ``Demand`` (``lmax``, shed at ``fcost`` or
  ``demand_fail_cost``);
* ``ReserveZone`` (``urreq`` / ``drreq``, shortage ``urcost`` /
  ``drcost``) and ``ReserveProvision`` (``urmax`` / ``drmax``,
  ``urcost`` / ``drcost``, provision factor 1).

Values may be scalars or ``[[stage][block]]`` lists.  Formulation, per
block ``t`` of duration ``Δ_t``::

    min Σ_t Δ_t [Σ_g c_g p_gt + Σ_d c_shed s_dt + Σ_g (cu_g u_gt + cd_g w_gt)
                 + Σ_z (Cu_z su_zt + Cd_z sd_zt)]
    Σ_{g∈n} p_gt − Σ_{d∈n} (L_dt − s_dt) − Σ_{l∋n} ±f_lt = 0      (λ_nt)
    f_lt = (θ_a − θ_b) / x_l ,  −T_ba ≤ f_lt ≤ T_ab
    p_gt + u_gt ≤ P̄_g ,  p_gt − w_gt ≥ P_g
    Σ_{g∈z} u_gt + su_zt ≥ R↑_zt   (ρ↑_zt),   Σ_{g∈z} w_gt + sd_zt ≥ R↓_zt   (ρ↓_zt)

Prices are reported per hour (divided by ``Δ_t``), as gtopt reports its
duals.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any

import numpy as np

#: Shortage cost of a reserve zone without ``urcost`` / ``drcost``.
DEFAULT_SHORTAGE_COST = 1e4


class UnsupportedCase(ValueError):
    """The planning uses a feature outside the reference subset."""


@dataclass
class DcReference:
    """Solution of the reference LP (per block lists)."""

    objective: float
    generation: dict[str, list[float]] = field(default_factory=dict)
    flow: dict[str, list[float]] = field(default_factory=dict)
    shed: dict[str, list[float]] = field(default_factory=dict)
    lmp: dict[str, list[float]] = field(default_factory=dict)
    up_reserve: dict[str, list[float]] = field(default_factory=dict)
    down_reserve: dict[str, list[float]] = field(default_factory=dict)
    up_price: dict[str, list[float]] = field(default_factory=dict)
    down_price: dict[str, list[float]] = field(default_factory=dict)


def _value(v: Any, t: int, default: float | None = None) -> float | None:
    """Scalar or ``[[stage][block]]`` value at block *t* of stage 1."""
    if v is None:
        return default
    if isinstance(v, (int, float)):
        return float(v)
    if isinstance(v, list):
        row = v[0] if v and isinstance(v[0], list) else v
        return float(row[t] if len(row) > 1 else row[0])
    raise UnsupportedCase(f"value {v!r}: only scalars or inline lists")


class _Lp:
    """Tiny sparse LP builder over :func:`scipy.optimize.linprog`."""

    def __init__(self) -> None:
        self.cost: list[float] = []
        self.bounds: list[tuple[float | None, float | None]] = []
        self.eq: list[tuple[dict[int, float], float]] = []
        self.le: list[tuple[dict[int, float], float]] = []

    def var(self, cost: float, lo: float | None, hi: float | None) -> int:
        self.cost.append(cost)
        self.bounds.append((lo, hi))
        return len(self.cost) - 1

    def add_eq(self, row: dict[int, float], rhs: float) -> int:
        self.eq.append((row, rhs))
        return len(self.eq) - 1

    def add_le(self, row: dict[int, float], rhs: float) -> int:
        self.le.append((row, rhs))
        return len(self.le) - 1

    @staticmethod
    def _mat(rows: list[tuple[dict[int, float], float]], n: int) -> Any:
        # pylint: disable-next=import-outside-toplevel
        from scipy.sparse import lil_matrix

        m = lil_matrix((len(rows), n))
        for i, (row, _rhs) in enumerate(rows):
            for j, v in row.items():
                m[i, j] += v
        return m.tocsr()

    def solve(self) -> Any:
        # pylint: disable-next=import-outside-toplevel
        from scipy.optimize import linprog

        n = len(self.cost)
        res = linprog(
            np.array(self.cost),
            A_ub=self._mat(self.le, n) if self.le else None,
            b_ub=np.array([r for _, r in self.le]) if self.le else None,
            A_eq=self._mat(self.eq, n) if self.eq else None,
            b_eq=np.array([r for _, r in self.eq]) if self.eq else None,
            bounds=self.bounds,
            method="highs",
        )
        if res.status != 0:
            raise RuntimeError(f"reference LP failed: {res.message}")
        return res


def _check_supported(planning: dict[str, Any]) -> None:
    sim = planning.get("simulation", {})
    if (
        len(sim.get("stage_array", [{}])) != 1
        or len(sim.get("scenario_array", [{}])) != 1
    ):
        raise UnsupportedCase("only one stage and one scenario")
    system = planning["system"]
    allowed = {
        "name",
        "bus_array",
        "line_array",
        "generator_array",
        "demand_array",
        "reserve_zone_array",
        "reserve_provision_array",
    }
    extra = set(system) - allowed
    if extra:
        raise UnsupportedCase(f"system arrays not supported: {sorted(extra)}")


def solve_dc_reference(  # pylint: disable=too-many-locals,too-many-branches,too-many-statements
    planning: dict[str, Any],
) -> DcReference:
    """Solve the reference DC OPF + reserves LP of *planning*."""
    _check_supported(planning)
    system = planning["system"]
    model = planning.get("options", {}).get("model_options", {})
    fail_cost = float(model.get("demand_fail_cost", 1000.0))
    base_mva = float(model.get("ac_check_base_mva", 100.0))
    blocks = planning["simulation"]["block_array"]
    buses = [b["name"] for b in system["bus_array"]]
    bus_of = {b["uid"]: b["name"] for b in system["bus_array"]}

    def bref(v: Any) -> str:
        return bus_of[v] if isinstance(v, int) else str(v)

    gens = system.get("generator_array", [])
    demands = system.get("demand_array", [])
    lines = [
        ln for ln in system.get("line_array", []) if ln.get("active", True) is not False
    ]
    zones = system.get("reserve_zone_array", [])
    provs = system.get("reserve_provision_array", [])
    gen_by_ref = {g["name"]: g for g in gens} | {g["uid"]: g for g in gens}
    zname = {str(z["uid"]): z["name"] for z in zones} | {
        z["name"]: z["name"] for z in zones
    }

    lp = _Lp()
    ref = DcReference(objective=0.0)
    bal_rows: dict[tuple[str, int], int] = {}
    zone_rows: dict[tuple[str, str, int], int] = {}
    var_p: dict[tuple[str, int], int] = {}
    var_s: dict[tuple[str, int], int] = {}
    var_f: dict[tuple[str, int], int] = {}
    var_u: dict[tuple[str, int], int] = {}
    var_w: dict[tuple[str, int], int] = {}
    for t, blk in enumerate(blocks):
        dur = float(blk.get("duration", 1.0))
        theta = {}
        for b in system["bus_array"]:
            rt = b.get("reference_theta")
            lo, hi = (rt, rt) if rt is not None else (None, None)
            theta[b["name"]] = lp.var(0.0, lo, hi)
        bal: dict[str, dict[int, float]] = {n: {} for n in buses}
        rhs: dict[str, float] = dict.fromkeys(buses, 0.0)
        for g in gens:
            pmax = _value(g.get("pmax", g.get("capacity")), t, 0.0) or 0.0
            pmin = _value(g.get("pmin"), t, 0.0) or 0.0
            v = lp.var(dur * (_value(g.get("gcost"), t, 0.0) or 0.0), pmin, pmax)
            var_p[(g["name"], t)] = v
            bal[bref(g["bus"])][v] = 1.0
        for d in demands:
            lmax = _value(d.get("lmax"), t, 0.0) or 0.0
            fcost = _value(d.get("fcost"), t, fail_cost) or fail_cost
            v = lp.var(dur * fcost, 0.0, lmax)
            var_s[(d["name"], t)] = v
            bal[bref(d["bus"])][v] = 1.0
            rhs[bref(d["bus"])] += lmax
        for ln in lines:
            x = _value(ln.get("reactance"), t)
            if not x:
                raise UnsupportedCase(f"line {ln['name']}: needs a reactance")
            volt = ln.get("voltage")
            susc = (volt * volt / x) if volt else (base_mva / x)
            tab = _value(ln.get("tmax_ab"), t)
            tba = _value(ln.get("tmax_ba"), t)
            f = lp.var(0.0, -tba if tba is not None else None, tab)
            var_f[(ln["name"], t)] = f
            a, b = bref(ln["bus_a"]), bref(ln["bus_b"])
            lp.add_eq({f: 1.0, theta[a]: -susc, theta[b]: susc}, 0.0)
            bal[a][f] = bal[a].get(f, 0.0) - 1.0
            bal[b][f] = bal[b].get(f, 0.0) + 1.0
        for n in buses:
            bal_rows[(n, t)] = lp.add_eq(bal[n], rhs[n])
        # reserves
        zrow: dict[tuple[str, str], dict[int, float]] = {}
        for z in zones:
            for d_, key, cost in (("up", "urreq", "urcost"), ("dn", "drreq", "drcost")):
                req = _value(z.get(key), t)
                if req is None:
                    continue
                sh = lp.var(
                    dur * (_value(z.get(cost), t, DEFAULT_SHORTAGE_COST) or 0.0),
                    0.0,
                    None,
                )
                zrow[(z["name"], d_)] = {sh: -1.0}
                zone_rows[(z["name"], d_, t)] = len(lp.le)
                lp.le.append((zrow[(z["name"], d_)], -req))
        for pr in provs:
            g = gen_by_ref[pr["generator"]]
            names = [
                str(r)
                for r in (
                    pr["reserve_zones"]
                    if isinstance(pr["reserve_zones"], list)
                    else str(pr["reserve_zones"]).split(",")
                )
            ]
            pmax = _value(g.get("pmax", g.get("capacity")), t, 0.0) or 0.0
            pmin = _value(g.get("pmin"), t, 0.0) or 0.0
            p = var_p[(g["name"], t)]
            if pr.get("urmax") is not None:
                u = lp.var(
                    dur * (_value(pr.get("urcost"), t, 0.0) or 0.0),
                    0.0,
                    _value(pr.get("urmax"), t),
                )
                var_u[(g["name"], t)] = u
                lp.add_le({p: 1.0, u: 1.0}, pmax)
                for zn in names:
                    row = zrow.get((zname[zn.strip()], "up"))
                    if row is not None:
                        row[u] = -1.0
            if pr.get("drmax") is not None:
                w = lp.var(
                    dur * (_value(pr.get("drcost"), t, 0.0) or 0.0),
                    0.0,
                    _value(pr.get("drmax"), t),
                )
                var_w[(g["name"], t)] = w
                lp.add_le({p: -1.0, w: 1.0}, -pmin)
                for zn in names:
                    row = zrow.get((zname[zn.strip()], "dn"))
                    if row is not None:
                        row[w] = -1.0

    res = lp.solve()
    x = res.x
    eq_dual = res.eqlin.marginals if lp.eq else []
    le_dual = res.ineqlin.marginals if lp.le else []
    ref.objective = float(res.fun)
    durs = [float(b.get("duration", 1.0)) for b in blocks]
    nt = len(blocks)
    for (name, t), v in var_p.items():
        ref.generation.setdefault(name, [0.0] * nt)[t] = float(x[v])
    for (name, t), v in var_f.items():
        ref.flow.setdefault(name, [0.0] * nt)[t] = float(x[v])
    for (name, t), v in var_s.items():
        ref.shed.setdefault(name, [0.0] * nt)[t] = float(x[v])
    for (name, t), v in var_u.items():
        ref.up_reserve.setdefault(name, [0.0] * nt)[t] = float(x[v])
    for (name, t), v in var_w.items():
        ref.down_reserve.setdefault(name, [0.0] * nt)[t] = float(x[v])
    for (n, t), r in bal_rows.items():
        ref.lmp.setdefault(n, [0.0] * nt)[t] = float(eq_dual[r]) / durs[t]
    for (zn, d_, t), r in zone_rows.items():
        target = ref.up_price if d_ == "up" else ref.down_price
        target.setdefault(zn, [0.0] * nt)[t] = -float(le_dual[r]) / durs[t]
    return ref
