# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Exact AC power flow of a radial configuration (shared Newton flow).

The reconfiguration literature reports the losses and the minimum voltage
of a configuration from a full AC power flow with constant-power loads
and the substation at 1 p.u.; this module computes the same numbers so
the configuration gtopt chooses with LinDistFlow can be scored exactly
as the papers score theirs.  It is independent of gtopt's own
``ldf_ac_check`` (which the run also reads, as a cross-check).  The
solve is :mod:`gtopt_shared.acflow` (MATPOWER's Newton) on the closed
branches; this module checks the configuration is a spanning tree and
reports the scores.
"""

from __future__ import annotations

from collections import deque
from collections.abc import Iterable
from dataclasses import dataclass

import numpy as np

from gtopt_shared.acflow import build_model, newton

from .matpower import MpCase


@dataclass(frozen=True)
class AcResult:
    """Losses [kW, kVAr], voltages [p.u.] and the Newton iteration count."""

    loss_kw: float
    loss_kvar: float
    vmin: float
    vmin_bus: int
    voltages: dict[int, float]
    iterations: int


class NotRadialError(ValueError):
    """The closed branches do not form a spanning tree."""


def closed_branches(case: MpCase, open_branches: Iterable[int]) -> list[int]:
    """1-based indices of every branch not in ``open_branches``."""
    opened = set(open_branches)
    unknown = opened - {br.index for br in case.branches}
    if unknown:
        raise ValueError(f"unknown branch indices {sorted(unknown)}")
    return [br.index for br in case.branches if br.index not in opened]


def _tree(
    case: MpCase, closed: Iterable[int]
) -> tuple[list[int], dict[int, tuple[int, int]]]:
    """BFS order from the slack and ``bus -> (parent bus, branch index)``."""
    by_index = {br.index: br for br in case.branches}
    adj: dict[int, list[tuple[int, int]]] = {b.bus_id: [] for b in case.buses}
    closed_list = list(closed)
    for idx in closed_list:
        br = by_index[idx]
        adj[br.f_bus].append((br.t_bus, idx))
        adj[br.t_bus].append((br.f_bus, idx))
    root = case.slack.bus_id
    order = [root]
    parent: dict[int, tuple[int, int]] = {}
    seen = {root}
    queue = deque([root])
    while queue:
        bus = queue.popleft()
        for nxt, idx in adj[bus]:
            if nxt in seen:
                if parent.get(bus, (None, None))[1] != idx:
                    raise NotRadialError(f"{case.name}: loop through branch {idx}")
                continue
            seen.add(nxt)
            parent[nxt] = (bus, idx)
            order.append(nxt)
            queue.append(nxt)
    if len(seen) != len(case.buses):
        missing = sorted(set(adj) - seen)
        raise NotRadialError(f"{case.name}: buses not supplied {missing[:10]}")
    return order, parent


def radial_power_flow(
    case: MpCase,
    open_branches: Iterable[int],
    *,
    v_source: float = 1.0,
    tol: float = 1e-11,
    max_iter: int = 30,
) -> AcResult:
    """AC power flow with ``open_branches`` (1-based) open.

    Constant-power loads, the slack bus at ``v_source`` p.u.; ``tol``
    is the Newton mismatch [p.u.].  Raises :class:`NotRadialError` when
    the remaining branches are not a tree and ``RuntimeError`` when the
    Newton does not converge in ``max_iter`` (voltage collapse).
    """
    closed = closed_branches(case, open_branches)
    order, _ = _tree(case, closed)
    by_index = {br.index: br for br in case.branches}
    kv = case.slack.base_kv
    z_base = kv * kv / case.base_mva
    slack = case.slack.bus_id
    net = {
        "options": {"s_base": case.base_mva},
        "bus_array": [
            {"uid": b.bus_id, **({"type": "slack"} if b.bus_id == slack else {})}
            for b in case.buses
        ],
        "line_array": [
            {
                "uid": idx,
                "bus_a": by_index[idx].f_bus,
                "bus_b": by_index[idx].t_bus,
                "r": by_index[idx].r_ohm / z_base,
                "x": by_index[idx].x_ohm / z_base,
            }
            for idx in closed
        ],
        "generator_array": [{"uid": 1, "bus": slack, "pgen": 0.0, "v_set": v_source}],
        "demand_array": [
            {
                "uid": b.bus_id,
                "bus": b.bus_id,
                "p": b.pd_kw / 1000.0,
                "q": b.qd_kvar / 1000.0,
            }
            for b in case.buses
        ],
    }
    model = build_model(net)
    res = newton(model, tol=tol, max_it=max_iter)
    if not res.converged:
        raise RuntimeError(f"{case.name}: power flow did not converge in {max_iter}")
    # series losses = net injection of every bus (no shunts in the feeder)
    loss = complex(np.sum(res.v * np.conj(model.ybus @ res.v)))
    mags = {bus: float(abs(res.v[model.index[bus]])) for bus in order}
    vmin_bus = min(mags, key=lambda b: mags[b])
    scale = case.base_mva * 1000.0
    return AcResult(
        loss_kw=loss.real * scale,
        loss_kvar=loss.imag * scale,
        vmin=mags[vmin_bus],
        vmin_bus=vmin_bus,
        voltages=mags,
        iterations=res.iterations,
    )
