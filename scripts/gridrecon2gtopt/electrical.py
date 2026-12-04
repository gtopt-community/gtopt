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
