# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Exact AC power flow of a radial configuration (backward/forward sweep).

The reconfiguration literature reports the losses and the minimum voltage
of a configuration from a full AC power flow with constant-power loads
and the substation at 1 p.u.; this module computes the same numbers so
the configuration gtopt chooses with LinDistFlow can be scored exactly
as the papers score theirs.  It is independent of gtopt's own
``ldf_ac_check`` (which the run also reads, as a cross-check).
"""

from __future__ import annotations

from collections import deque
from collections.abc import Iterable
from dataclasses import dataclass

from .matpower import MpCase


@dataclass(frozen=True)
class AcResult:
    """Losses [kW, kVAr], voltages [p.u.] and the sweep's iteration count."""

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
    tol: float = 1e-12,
    max_iter: int = 200,
) -> AcResult:
    """AC power flow with ``open_branches`` (1-based) open.

    Constant-power loads, the slack bus at ``v_source`` p.u.; raises
    :class:`NotRadialError` when the remaining branches are not a tree
    and ``RuntimeError`` when the sweep does not converge (voltage
    collapse).
    """
    order, parent = _tree(case, closed_branches(case, open_branches))
    by_index = {br.index: br for br in case.branches}
    kv = case.slack.base_kv
    z_base = kv * kv / case.base_mva
    s_load = {
        b.bus_id: complex(b.pd_kw, b.qd_kvar) / 1000.0 / case.base_mva
        for b in case.buses
    }
    z = {
        bus: complex(by_index[idx].r_ohm, by_index[idx].x_ohm) / z_base
        for bus, (_, idx) in parent.items()
    }
    volt = {bus: complex(v_source, 0.0) for bus in order}
    current: dict[int, complex] = {}
    iterations = 0
    for iterations in range(1, max_iter + 1):  # noqa: B007 - reported below
        current = {bus: (s_load[bus] / volt[bus]).conjugate() for bus in order}
        for bus in reversed(order[1:]):  # backward: branch currents
            current[parent[bus][0]] += current[bus]
        delta = 0.0
        for bus in order[1:]:  # forward: voltages
            new = volt[parent[bus][0]] - z[bus] * current[bus]
            delta = max(delta, abs(new - volt[bus]))
            volt[bus] = new
        if delta < tol:
            break
    else:
        raise RuntimeError(f"{case.name}: sweep did not converge in {max_iter}")
    loss = sum(z[bus] * abs(current[bus]) ** 2 for bus in order[1:])
    mags = {bus: abs(v) for bus, v in volt.items()}
    vmin_bus = min(mags, key=lambda b: mags[b])
    scale = case.base_mva * 1000.0
    return AcResult(
        loss_kw=loss.real * scale,
        loss_kvar=loss.imag * scale,
        vmin=mags[vmin_bus],
        vmin_bus=vmin_bus,
        voltages=mags,
        iterations=iterations,
    )
