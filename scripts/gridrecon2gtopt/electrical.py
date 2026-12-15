# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Conductors, impedances and loads of a reconstructed feeder.

Conductor catalogue (ASSUMPTION, typical Chilean MV overhead practice):
the sizes are the ones that dominate the SEC VNR inventory of Edelaysén
(bare Cu 13.3 / 21.2 / 33.6 / 42.4 / 67.4 mm2 and Al 120 / 185 mm2
compact-spacer cable, codes ``C?A?CU3?013``... decoded in
:mod:`opendss2gtopt.atd_params`).  Resistance is rho/S at 50 degC with the
resistivities of :data:`opendss2gtopt.atd_params.RHO_OHM_MM2_KM`; the
reactance is the usual 0.38 ohm/km of a bare 23 kV / 13.2 kV crossarm line
(0.30 ohm/km for compact spacer cable), and the ampacity a power-law fit
of manufacturer tables (6 AWG Cu ~ 120 A ... 4/0 AWG Cu ~ 480 A).
"""

from __future__ import annotations

import math
from dataclasses import dataclass

from gridrecon2gtopt.topology import FeederTree

#: Resistivity at 50 degC [ohm mm2/km] (Cu 17.24, Al 28.26 at 20 degC, x1.12).
RHO = {"CU": 17.24 * 1.12, "AL": 28.26 * 1.12}


@dataclass(frozen=True)
class Conductor:
    """One catalogue conductor."""

    name: str
    material: str
    section_mm2: float
    x_ohm_km: float
    amps: float

    @property
    def r_ohm_km(self) -> float:
        """Phase resistance [ohm/km] at 50 degC."""
        return RHO[self.material] / self.section_mm2


def _cu_amps(s: float) -> float:
    return 21.4 * s**0.665


#: Catalogue, smallest first (see the module docstring).
CATALOGUE: tuple[Conductor, ...] = (
    Conductor("Cu13", "CU", 13.3, 0.38, _cu_amps(13.3)),
    Conductor("Cu21", "CU", 21.2, 0.38, _cu_amps(21.2)),
    Conductor("Cu34", "CU", 33.6, 0.38, _cu_amps(33.6)),
    Conductor("Cu42", "CU", 42.4, 0.38, _cu_amps(42.4)),
    Conductor("Cu67", "CU", 67.4, 0.38, _cu_amps(67.4)),
    Conductor("Al120", "AL", 120.0, 0.30, 13.4 * 120.0**0.716),
    Conductor("Al185", "AL", 185.0, 0.30, 13.4 * 185.0**0.716),
)


def size_conductor(
    peak_kva: float,
    kv: float,
    *,
    loading: float = 0.5,
    catalogue: tuple[Conductor, ...] = CATALOGUE,
) -> Conductor:
    """Smallest conductor carrying ``peak_kva`` at ``loading`` of its ampacity.

    ``loading`` < 1 is the design headroom of the trunk (N-1 transfers
    between feeders, voltage drop); 0.5 is a common planning value.
    """
    amps = peak_kva / (math.sqrt(3.0) * kv)
    for c in catalogue:
        if amps <= loading * c.amps:
            return c
    return catalogue[-1]


@dataclass(frozen=True)
class Segment:
    """An MV line segment of the reconstructed feeder."""

    parent: str
    child: str
    km: float
    conductor: Conductor
    downstream_kva: float  # installed transformer kVA fed through the segment
    design_kva: float  # kVA the segment is sized for


def size_tree(
    tree: FeederTree,
    kv: float,
    kva_factor: float,
    *,
    loading: float = 1.0,
    min_conductor: str = "Cu13",
    trunk: tuple[float, str, float] | None = None,
) -> list[Segment]:
    """Conductor of every segment, sized for ``kva_factor`` x the installed
    transformer kVA downstream (a planning rule: the design demand of a
    section grows with the kVA it feeds).  ``kva_factor`` is calibrated so
    that the km per conductor size match the SEC inventory.

    ``trunk = (min_kva, conductor, max_depth_km)``: a segment feeding at
    least ``min_kva`` within ``max_depth_km`` of the head gets at least
    ``conductor`` (feeder trunks are built with one large section, not
    tapered by load; calibrated on the inventory's heavy-conductor km).
    """
    down = tree.downstream_kva()
    depth = tree.depth_km()
    names = [c.name for c in CATALOGUE]
    floor = names.index(min_conductor)
    out = []
    for a, b, m in tree.edges:
        kva = down.get(b, 0.0)
        design = kva * kva_factor
        c = size_conductor(design, kv, loading=loading)
        if names.index(c.name) < floor:
            c = CATALOGUE[floor]
        if (
            trunk is not None
            and kva >= trunk[0]
            and depth.get(a, 0.0) <= trunk[2]
            and names.index(c.name) < names.index(trunk[1])
        ):
            c = CATALOGUE[names.index(trunk[1])]
        out.append(Segment(a, b, m / 1000.0, c, kva, design))
    return out


def allocate_peak(
    kva: dict[str, float],
    customers: dict[str, float],
    *,
    bt_peak_mw: float,
    at_peak_mw: float,
    dedicated_min_kva: float = 75.0,
) -> dict[str, float]:
    """Peak MW per transformer.

    The LV (BT) peak is split by the number of customers hanging from each
    transformer (Empalme aggregates); the MV-customer (AT) peak by kVA over
    the "dedicated" transformers (at most one connection and at least
    ``dedicated_min_kva``), which is how an MV customer shows up in the
    layer.  Without dedicated transformers the AT peak is spread by kVA.
    """
    total_cust = sum(customers.get(t, 0.0) for t in kva)
    dedicated = {
        t: k
        for t, k in kva.items()
        if customers.get(t, 0.0) <= 1.0 and k >= dedicated_min_kva
    }
    if not dedicated:
        dedicated = dict(kva)
    total_ded = sum(dedicated.values())
    out = {}
    for t in kva:
        bt = bt_peak_mw * customers.get(t, 0.0) / total_cust if total_cust > 0 else 0.0
        at = at_peak_mw * dedicated.get(t, 0.0) / total_ded if total_ded > 0 else 0.0
        out[t] = bt + at
    return out


@dataclass
class CapResult:
    """Outcome of :func:`cap_peaks` (all MW at the peak)."""

    peak: dict[str, float]
    #: head -> MW that found no room on the head's feeders (data gap)
    leftover: dict[str, float]
    moved_in_feeder_mw: float
    moved_to_siblings_mw: float
    capped_transformers: int
    capped_feeders: list[str]


def _fill(amount: float, room: dict[str, float], peak: dict[str, float]) -> float:
    """Add up to ``amount`` to ``peak`` in proportion to ``room``; return
    what did not fit.  No entry goes beyond its room."""
    total = sum(r for r in room.values() if r > 0.0)
    if amount <= 0.0 or total <= 0.0:
        return max(amount, 0.0)
    give = min(amount, total)
    for t, r in room.items():
        if r > 0.0:
            peak[t] = peak.get(t, 0.0) + give * r / total
    return amount - give


def cap_peaks(  # pylint: disable=too-many-arguments,too-many-locals
    peak: dict[str, float],
    kva: dict[str, float],
    feeder_of: dict[str, str],
    head_of: dict[str, str],
    *,
    tx_cap_factor: float | None = None,
    feeder_cap_mw: float | None = None,
    redistribute: bool = True,
) -> CapResult:
    """Cap the calibrated peaks at transformer and feeder ratings.

    A transformer may carry at most ``tx_cap_factor`` x kVA / 1000 MW and
    a feeder at most ``feeder_cap_mw``.  With ``redistribute`` the excess
    of a transformer goes first to the other transformers of its feeder
    (in proportion to their headroom), then the excess of a feeder to the
    sibling feeders of the same head; what still has no room is returned
    per head in ``leftover`` (a data gap: e.g. a free client on its own
    feeder or transformer that the distributor's layer does not show).
    Without ``redistribute`` every excess goes to ``leftover``.
    """
    inf = math.inf
    out = {t: float(p) for t, p in peak.items()}
    cap_t = {
        t: (tx_cap_factor * kva.get(t, 0.0) / 1000.0 if tx_cap_factor else inf)
        for t in out
    }
    cap_f = feeder_cap_mw if feeder_cap_mw else inf
    members: dict[str, list[str]] = {}
    for t in out:
        members.setdefault(feeder_of[t], []).append(t)
    pool: dict[str, float] = {}
    moved_in = moved_sib = 0.0
    n_capped = 0
    capped_f: list[str] = []
    for f, ts in members.items():
        excess = 0.0
        for t in ts:
            if out[t] > cap_t[t]:
                excess += out[t] - cap_t[t]
                out[t] = cap_t[t]
                n_capped += 1
        if redistribute and excess > 0.0:
            f_room = cap_f - sum(out[t] for t in ts)
            room = {t: cap_t[t] - out[t] for t in ts}
            take = min(excess, max(f_room, 0.0))
            rest = _fill(take, room, out)
            moved_in += take - rest
            excess = excess - take + rest
        load = sum(out[t] for t in ts)
        if load > cap_f:
            capped_f.append(f)
            s = cap_f / load
            for t in ts:
                out[t] *= s
            excess += load - cap_f
        if excess > 0.0:
            h = head_of[f]
            pool[h] = pool.get(h, 0.0) + excess
    leftover: dict[str, float] = {}
    for h, amount in pool.items():
        if redistribute:
            sib = [f for f in members if head_of[f] == h]
            room_f = {}
            for f in sib:
                tr = sum(max(cap_t[t] - out[t], 0.0) for t in members[f])
                room_f[f] = min(cap_f - sum(out[t] for t in members[f]), tr)
            total = sum(r for r in room_f.values() if r > 0.0)
            give = min(amount, total)
            for f, r in room_f.items():
                if r > 0.0 and give > 0.0:
                    need = give * r / total
                    room = {t: cap_t[t] - out[t] for t in members[f]}
                    if math.isinf(sum(room.values())):
                        # no transformer caps: keep the feeder's shares
                        w = {t: max(out[t], 1e-9) for t in members[f]}
                        sw = sum(w.values())
                        room = {t: need * v / sw for t, v in w.items()}
                    _fill(need, room, out)
            moved_sib += give
            amount -= give
        if amount > 1e-9:
            leftover[h] = amount
    return CapResult(out, leftover, moved_in, moved_sib, n_capped, capped_f)
