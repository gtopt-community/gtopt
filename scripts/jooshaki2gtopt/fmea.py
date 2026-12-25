# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Closed-form FMEA indices of one radial configuration.

The same model as gtopt's ``reliability_mode = "radial_flow"`` (Jooshaki
et al., IEEE TSG 2020): a failure of section l (rate λ_l [1/yr]) cuts
the whole feeder at its breaker; the customers upstream of l are
restored after the switching time, the ones downstream after the repair
time; no back-feeding.  Used to check a published configuration against
the paper's indices without a solver, and by the tests.
"""

from __future__ import annotations

from collections import deque
from dataclasses import dataclass

from .reader import Branch, Network


@dataclass(frozen=True)
class Indices:
    """EENS [MWh/yr], SAIDI [h/(cust·yr)], SAIFI [int./(cust·yr)]."""

    eens: float
    saidi: float
    saifi: float


def fmea(
    net: Network,
    open_branches: set[str],
    *,
    repair_time_per_km: float | None = None,
    substations: list[str] | None = None,
) -> Indices:
    """Indices of ``net`` with ``open_branches`` (and every tie) open.

    Raises ``ValueError`` when the closed sections are not a spanning
    forest rooted at the substations.
    """
    subs = set(substations or net.substations)
    closed = [b for b in net.branches if not b.tie and b.name not in open_branches]
    adj: dict[str, list[tuple[str, Branch]]] = {}
    for b in closed:
        adj.setdefault(b.bus_a, []).append((b.bus_b, b))
        adj.setdefault(b.bus_b, []).append((b.bus_a, b))
    parent: dict[str, tuple[str, Branch]] = {}
    order: list[str] = []
    seen = set(subs)
    queue = deque(sorted(subs))
    while queue:
        x = queue.popleft()
        for y, b in adj.get(x, []):
            if y in seen:
                if parent.get(x, (None, None))[1] is not b:
                    raise ValueError(f"loop through section {b.name}")
                continue
            seen.add(y)
            parent[y] = (x, b)
            order.append(y)
            queue.append(y)
    load = {n.name: n.load_mw for n in net.nodes if n.name not in subs}
    cust = {n.name: n.customers for n in net.nodes if n.name not in subs}
    unreached = sorted(set(load) - seen)
    if unreached:
        raise ValueError(f"buses not supplied: {', '.join(unreached)}")
    down_p = dict.fromkeys(order, 0.0)
    down_n = dict.fromkeys(order, 0.0)
    for x in reversed(order):
        down_p[x] += load.get(x, 0.0)
        down_n[x] += cust.get(x, 0.0)
        up = parent[x][0]
        if up not in subs:
            down_p[up] += down_p[x]
            down_n[up] += down_n[x]

    def head(x: str) -> str:
        while parent[x][0] not in subs:
            x = parent[x][0]
        return x

    eens = cid = ci = 0.0
    for x in order:
        b = parent[x][1]
        lam = b.failure_rate_yr or 0.0
        t_r = b.repair_h or 0.0
        if repair_time_per_km is not None:
            t_r = repair_time_per_km * (b.length_km or 1.0)
        t_sw = b.switching_h or 0.0
        h = head(x)
        eens += lam * (t_r * down_p[x] + t_sw * (down_p[h] - down_p[x]))
        cid += lam * (t_r * down_n[x] + t_sw * (down_n[h] - down_n[x]))
        ci += lam * down_n[h]
    total_n = sum(cust.values())
    return Indices(eens=eens, saidi=cid / total_n, saifi=ci / total_n)


def remove_switches(net: Network, repair_time_per_km: float | None = None) -> None:
    """No sectionalizing switch anywhere: the switching time of every
    section becomes its repair time, so a fault interrupts its whole
    feeder until the repair (the "no switch, no tie line" Case III of
    Jooshaki et al., TSG 2021)."""
    for b in net.branches:
        if b.tie:
            continue
        if repair_time_per_km is not None:
            b.switching_h = repair_time_per_km * (b.length_km or 1.0)
        else:
            b.switching_h = b.repair_h
