# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Newton AC power flow of a network-case dict (numpy / scipy), shared by
the converters (pf2gtopt OLTC adjustment, mpdist2gtopt radial scoring).

Input: gtopt-stability's ``NetworkCase`` layout (``<case>.net.json``):

- ``bus_array``: ``uid``, ``type`` (``"slack"``), ``g_shunt`` /
  ``b_shunt`` [MW / MVAr at 1 p.u.];
- ``line_array``: ``bus_a``, ``bus_b``, ``r``, ``x``, ``b`` [p.u. of
  ``s_base``], ``tap`` / ``shift`` [deg] at ``bus_a`` (MATPOWER branch
  model), ``active``;
- ``generator_array``: ``bus``, ``pgen`` [MW], ``v_set`` (PV) or
  ``qgen`` [MVAr] (PQ), optional ``qmin`` / ``qmax`` [MVAr];
- ``demand_array``: ``bus``, ``p``, ``q`` [MW, MVAr].

:func:`newton` is MATPOWER's polar full Newton (``newtonpf``) with a
sparse Jacobian.  :func:`solve` adds the reactive limits (a PV bus whose
units leave [Σqmin, Σqmax] becomes PQ at that limit, opt-in) and an
outer loop (:class:`OuterLoop`: e.g. tap changers) re-solved warm until
it stops changing the case; a re-solve that diverges is undone.
"""

from __future__ import annotations

import math
from collections.abc import Mapping
from dataclasses import dataclass, field
from typing import Any, Protocol

import numpy as np
import scipy.sparse as sp
import scipy.sparse.linalg as spla

PQ, PV, SLACK = 1, 2, 3


@dataclass
class AcModel:
    """Admittance matrix, injections and bus types of a network case."""

    ybus: sp.csr_matrix
    sbus: np.ndarray  #: scheduled net injections [p.u.]
    kind: np.ndarray  #: PQ, PV or SLACK per row
    v0: np.ndarray  #: start magnitudes (v_set at PV buses)
    index: dict[int, int]  #: bus uid -> row
    s_base: float
    #: PV rows: (Σqmin, Σqmax) [p.u.] of their voltage-controlling units
    q_range: dict[int, tuple[float, float]] = field(default_factory=dict)
    #: PV rows: Q [p.u.] already scheduled there (loads, PQ units)
    q_fixed: dict[int, float] = field(default_factory=dict)


@dataclass
class AcResult:
    """Complex bus voltages [p.u.] and the run statistics."""

    v: np.ndarray
    iterations: int
    mismatch: float  #: largest |mismatch| [p.u.]
    converged: bool
    index: dict[int, int] = field(default_factory=dict)  #: bus uid -> row
    #: bus uid -> Q [MVAr] of the PV buses held at a reactive limit
    q_held: dict[int, float] = field(default_factory=dict)
    outer_rounds: int = 0

    def vm(self, uid: int) -> float:
        """Voltage magnitude [p.u.] of bus ``uid``."""
        return float(abs(self.v[self.index[uid]]))


class OuterLoop(Protocol):
    """An outer control loop around the power flow."""

    def step(self, result: AcResult) -> bool:
        """Change the case after a converged ``result``; True = re-solve."""

    def undo(self) -> None:
        """Revert the last :meth:`step` (its re-solve diverged)."""


def _shunts(buses: list[dict[str, Any]], s_base: float) -> np.ndarray:
    return (
        np.array(
            [
                complex(float(b.get("g_shunt") or 0.0), float(b.get("b_shunt") or 0.0))
                for b in buses
            ],
            dtype=complex,
        )
        / s_base
    )


def _ybus(case: dict[str, Any], index: dict[int, int], s_base: float) -> sp.csr_matrix:
    nb = len(index)
    rows: list[int] = []
    cols: list[int] = []
    vals: list[complex] = []
    for ln in case.get("line_array", []):
        if ln.get("active") is False:
            continue
        f, t = index[ln["bus_a"]], index[ln["bus_b"]]
        z = complex(float(ln["r"]), float(ln["x"]))
        ys = 1.0 / (z if abs(z) >= 1e-9 else 1e-6j)
        tap = float(ln.get("tap") or 1.0)
        a = tap * np.exp(1j * np.deg2rad(float(ln.get("shift") or 0.0)))
        ytt = ys + 0.5j * float(ln.get("b") or 0.0)
        rows += [f, f, t, t]
        cols += [f, t, f, t]
        vals += [ytt / (tap * tap), -ys / np.conj(a), -ys / a, ytt]
    rows += list(range(nb))
    cols += list(range(nb))
    vals += list(_shunts(case["bus_array"], s_base))
    return sp.csr_matrix((vals, (rows, cols)), shape=(nb, nb))


def build_model(
    case: dict[str, Any], held: Mapping[int, float] | None = None
) -> AcModel:
    """The model of ``case``; ``held`` = bus uid -> Q [MVAr] of PV buses
    turned PQ at a reactive limit."""
    s_base = float(case.get("options", {}).get("s_base") or 100.0)
    buses = case["bus_array"]
    index = {int(b["uid"]): i for i, b in enumerate(buses)}
    nb = len(buses)
    sbus = np.zeros(nb, dtype=complex)
    kind = np.array([SLACK if b.get("type") == "slack" else PQ for b in buses])
    v0 = np.ones(nb)
    qmin = np.zeros(nb)
    qmax = np.zeros(nb)
    for d in case.get("demand_array", []):
        sbus[index[d["bus"]]] -= complex(float(d["p"]), float(d.get("q") or 0.0))
    for g in case.get("generator_array", []):
        i = index[g["bus"]]
        if g.get("v_set") is not None or kind[i] == SLACK:
            if kind[i] != SLACK:
                kind[i] = PV
            if g.get("v_set") is not None:
                v0[i] = float(g["v_set"])
            sbus[i] += float(g["pgen"])
            lo, hi = g.get("qmin"), g.get("qmax")
            qmin[i] += -math.inf if lo is None else float(lo)
            qmax[i] += math.inf if hi is None else float(hi)
        else:
            sbus[i] += complex(float(g["pgen"]), float(g.get("qgen") or 0.0))
    q_range: dict[int, tuple[float, float]] = {}
    q_fixed: dict[int, float] = {}
    for i in np.flatnonzero(kind == PV):
        q_range[int(i)] = (qmin[i] / s_base, qmax[i] / s_base)
        q_fixed[int(i)] = float(sbus[i].imag) / s_base
    for uid, q in (held or {}).items():
        i = index[uid]
        kind[i] = PQ
        sbus[i] += 1j * q
    return AcModel(
        _ybus(case, index, s_base),
        sbus / s_base,
        kind,
        v0,
        index,
        s_base,
        q_range,
        q_fixed,
    )


def newton(
    model: AcModel,
    v_start: np.ndarray | None = None,
    tol: float = 1e-8,
    max_it: int = 30,
) -> AcResult:
    """Polar full Newton from ``v_start`` (default: flat angles, ``v0``);
    the PV magnitudes are kept from ``v0``."""
    ybus, sbus, kind = model.ybus, model.sbus, model.kind
    if v_start is None:
        v = model.v0.astype(complex)
    else:
        v = np.asarray(v_start, dtype=complex).copy()
        fixed = kind != PQ
        v[fixed] = model.v0[fixed] * np.exp(1j * np.angle(v[fixed]))
    pv = np.flatnonzero(kind == PV)
    pq = np.flatnonzero(kind == PQ)
    pvpq = np.r_[pv, pq]
    err = math.inf
    for it in range(max_it + 1):
        mis = v * np.conj(ybus @ v) - sbus
        f = np.r_[mis[pvpq].real, mis[pq].imag]
        err = float(np.max(np.abs(f))) if f.size else 0.0
        if err < tol:
            return AcResult(v, it, err, True, model.index)
        if not math.isfinite(err) or it == max_it:
            break
        ibus = ybus @ v
        dv = sp.diags(v)
        dvn = sp.diags(v / np.abs(v))
        ds_dva = 1j * dv @ np.conj(sp.diags(ibus) - ybus @ dv)
        ds_dvm = dv @ np.conj(ybus @ dvn) + np.conj(sp.diags(ibus)) @ dvn
        jac = sp.bmat(
            [
                [ds_dva[pvpq][:, pvpq].real, ds_dvm[pvpq][:, pq].real],
                [ds_dva[pq][:, pvpq].imag, ds_dvm[pq][:, pq].imag],
            ],
            format="csc",
        )
        dx = -spla.spsolve(jac, f)
        va = np.angle(v)
        vm = np.abs(v)
        va[pvpq] += dx[: len(pvpq)]
        vm[pq] += dx[len(pvpq) :]
        v = vm * np.exp(1j * va)
    return AcResult(v, max_it, err, False, model.index)


def _q_violations(model: AcModel, res: AcResult) -> dict[int, float]:
    """Row -> limit [p.u.] of the PV buses whose units are past a limit."""
    q_inj = (res.v * np.conj(model.ybus @ res.v)).imag
    out: dict[int, float] = {}
    for i, (lo, hi) in model.q_range.items():
        q_units = q_inj[i] - model.q_fixed[i]
        if q_units > hi + 1e-9:
            out[i] = hi
        elif q_units < lo - 1e-9:
            out[i] = lo
    return out


def _solve_q(
    case: dict[str, Any],
    v_start: np.ndarray | None,
    held: dict[int, float],
    *,
    q_limits: bool,
    tol: float,
    max_it: int,
) -> AcResult:
    """Newton; with ``q_limits`` PV -> PQ switches until none is past."""
    model = build_model(case, held)
    res = newton(model, v_start, tol, max_it)
    uid_of = {i: uid for uid, i in model.index.items()}
    while q_limits and res.converged:
        over = _q_violations(model, res)
        if not over:
            break
        for i, q in over.items():
            held[uid_of[i]] = q * model.s_base
        model = build_model(case, held)
        res = newton(model, res.v, tol, max_it)
    res.q_held = dict(held)
    return res


def solve(  # pylint: disable=too-many-arguments
    case: dict[str, Any],
    v_start: np.ndarray | None = None,
    *,
    q_limits: bool = False,
    outer: OuterLoop | None = None,
    max_outer: int = 60,
    tol: float = 1e-8,
    max_it: int = 30,
) -> AcResult:
    """Power flow of ``case`` with the reactive limits (``q_limits``) and
    an outer loop: after every converged solution ``outer.step`` may
    change ``case``; it is re-solved warm (at most ``max_outer`` rounds).
    A diverging re-solve is undone (``outer.undo``) and the last
    converged solution returned.  ``outer_rounds`` = steps taken."""
    res = _solve_q(case, v_start, {}, q_limits=q_limits, tol=tol, max_it=max_it)
    if outer is None or not res.converged:
        return res
    for rounds in range(1, max_outer + 1):
        if not outer.step(res):
            break
        trial = _solve_q(
            case, res.v, dict(res.q_held), q_limits=q_limits, tol=tol, max_it=max_it
        )
        if not trial.converged:
            outer.undo()
            break
        res = trial
        res.outer_rounds = rounds
    return res
