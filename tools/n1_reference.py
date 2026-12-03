# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Independent N-1 (security-constrained) DC reference solver.

Reference results for the gtopt N-1 validation cases, computed WITHOUT
gtopt: plain numpy/scipy linear algebra plus HiGHS (``highspy``, or the
HiGHS bundled in ``scipy.optimize`` when ``highspy`` is missing).

Two independent formulations of the same preventive N-1 DC-OPF:

* :func:`solve_ptdf` -- the base flows are ``H inj`` and the
  post-contingency flows ``H^(K) inj``, with ``H^(K)`` the PTDF matrix
  REBUILT on the topology without the outaged set K (no LODF algebra).
* :func:`solve_copies` -- one explicit angle network (KVL copy) per
  contingency, injections shared with the base case (preventive).  With
  candidate lines it is the disjunctive (big-M) N-1 transmission
  expansion MILP; with ``redispatch=True`` every state gets its own
  generation (the corrective / "with rescheduling" literature variant).

:func:`lodf` gives the textbook LODF (Wood & Wollenberg, ch. 7) used by
gtopt; the tests check that ``f_m + LODF_mk f_k`` equals the rebuilt
PTDF flow.  :func:`pandapower_post_flows` re-runs every contingency as a
pandapower DC power flow, a third independent oracle.

Conventions: flows in MW, reactance in p.u. (only ratios matter for
PTDF), costs in $/MWh times the block ``duration`` [h]; line ``rate`` is
the normal (continuous) rating, ``lte``/``ste`` the long/short-term
emergency ratings.  The post-contingency rating follows the gtopt rule
``ste -> lte -> normal`` (docs/input-data.md §3.37).
"""

from __future__ import annotations

# Reference solver: flat, explicit model builders read best as one function.
# pylint: disable=too-many-instance-attributes,too-many-locals,too-many-arguments
# pylint: disable=too-many-positional-arguments,too-many-branches
# pylint: disable=too-many-statements,too-many-lines
import dataclasses
import itertools
import math
import os
import shutil
import subprocess
import tempfile
import xml.etree.ElementTree as ET
from collections.abc import Iterable, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
from scipy.sparse import csc_matrix, lil_matrix
from scipy.sparse.csgraph import connected_components, dijkstra

try:  # pragma: no branch - import guard
    import highspy

    HAVE_HIGHSPY = True
except ImportError:  # pragma: no cover - environment dependent
    highspy = None
    HAVE_HIGHSPY = False

RATINGS = ("normal", "lte", "ste")
INF = math.inf


@dataclass(frozen=True)
class Line:
    """A branch.  ``candidate`` lines are 0/1 investments of ``cost``."""

    name: str
    a: str
    b: str
    x: float
    rate: float
    lte: float | None = None
    ste: float | None = None
    monitored: bool = True
    candidate: bool = False
    cost: float = 0.0


@dataclass(frozen=True)
class Gen:
    """A generator with a linear cost."""

    name: str
    bus: str
    pmax: float
    pmin: float = 0.0
    cost: float = 0.0


@dataclass(frozen=True)
class Load:
    """A fixed load; it can be shed at the network ``voll``."""

    name: str
    bus: str
    p: float


@dataclass(frozen=True)
class Contingency:
    """Branches that trip together (one: N-1)."""

    name: str
    lines: tuple[str, ...]


@dataclass(frozen=True)
class FlowLimit:
    """An exogenous limit ``lo <= sum coef * flow <= hi`` (SD_* style)."""

    name: str
    coefs: tuple[tuple[str, float], ...]
    hi: float = INF
    lo: float = -INF


@dataclass(frozen=True)
class Network:
    """A DC network snapshot of one block."""

    name: str
    buses: tuple[str, ...]
    lines: tuple[Line, ...]
    gens: tuple[Gen, ...]
    loads: tuple[Load, ...]
    voll: float = 1000.0
    duration: float = 1.0

    @property
    def ref(self) -> str:
        """Reference (slack) bus: the first bus."""
        return self.buses[0]

    def line(self, name: str) -> Line:
        """Line by name."""
        for ln in self.lines:
            if ln.name == name:
                return ln
        raise KeyError(name)

    def replace_lines(self, lines: Iterable[Line]) -> Network:
        """Copy with another line set."""
        return dataclasses.replace(self, lines=tuple(lines))


def post_rating(line: Line, rating: str) -> tuple[float, str]:
    """Post-contingency limit and the rating used (ste -> lte -> normal)."""
    if rating not in RATINGS:
        raise ValueError(f"unknown rating {rating!r}")
    order = RATINGS[RATINGS.index(rating) :: -1]  # e.g. ste, lte, normal
    for name in order:
        value = line.rate if name == "normal" else getattr(line, name)
        if value is not None:
            return float(value), name
    raise AssertionError("normal rating always set")  # pragma: no cover


# ── network algebra ────────────────────────────────────────────────────


def _bus_index(net: Network) -> dict[str, int]:
    return {b: i for i, b in enumerate(net.buses)}


def n_islands(net: Network, out: Iterable[str] = ()) -> int:
    """Number of connected components with the lines ``out`` removed."""
    idx = _bus_index(net)
    skip = set(out)
    n = len(net.buses)
    adj = lil_matrix((n, n))
    for ln in net.lines:
        if ln.name in skip:
            continue
        adj[idx[ln.a], idx[ln.b]] = 1.0
        adj[idx[ln.b], idx[ln.a]] = 1.0
    count, _labels = connected_components(adj.tocsr(), directed=False)
    return int(count)


def drop_dead_islands(net: Network) -> Network:
    """The network without the islands that have no load and no
    must-run unit (the reference is then the first remaining bus).

    A TEP plan may leave such buses unconnected (South Brazil 46 has
    several); they carry no flow, but the PTDF needs one island.
    """
    idx = _bus_index(net)
    n = len(net.buses)
    adj = lil_matrix((n, n))
    for ln in net.lines:
        adj[idx[ln.a], idx[ln.b]] = 1.0
        adj[idx[ln.b], idx[ln.a]] = 1.0
    _count, labels = connected_components(adj.tocsr(), directed=False)
    # an island without load can only run its units at zero: drop it
    # unless a unit must run (pmin > 0; the LP then reports infeasible)
    live = {labels[idx[d.bus]] for d in net.loads}
    live |= {labels[idx[g.bus]] for g in net.gens if g.pmin > 0}
    keep = tuple(b for b in net.buses if labels[idx[b]] in live)
    if len(keep) == n:
        return net
    kept = set(keep)
    return dataclasses.replace(
        net,
        buses=keep,
        lines=tuple(ln for ln in net.lines if ln.a in kept and ln.b in kept),
        gens=tuple(g for g in net.gens if g.bus in kept),
    )


def ptdf(net: Network, out: Iterable[str] = ()) -> np.ndarray:
    """PTDF matrix H [lines x buses] of the topology without ``out``.

    Rows of the outaged lines are zero; the reference column is zero.
    Raises ValueError when the topology is not connected.
    """
    skip = set(out)
    if n_islands(net, skip) != 1:
        raise ValueError(f"{net.name}: outage {sorted(skip)} islands the network")
    idx = _bus_index(net)
    n = len(net.buses)
    bmat = np.zeros((n, n))
    for ln in net.lines:
        if ln.name in skip:
            continue
        i, j, y = idx[ln.a], idx[ln.b], 1.0 / ln.x
        bmat[i, i] += y
        bmat[j, j] += y
        bmat[i, j] -= y
        bmat[j, i] -= y
    keep = [k for k in range(n) if k != idx[net.ref]]
    xmat = np.zeros((n, n))
    xmat[np.ix_(keep, keep)] = np.linalg.inv(bmat[np.ix_(keep, keep)])
    h = np.zeros((len(net.lines), n))
    for row, ln in enumerate(net.lines):
        if ln.name in skip:
            continue
        h[row] = (xmat[idx[ln.a]] - xmat[idx[ln.b]]) / ln.x
    return h


def lodf(net: Network) -> np.ndarray:
    """LODF matrix: ``Delta[m, k]`` = change of flow on m per MW on k.

    ``Phi[m, k] = H[m, a_k] - H[m, b_k]`` and
    ``Delta[m, k] = Phi[m, k] / (1 - Phi[k, k])`` (Wood & Wollenberg,
    ch. 7); the diagonal is -1 and an islanding outage gives NaN.
    """
    idx = _bus_index(net)
    h = ptdf(net)
    phi = np.column_stack([h[:, idx[ln.a]] - h[:, idx[ln.b]] for ln in net.lines])
    out = np.full_like(phi, np.nan)
    for k in range(len(net.lines)):
        den = 1.0 - phi[k, k]
        if abs(den) > 1e-9:
            out[:, k] = phi[:, k] / den
        out[k, k] = -1.0
    return out


def injections(net: Network, gen: dict[str, float], shed: dict[str, float]):
    """Net bus injections [MW] of a dispatch."""
    idx = _bus_index(net)
    inj = np.zeros(len(net.buses))
    for g in net.gens:
        inj[idx[g.bus]] += gen.get(g.name, 0.0)
    for d in net.loads:
        inj[idx[d.bus]] -= d.p - shed.get(d.name, 0.0)
    return inj


# ── generic LP / MILP model and the HiGHS backends ─────────────────────


@dataclass
class Model:
    """Sparse LP/MILP: ``min c x`` s.t. ``lo <= A x <= hi``, bounds."""

    cost: list[float] = field(default_factory=list)
    col_lo: list[float] = field(default_factory=list)
    col_hi: list[float] = field(default_factory=list)
    integer: list[bool] = field(default_factory=list)
    rows: list[dict[int, float]] = field(default_factory=list)
    row_lo: list[float] = field(default_factory=list)
    row_hi: list[float] = field(default_factory=list)
    row_tag: list[Any] = field(default_factory=list)

    def var(self, lo: float, hi: float, cost: float = 0.0, integer=False) -> int:
        """Add a column; return its index."""
        self.cost.append(cost)
        self.col_lo.append(lo)
        self.col_hi.append(hi)
        self.integer.append(integer)
        return len(self.cost) - 1

    def row(self, coefs: dict[int, float], lo: float, hi: float, tag=None) -> int:
        """Add a row; return its index."""
        self.rows.append({k: v for k, v in coefs.items() if v != 0.0})
        self.row_lo.append(lo)
        self.row_hi.append(hi)
        self.row_tag.append(tag)
        return len(self.rows) - 1

    def matrix(self) -> csc_matrix:
        """Constraint matrix."""
        a = lil_matrix((len(self.rows), len(self.cost)))
        for r, coefs in enumerate(self.rows):
            for c, v in coefs.items():
                a[r, c] = v
        return a.tocsc()


@dataclass
class Solution:
    """Backend result.  ``status`` is ``optimal`` or ``infeasible`` (objective +inf)."""

    status: str
    objective: float = math.inf
    x: np.ndarray = field(default_factory=lambda: np.zeros(0))
    row_dual: np.ndarray | None = None


def _highs_with(model: Model) -> Any:
    """A ``highspy.Highs`` holding ``model`` (solver or MPS writer)."""
    amat = model.matrix()
    h = highspy.Highs()
    # N1_REFERENCE_LOG=1 shows the HiGHS log (long MILPs).
    h.setOptionValue("output_flag", os.environ.get("N1_REFERENCE_LOG") == "1")
    h.setOptionValue("random_seed", 0)
    h.setOptionValue("mip_rel_gap", 0.0)
    h.setOptionValue("mip_abs_gap", 1e-9)
    inf = highspy.kHighsInf

    def fin(v: float) -> float:
        return inf if v == INF else (-inf if v == -INF else v)

    lp = highspy.HighsLp()
    lp.num_col_ = len(model.cost)
    lp.num_row_ = len(model.rows)
    lp.col_cost_ = np.array(model.cost)
    lp.col_lower_ = np.array([fin(v) for v in model.col_lo])
    lp.col_upper_ = np.array([fin(v) for v in model.col_hi])
    lp.row_lower_ = np.array([fin(v) for v in model.row_lo])
    lp.row_upper_ = np.array([fin(v) for v in model.row_hi])
    lp.a_matrix_.format_ = highspy.MatrixFormat.kColwise
    lp.a_matrix_.start_ = amat.indptr
    lp.a_matrix_.index_ = amat.indices
    lp.a_matrix_.value_ = amat.data
    is_mip = any(model.integer)
    if is_mip:
        lp.integrality_ = [
            highspy.HighsVarType.kInteger if i else highspy.HighsVarType.kContinuous
            for i in model.integer
        ]
    h.passModel(lp)
    return h


def _solve_highspy(model: Model) -> Solution:
    h = _highs_with(model)
    is_mip = any(model.integer)
    h.run()
    status = h.getModelStatus()
    if status != highspy.HighsModelStatus.kOptimal:
        return Solution(status="infeasible")
    sol = h.getSolution()
    duals = None if is_mip else np.array(sol.row_dual)
    return Solution(
        status="optimal",
        objective=float(h.getInfo().objective_function_value),
        x=np.array(sol.col_value),
        row_dual=duals,
    )


def _solve_scipy(model: Model) -> Solution:
    # pylint: disable=import-outside-toplevel
    from scipy.optimize import Bounds, LinearConstraint, linprog, milp

    amat = model.matrix()
    cost = np.array(model.cost)
    bounds = list(zip(model.col_lo, model.col_hi, strict=True))
    if any(model.integer):
        res = milp(
            cost,
            constraints=LinearConstraint(amat, model.row_lo, model.row_hi),
            integrality=np.array(model.integer, dtype=int),
            bounds=Bounds(model.col_lo, model.col_hi),
            options={"mip_rel_gap": 0.0},
        )
        if res.status != 0:
            return Solution(status="infeasible")
        return Solution("optimal", float(res.fun), np.asarray(res.x), None)
    eq, ub, ub_rhs, eq_rhs, ub_map = [], [], [], [], []
    dense = amat.toarray()
    for r in range(len(model.rows)):
        lo, hi = model.row_lo[r], model.row_hi[r]
        if lo == hi:
            eq.append(dense[r])
            eq_rhs.append(lo)
            continue
        if hi != INF:
            ub.append(dense[r])
            ub_rhs.append(hi)
            ub_map.append((r, 1.0))
        if lo != -INF:
            ub.append(-dense[r])
            ub_rhs.append(-lo)
            ub_map.append((r, -1.0))
    res = linprog(
        cost,
        A_ub=np.array(ub) if ub else None,
        b_ub=np.array(ub_rhs) if ub else None,
        A_eq=np.array(eq) if eq else None,
        b_eq=np.array(eq_rhs) if eq else None,
        bounds=bounds,
        method="highs",
    )
    if res.status != 0:
        return Solution(status="infeasible")
    duals = np.zeros(len(model.rows))
    eq_rows = [r for r in range(len(model.rows)) if model.row_lo[r] == model.row_hi[r]]
    for k, r in enumerate(eq_rows):
        duals[r] = res.eqlin.marginals[k]
    for k, (r, sign) in enumerate(ub_map):
        duals[r] += sign * res.ineqlin.marginals[k]
    return Solution("optimal", float(res.fun), np.asarray(res.x), duals)


CPLEX_DEFAULT_BIN = "/opt/cplex/bin/x86-64_linux/cplex"


def _solve_cplex(model: Model) -> Solution:
    """MILP with the CPLEX interactive optimizer (gap 0).

    The model goes to CPLEX as MPS (written by HiGHS, no hand-rolled
    format) and the solution comes back as CPLEX XML.  LPs stay on
    HiGHS (they are small and need duals).  ``N1_CPLEX_BIN`` (default:
    ``cplex`` on PATH, else the /opt/cplex install) and
    ``N1_CPLEX_THREADS`` (default 4) configure it; ``N1_REFERENCE_LOG=1``
    streams the CPLEX log.
    """
    if not any(model.integer):
        return _solve_highspy(model)
    exe = os.environ.get("N1_CPLEX_BIN") or shutil.which("cplex") or CPLEX_DEFAULT_BIN
    threads = int(os.environ.get("N1_CPLEX_THREADS", "4"))
    with tempfile.TemporaryDirectory(prefix="n1_cplex_") as tmp:
        mps = Path(tmp) / "model.mps"
        sol_path = Path(tmp) / "model.sol"
        _highs_with(model).writeModel(str(mps))
        cmd = [
            exe,
            "-c",
            f"read {mps}",
            f"set threads {threads}",
            "set mip tolerances mipgap 0",
            "set mip tolerances absmipgap 0",
            "set randomseed 0",
            "optimize",
            f"write {sol_path}",
            "quit",
        ]
        log = os.environ.get("N1_REFERENCE_LOG") == "1"
        subprocess.run(
            cmd,
            cwd=tmp,
            check=True,
            stdout=None if log else subprocess.DEVNULL,
        )
        if not sol_path.exists():
            return Solution(status="infeasible")
        return _read_cplex_sol(sol_path, len(model.cost))


def _read_cplex_sol(path: Path, ncols: int) -> Solution:
    """Primal values and objective of a CPLEX XML solution file."""
    root = ET.parse(path).getroot()
    header = root.find("header")
    if header is None or "optimal" not in header.get("solutionStatusString", ""):
        return Solution(status="infeasible")
    x = np.zeros(ncols)
    for var in root.iter("variable"):
        x[int(var.get("index", "0"))] = float(var.get("value", "0"))
    return Solution(
        status="optimal", objective=float(header.get("objectiveValue", "inf")), x=x
    )


def solve_model(model: Model, backend: str = "auto") -> Solution:
    """Solve with HiGHS (``highspy``, ``scipy``; ``auto`` = highspy first,
    the default) or, for large MILPs, ``cplex`` (owner policy: no HiGHS on
    large MIPs).  ``N1_REFERENCE_BACKEND`` overrides ``auto``."""
    if backend == "auto":
        # N1_REFERENCE_BACKEND=scipy forces the fallback (reproducibility).
        backend = os.environ.get("N1_REFERENCE_BACKEND") or (
            "highspy" if HAVE_HIGHSPY else "scipy"
        )
    if backend == "highspy":
        if not HAVE_HIGHSPY:
            raise RuntimeError("highspy is not installed")
        return _solve_highspy(model)
    if backend == "scipy":
        return _solve_scipy(model)
    if backend == "cplex":
        if not HAVE_HIGHSPY:
            raise RuntimeError("the cplex backend writes MPS with highspy")
        return _solve_cplex(model)
    raise ValueError(f"unknown backend {backend!r}")


# ── results ────────────────────────────────────────────────────────────


@dataclass
class PostFlow:
    """One (contingency, monitored line) pair."""

    contingency: str
    line: str
    flow: float
    limit: float
    rating_used: str
    dual: float = 0.0
    violation: float = 0.0

    @property
    def loading(self) -> float:
        """|flow| / limit."""
        return abs(self.flow) / self.limit if self.limit > 0 else math.inf

    @property
    def binding(self) -> bool:
        """The row is at its limit (within 1e-6 MW)."""
        return abs(self.flow) >= self.limit - 1e-6


@dataclass
class Result:
    """A reference solution."""

    case: str
    status: str
    objective: float = math.inf
    gen: dict[str, float] = field(default_factory=dict)
    shed: dict[str, float] = field(default_factory=dict)
    flow: dict[str, float] = field(default_factory=dict)
    lmp: dict[str, float] = field(default_factory=dict)
    post: list[PostFlow] = field(default_factory=list)
    skipped: list[str] = field(default_factory=list)
    built: dict[str, int] = field(default_factory=dict)
    penalty_cost: float = 0.0
    unique: dict[str, bool] = field(default_factory=dict)

    def binding_pairs(self) -> list[PostFlow]:
        """Post-contingency rows at their limit (or violated)."""
        return [p for p in self.post if p.binding]


def _check_contingencies(net: Network, ctgs: Sequence[Contingency]) -> None:
    names = {ln.name for ln in net.lines}
    for c in ctgs:
        missing = [n for n in c.lines if n not in names]
        if missing or not c.lines:
            raise ValueError(f"contingency {c.name}: unknown lines {missing}")


def solve_ptdf(
    net: Network,
    contingencies: Sequence[Contingency] = (),
    rating: str = "ste",
    penalty: float | None = None,
    limits: Sequence[FlowLimit] = (),
    backend: str = "auto",
    unique: bool = False,
) -> Result:
    """Preventive N-1 DC-OPF on rebuilt post-contingency PTDFs.

    Islanding contingencies are skipped (``Result.skipped``), the gtopt
    default.  With ``penalty`` [$/MWh] the post-contingency rows are
    soft: one violation column per row and direction.  ``unique`` also
    flags which generation / shedding / base-flow values are the same
    on the whole optimal face (``Result.unique``), so goldens never pin
    a degenerate (tie) value.
    """
    _check_contingencies(net, contingencies)
    idx = _bus_index(net)
    model = Model()
    dur = net.duration
    pcol = {g.name: model.var(g.pmin, g.pmax, g.cost * dur) for g in net.gens}
    scol = {d.name: model.var(0.0, d.p, net.voll * dur) for d in net.loads}
    load_bus = np.zeros(len(net.buses))
    for d in net.loads:
        load_bus[idx[d.bus]] += d.p
    model.row(
        {**{c: 1.0 for c in pcol.values()}, **{c: 1.0 for c in scol.values()}},
        load_bus.sum(),
        load_bus.sum(),
        ("balance",),
    )

    def flow_row(hrow: np.ndarray) -> tuple[dict[int, float], float]:
        coefs: dict[int, float] = {}
        for g in net.gens:
            coefs[pcol[g.name]] = coefs.get(pcol[g.name], 0.0) + hrow[idx[g.bus]]
        for d in net.loads:
            coefs[scol[d.name]] = coefs.get(scol[d.name], 0.0) + hrow[idx[d.bus]]
        return coefs, float(hrow @ load_bus)

    h0 = ptdf(net)
    for m, ln in enumerate(net.lines):
        coefs, shift = flow_row(h0[m])
        model.row(coefs, -ln.rate + shift, ln.rate + shift, ("base", h0[m]))
    for lim in limits:
        coefs, shift = {}, 0.0
        for name, a in lim.coefs:
            c, s = flow_row(h0[net.lines.index(net.line(name))])
            for k, v in c.items():
                coefs[k] = coefs.get(k, 0.0) + a * v
            shift += a * s
        hsum = sum(a * h0[net.lines.index(net.line(n))] for n, a in lim.coefs)
        model.row(coefs, lim.lo + shift, lim.hi + shift, ("limit", hsum))
    skipped: list[str] = []
    meta: list[tuple[int, Contingency, Line, float, str, int | None, int | None]] = []
    for ctg in contingencies:
        if n_islands(net, ctg.lines) != 1:
            skipped.append(ctg.name)
            continue
        hk = ptdf(net, ctg.lines)
        for m, ln in enumerate(net.lines):
            if ln.name in ctg.lines or not ln.monitored:
                continue
            limit, used = post_rating(ln, rating)
            coefs, shift = flow_row(hk[m])
            up = dn = None
            if penalty is not None:
                up = model.var(0.0, INF, penalty * dur)
                dn = model.var(0.0, INF, penalty * dur)
                coefs = {**coefs, up: -1.0, dn: 1.0}
            r = model.row(coefs, -limit + shift, limit + shift, ("ctg", hk[m]))
            meta.append((r, ctg, ln, limit, used, up, dn))
    sol = solve_model(model, backend)
    res = Result(case=net.name, status=sol.status, skipped=skipped)
    if sol.status != "optimal":
        return res
    x = sol.x
    res.objective = sol.objective
    res.gen = {g: float(x[c]) for g, c in pcol.items()}
    res.shed = {d: float(x[c]) for d, c in scol.items()}
    inj = injections(net, res.gen, res.shed)
    f0 = h0 @ inj
    res.flow = {ln.name: float(f0[m]) for m, ln in enumerate(net.lines)}
    duals = sol.row_dual if sol.row_dual is not None else np.zeros(len(model.rows))
    for r, ctg, ln, limit, used, up, dn in meta:
        flow = float(np.asarray(model.row_tag[r][1]) @ inj)
        viol = 0.0 if up is None or dn is None else float(x[up] + x[dn])
        res.penalty_cost += viol * (penalty or 0.0) * dur
        res.post.append(
            PostFlow(ctg.name, ln.name, flow, limit, used, float(duals[r]), viol)
        )
    # LMP_n = d obj / d load_n: balance dual + sum_r dual_r * H_r,n
    # (each flow row's bounds shift by H_r,n per MW of load at n).
    lmp = np.full(len(net.buses), float(duals[0]))
    for r, tag in enumerate(model.row_tag):
        if tag[0] == "balance" or duals[r] == 0.0:
            continue
        lmp += duals[r] * np.asarray(tag[1])
    res.lmp = {b: float(lmp[i] / dur) for i, b in enumerate(net.buses)}
    if unique:
        exprs: dict[str, dict[int, float]] = {}
        for gname, col in pcol.items():
            exprs[f"gen:{gname}"] = {col: 1.0}
        for dname, col in scol.items():
            exprs[f"shed:{dname}"] = {col: 1.0}
        for m, ln in enumerate(net.lines):
            exprs[f"flow:{ln.name}"] = model.rows[1 + m]
        res.unique = optimal_face_unique(model, sol.objective, exprs, backend)
    return res


def optimal_face_unique(
    model: Model,
    objective: float,
    exprs: dict[str, dict[int, float]],
    backend: str = "auto",
    tol: float = 1e-6,
) -> dict[str, bool]:
    """For each linear expression: is it constant on the optimal face?

    Adds ``cost x <= objective (1 + 1e-9) + 1e-7`` and minimises and
    maximises every expression (two LPs each; small cases only).
    """
    face = Model(
        cost=[0.0] * len(model.cost),
        col_lo=list(model.col_lo),
        col_hi=list(model.col_hi),
        integer=list(model.integer),
        rows=list(model.rows),
        row_lo=list(model.row_lo),
        row_hi=list(model.row_hi),
        row_tag=list(model.row_tag),
    )
    face.row(
        dict(enumerate(model.cost)),
        -INF,
        objective + abs(objective) * 1e-9 + 1e-7,
        ("face",),
    )
    out: dict[str, bool] = {}
    for key, coefs in exprs.items():
        vals = []
        for sign in (1.0, -1.0):
            face.cost = [0.0] * len(model.cost)
            for c, v in coefs.items():
                face.cost[c] = sign * v
            sol = solve_model(face, backend)
            vals.append(sign * sol.objective)
        out[key] = abs(vals[0] - vals[1]) <= tol * max(1.0, abs(vals[0]))
    return out


def check_dispatch(
    net: Network,
    gen: dict[str, float],
    shed: dict[str, float],
    contingencies: Sequence[Contingency],
    rating: str = "ste",
) -> list[PostFlow]:
    """Post-contingency flows of a GIVEN dispatch (the cheap DC check).

    Returns every (contingency, monitored line) pair; ``violation`` is
    the overload above the post-contingency limit.
    """
    inj = injections(net, gen, shed)
    out: list[PostFlow] = []
    for ctg in contingencies:
        if n_islands(net, ctg.lines) != 1:
            continue
        hk = ptdf(net, ctg.lines)
        for m, ln in enumerate(net.lines):
            if ln.name in ctg.lines or not ln.monitored:
                continue
            limit, used = post_rating(ln, rating)
            flow = float(hk[m] @ inj)
            out.append(
                PostFlow(
                    ctg.name,
                    ln.name,
                    flow,
                    limit,
                    used,
                    0.0,
                    max(0.0, abs(flow) - limit),
                )
            )
    return out


def big_m_span(net: Network, rating: str) -> float:
    """Valid angle-span bound: sum over corridors of ``x * limit``.

    Any simple path crosses a corridor at most once and each crossing
    has ``|dtheta| <= x * limit``, so the sum bounds every angle
    difference of any built, feasible state.
    """
    seen: dict[tuple[str, str], float] = {}
    for ln in net.lines:
        key = (min(ln.a, ln.b), max(ln.a, ln.b))
        limit = max(ln.rate, post_rating(ln, rating)[0])
        seen[key] = max(seen.get(key, 0.0), ln.x * limit)
    return float(sum(seen.values()))


BIG_M_MODES = ("span", "shortest_path")


def big_m_paths(
    net: Network, out: Iterable[str], base: bool, rating: str
) -> dict[tuple[str, str], float]:
    """Angle bound per candidate corridor: the shortest path between its
    ends over the existing lines of the state (weights ``x * limit``).

    Every feasible state contains those lines, and along the path each
    ``|dtheta| <= x * limit``, so it bounds ``|theta_a - theta_b|`` (the
    disjunctive row of an unbuilt candidate).  Corridors whose ends are
    not joined by existing lines are left out (the caller uses the span).
    """
    idx = _bus_index(net)
    skip = set(out)
    n = len(net.buses)
    weight: dict[tuple[int, int], float] = {}
    for ln in net.lines:
        if ln.candidate or ln.name in skip or (not base and not ln.monitored):
            continue
        limit = ln.rate if base else post_rating(ln, rating)[0]
        key = (min(idx[ln.a], idx[ln.b]), max(idx[ln.a], idx[ln.b]))
        w = ln.x * limit
        weight[key] = min(weight.get(key, INF), w)
    adj = lil_matrix((n, n))
    for (i, j), w in weight.items():
        adj[i, j] = adj[j, i] = max(w, 1e-12)
    ends = sorted({idx[ln.a] for ln in net.lines if ln.candidate})
    if not ends:
        return {}
    dist = dijkstra(adj.tocsr(), directed=False, indices=ends)
    row = {b: r for r, b in enumerate(ends)}
    out_m: dict[tuple[str, str], float] = {}
    for ln in net.lines:
        if ln.candidate:
            d = float(dist[row[idx[ln.a]], idx[ln.b]])
            if math.isfinite(d):
                out_m[(ln.a, ln.b)] = d
    return out_m


def solve_copies(
    net: Network,
    contingencies: Sequence[Contingency] = (),
    rating: str = "ste",
    redispatch: bool = False,
    skip_islanding: bool | None = None,
    backend: str = "auto",
    plan_unique: bool = False,
    big_m: str = "span",
) -> Result:
    """N-1 DC-OPF / N-1 TEP with one explicit angle network per state.

    Candidate lines (``Line.candidate``) get a shared 0/1 build variable,
    the disjunctive KVL row ``|f - dtheta/x| <= M (1 - y)`` and the
    capacity row ``|f| <= limit * y`` in every state.  ``redispatch``
    gives every contingency state its own generation and shedding (the
    "with generation rescheduling" literature variant); otherwise the
    injections are shared (preventive).  ``skip_islanding`` defaults to
    True without candidates (gtopt default) and False with candidates
    (an islanding state is then simply infeasible, as in the TEP
    literature).  ``plan_unique`` re-solves with a no-good cut on the
    build vector and sets ``Result.unique["plan"]``: True when no other
    plan (up to the order of parallel candidates, fixed by the symmetry
    rows) reaches the optimal cost.  ``big_m``: ``span`` (default, one
    global bound, :func:`big_m_span`) or ``shortest_path`` (per state and
    corridor, :func:`big_m_paths`; same optimum, tighter relaxation).
    """
    if big_m not in BIG_M_MODES:
        raise ValueError(f"unknown big_m {big_m!r}")
    _check_contingencies(net, contingencies)
    has_cand = any(ln.candidate for ln in net.lines)
    if skip_islanding is None:
        skip_islanding = not has_cand
    dur = net.duration
    model = Model()
    span = big_m_span(net, rating)
    ycol = {
        ln.name: model.var(0.0, 1.0, ln.cost, integer=True)
        for ln in net.lines
        if ln.candidate
    }
    # Symmetry breaking: parallel identical candidates are built in order.
    groups: dict[tuple, list[str]] = {}
    for ln in net.lines:
        if ln.candidate:
            groups.setdefault((ln.a, ln.b, ln.x, ln.rate, ln.cost), []).append(ln.name)
    for names in groups.values():
        for first, second in itertools.pairwise(names):
            model.row({ycol[first]: 1.0, ycol[second]: -1.0}, 0.0, INF, ("sym",))
    states: list[Contingency | None] = [None]
    skipped: list[str] = []
    for cand in contingencies:
        if skip_islanding and n_islands(net, cand.lines) != 1:
            skipped.append(cand.name)
            continue
        states.append(cand)
    pcols: list[dict[str, int]] = []
    scols: list[dict[str, int]] = []
    fcols: list[dict[str, int]] = []
    for s, state in enumerate(states):
        # Contingency states: generation is free (only the base case is
        # dispatched), shedding keeps its price so it is a last resort.
        weight = 1.0 if s == 0 else 0.0
        if s == 0 or redispatch:
            pcol = {
                g.name: model.var(g.pmin, g.pmax, weight * g.cost * dur)
                for g in net.gens
            }
            scol = {d.name: model.var(0.0, d.p, net.voll * dur) for d in net.loads}
        else:
            pcol, scol = pcols[0], scols[0]
        pcols.append(pcol)
        scols.append(scol)
        theta = {
            b: model.var(0.0, 0.0) if b == net.ref else model.var(-INF, INF)
            for b in net.buses
        }
        out = set(state.lines) if state else set()
        paths = (
            big_m_paths(net, out, s == 0, rating) if big_m == "shortest_path" else {}
        )
        fcol: dict[str, int] = {}
        for ln in net.lines:
            if ln.name in out:
                continue
            limit = ln.rate if s == 0 else post_rating(ln, rating)[0]
            if s and not ln.monitored:
                limit = INF
            f = model.var(-INF, INF)
            fcol[ln.name] = f
            kvl = {f: ln.x, theta[ln.a]: -1.0, theta[ln.b]: 1.0}
            if ln.candidate:
                y = ycol[ln.name]
                big = paths.get((ln.a, ln.b), span + ln.x * ln.rate)
                model.row({**kvl, y: big}, -INF, big, ("kvl", s, ln.name))
                model.row({**kvl, y: -big}, -big, INF, ("kvl", s, ln.name))
                cap = min(limit, ln.rate * 1e6)
                model.row({f: 1.0, y: -cap}, -INF, 0.0, ("cap", s, ln.name))
                model.row({f: 1.0, y: cap}, 0.0, INF, ("cap", s, ln.name))
            else:
                model.row(kvl, 0.0, 0.0, ("kvl", s, ln.name))
                model.row({f: 1.0}, -limit, limit, ("cap", s, ln.name))
        fcols.append(fcol)
        for b in net.buses:
            coefs: dict[int, float] = {}
            for g in net.gens:
                if g.bus == b:
                    coefs[pcol[g.name]] = 1.0
            for d in net.loads:
                if d.bus == b:
                    coefs[scol[d.name]] = 1.0
            for ln in net.lines:
                if ln.name in fcol:
                    if ln.a == b:
                        coefs[fcol[ln.name]] = coefs.get(fcol[ln.name], 0.0) - 1.0
                    if ln.b == b:
                        coefs[fcol[ln.name]] = coefs.get(fcol[ln.name], 0.0) + 1.0
            load = sum(d.p for d in net.loads if d.bus == b)
            model.row(coefs, load, load, ("bal", s, b))
    sol = solve_model(model, backend)
    res = Result(case=net.name, status=sol.status, skipped=skipped)
    if sol.status != "optimal":
        return res
    x = sol.x
    res.objective = sol.objective
    res.gen = {g: float(x[c]) for g, c in pcols[0].items()}
    res.shed = {d: float(x[c]) for d, c in scols[0].items()}
    res.flow = {name: float(x[c]) for name, c in fcols[0].items()}
    res.built = {name: round(x[c]) for name, c in ycol.items()}
    if plan_unique and ycol:
        res.unique["plan"] = _plan_unique(model, ycol, res, backend)
    for s, state in enumerate(states[1:], start=1):
        assert state is not None
        for ln in net.lines:
            if ln.name not in fcols[s] or not ln.monitored:
                continue
            if ln.candidate and not res.built[ln.name]:
                continue
            limit, used = post_rating(ln, rating)
            res.post.append(
                PostFlow(state.name, ln.name, float(x[fcols[s][ln.name]]), limit, used)
            )
    return res


def _plan_unique(model: Model, ycol: dict[str, int], res: Result, backend: str) -> bool:
    """No alternative build vector with the same cost (no-good cut)."""
    ones = [ycol[n] for n, b in res.built.items() if b]
    coefs = {c: (-1.0 if c in ones else 1.0) for c in ycol.values()}
    model.row(coefs, 1.0 - len(ones), INF, ("nogood",))
    alt = solve_model(model, backend)
    tol = 1e-6 * max(1.0, abs(res.objective))
    return alt.status != "optimal" or alt.objective > res.objective + tol


def build(net: Network, built: dict[str, int]) -> Network:
    """The network with the built candidates as existing lines."""
    lines = []
    for ln in net.lines:
        if ln.candidate:
            if built.get(ln.name):
                lines.append(dataclasses.replace(ln, candidate=False, cost=0.0))
        else:
            lines.append(ln)
    return net.replace_lines(lines)


def pandapower_post_flows(
    net: Network,
    gen: dict[str, float],
    shed: dict[str, float],
    contingencies: Sequence[Contingency],
) -> dict[tuple[str, str], float]:
    """Post-contingency flows of a dispatch from pandapower ``rundcpp``.

    Every branch becomes an impedance-only line at 1 kV-free per-unit
    data (``x`` in ohm on a 100 kV / 100 MVA base); the slack absorbs
    nothing because the injections balance.  Keys ``(ctg, line)``; the
    base case is ``("", line)``.
    """
    # pylint: disable=import-outside-toplevel
    import pandapower as pp

    vn = 100.0
    zbase = vn**2 / 100.0
    out: dict[tuple[str, str], float] = {}
    inj = injections(net, gen, shed)
    for ctg in [Contingency("", ())] + [
        c for c in contingencies if n_islands(net, c.lines) == 1
    ]:
        pnet = pp.create_empty_network(sn_mva=100.0)
        bus = {b: pp.create_bus(pnet, vn_kv=vn, name=b) for b in net.buses}
        pp.create_ext_grid(pnet, bus[net.ref])
        for i, b in enumerate(net.buses):
            if b != net.ref and inj[i] != 0.0:
                pp.create_sgen(pnet, bus[b], p_mw=float(inj[i]))
        lidx = {}
        for ln in net.lines:
            if ln.name in ctg.lines:
                continue
            lidx[ln.name] = pp.create_line_from_parameters(
                pnet,
                bus[ln.a],
                bus[ln.b],
                length_km=1.0,
                r_ohm_per_km=0.0,
                x_ohm_per_km=ln.x * zbase,
                c_nf_per_km=0.0,
                max_i_ka=1e3,
                name=ln.name,
            )
        pp.rundcpp(pnet)
        for name, li in lidx.items():
            out[(ctg.name, name)] = float(pnet.res_line.at[li, "p_from_mw"])
    return out
