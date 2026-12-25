# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS rough-running zones -> gtopt ``Commitment.prohibited_zones``.

PLEXOS models a prohibited (rough-running, vibration / cavitation)
operating zone of a Generator with two multi-band properties:

* ``Rough Running Point`` [MW] -- start of the zone (band k);
* ``Rough Running Range`` [MW] -- length of the zone (band k).

The unit must not run inside ``(point, point + range)``.  gtopt carries
the zone as ``{"lower": point, "upper": point + range}`` on the unit's
Commitment, where it becomes a band binary per allowed band (integer
commitments only, see ``docs/unit-commitment.md``).

The CEN PCP bundles tag the zone rows with Scenarios
(``ForbiddenZonesActivation``, ``Escenario_Desactivador``) that the
``PRGdia_Full_Definitivo`` model does not always activate.  The zones are
a physical property of the turbine, so the converter default keeps every
zone whatever its Scenario tag (``all``); ``model`` follows the run
Model's Scenarios as PLEXOS does (set by ``--legacy-profile cen``);
``off`` drops them.  Data-driven: every Generator with the properties is
read, no plant names.
"""

from __future__ import annotations

import logging
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from .plexos_xml import PlexosDb

logger = logging.getLogger(__name__)

#: ``--prohibited-zones`` modes; the first is the default.
PROHIBITED_ZONE_MODES: tuple[str, ...] = ("all", "model", "off")

#: PLEXOS infinity sentinel (|v| >= this means unset).
_SENTINEL = 1e20

_POINT = "Rough Running Point"
_RANGE = "Rough Running Range"


def _band_values(
    db: PlexosDb,
    mid: int,
    prop_id: int,
    active: set[int] | None,
) -> dict[int, float]:
    """``{band: value}`` of one property, each band resolved by PLEXOS rules.

    ``active`` overrides the run Model's active Scenarios (``None`` keeps
    them).
    """
    rows = db.data_for(mid, prop_id)
    out: dict[int, float] = {}
    for band in sorted({r.band for r in rows}):
        res = db.resolve_rows(
            rows, when=db.horizon_start, band=band, active_scenarios=active
        )
        if res.winner is not None and abs(res.winner.value) < _SENTINEL:
            out[band] = res.winner.value
    return out


def extract_prohibited_zones(
    db: PlexosDb, generator_oid: int, mode: str = PROHIBITED_ZONE_MODES[0]
) -> tuple[tuple[float, float], ...]:
    """Prohibited zones ``((lower, upper), ...)`` [MW] of one Generator.

    One zone per band with both a point and a positive range; sorted by
    ``lower``.  Empty for ``mode = "off"`` or when the Generator has no
    rough-running data.
    """
    if mode not in PROHIBITED_ZONE_MODES:
        raise ValueError(
            f"prohibited zones mode {mode!r}: expected one of "
            f"{', '.join(PROHIBITED_ZONE_MODES)}"
        )
    if mode == "off":
        return ()
    coll = db.collection_for("System", "Generator")
    if coll is None:
        return ()
    point_id = db.property_by_name(coll.collection_id, _POINT)
    range_id = db.property_by_name(coll.collection_id, _RANGE)
    mid = db.system_membership_id("Generator", generator_oid)
    if point_id is None or range_id is None or mid is None:
        return ()
    active: set[int] | None = None
    if mode == "all":
        active = {o.object_id for o in db.objects_of_class("Scenario")}
    points = _band_values(db, mid, point_id, active)
    ranges = _band_values(db, mid, range_id, active)
    zones = [
        (points[b], round(points[b] + ranges[b], 9))
        for b in sorted(points)
        if ranges.get(b, 0.0) > 0.0 and points[b] >= 0.0
    ]
    return tuple(sorted(zones))


def zones_to_json(zones: tuple[tuple[float, float], ...]) -> list[dict[str, float]]:
    """JSON form of ``Commitment.prohibited_zones``."""
    return [{"lower": lo, "upper": hi} for lo, hi in zones]
