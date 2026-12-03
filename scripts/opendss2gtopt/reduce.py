# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Series reduction of a radial network (fewer LinDistFlow buses).

A bus with exactly two incident line sections and nothing attached
(no load, generator, storage or capacitor; not the source) carries the
same current through both sections, so the two sections are one series
impedance ``z1 + z2`` -- exact in AC as well as in LinDistFlow, and its
voltage lies between the voltages of its neighbours (a linear drop
along the chain), so the voltage limits at the chain ends bound it too.
Merging repeats until no such bus is left.

The merged section keeps the first section's name (its ``members``
list the merged ones), the sum of ohms, charging and length, and the
smallest rating.  Line charging of the removed bus moves to the chain
ends (half each), a small approximation.  Transformers, switches and
regulators are never merged.
"""

from __future__ import annotations

from collections import defaultdict

from .network import NetBranch, Network


def _min_rating(a: float | None, b: float | None) -> float | None:
    vals = [v for v in (a, b) if v]
    return min(vals) if vals else None


def reduce_series(net: Network) -> int:
    """Merge the series line sections of *net* in place; return the
    number of buses removed."""
    attached = {net.source_bus}
    for group in (net.loads, net.generators, net.storages, net.capacitors):
        attached |= {inj.bus for inj in group}
    removed = 0
    changed = True
    while changed:
        changed = False
        incident: dict[str, list[NetBranch]] = defaultdict(list)
        for br in net.branches:
            incident[br.bus_a].append(br)
            incident[br.bus_b].append(br)
        for bus, brs in incident.items():
            if bus in attached or len(brs) != 2:
                continue
            b1, b2 = brs
            if b1 is b2 or any(
                b.kind != "line"
                or b.normally_open
                or b.regulator is not None
                or abs(b.tap - 1.0) > 1e-12
                for b in brs
            ):
                continue
            if abs(b1.kv - b2.kv) > 1e-9 * max(b1.kv, b2.kv):
                continue
            end1 = b1.bus_a if b1.bus_b == bus else b1.bus_b
            end2 = b2.bus_a if b2.bus_b == bus else b2.bus_b
            if end1 == end2:
                continue  # a loop of two sections: leave it
            lengths = [b.length_m for b in brs if b.length_m is not None]
            merged = NetBranch(
                name=b1.name,
                kind="line",
                bus_a=end1,
                bus_b=end2,
                kv=b1.kv,
                r=b1.r + b2.r,
                x=b1.x + b2.x,
                nphases=min(b1.nphases, b2.nphases),
                rating_mva=_min_rating(b1.rating_mva, b2.rating_mva),
                emerg_mva=_min_rating(b1.emerg_mva, b2.emerg_mva),
                charging_mvar=b1.charging_mvar + b2.charging_mvar,
                length_m=sum(lengths) if lengths else None,
                members=[
                    *(b1.members or [b1.name]),
                    *(b2.members or [b2.name]),
                ],
            )
            idx = net.branches.index(b1)
            net.branches[idx] = merged
            net.branches.remove(b2)
            net.buses.pop(bus, None)
            removed += 1
            changed = True
            break  # incidence changed: rebuild it
    return removed
