# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""A 1-ended waterway referenced by a UserConstraint drains to a sink.

The CEN "Plan de Obras 2026" database has irrigation
delivery and virtual-reservoir arcs with only a ``Storage From``
(``Armerillo_C``, ``LagoLaja_V``, ``LMaule_V``): PLEXOS lets their water
leave the system, and the irrigation constraints bind their flow.  The
converter dropped every 1-ended non-spillway arc without a forced flow,
which lost that outflow path and left the constraints' ``waterway(...)
.flow`` terms dangling (the writer then refused the whole bundle).
"""

from __future__ import annotations

from pathlib import Path

from plexos2gtopt import parsers as P
from plexos2gtopt.tests.cov_parsers_kit import DbKit, bundle


def _db() -> tuple[DbKit, int]:
    kit = DbKit()
    src = kit.obj("Storage", "Balance_Riego")
    return kit, src


def _arc(kit: DbKit, name: str, src: int) -> int:
    wid = kit.obj("Waterway", name)
    kit.mem("Waterway", "Storage", wid, src, coll_name="Storage From")
    return wid


def test_referenced_one_ended_arc_gets_a_sink(tmp_path: Path) -> None:
    kit, src = _db()
    wid = _arc(kit, "Armerillo_C", src)
    _arc(kit, "Unreferenced_C", src)
    uc = kit.obj("Constraint", "Riego Melado")
    kit.mem("Waterway", "Constraint", wid, uc, coll_name="Constraints")
    out = {w.name: w for w in P.extract_waterways(kit.db, bundle(tmp_path))}
    assert out["Armerillo_C"].storage_from == "Balance_Riego"
    assert out["Armerillo_C"].storage_to == "Armerillo_C_sink"
    # Unreferenced 1-ended arcs keep the old behaviour (dropped).
    assert "Unreferenced_C" not in out


def test_referenced_spillway_keeps_its_own_routing(tmp_path: Path) -> None:
    """``Vert_*`` arcs keep the ocean-drain handling, no ``_sink``."""
    kit, src = _db()
    wid = _arc(kit, "Vert_Balance", src)
    uc = kit.obj("Constraint", "Eco")
    kit.mem("Waterway", "Constraint", wid, uc, coll_name="Constraints")
    out = {w.name: w for w in P.extract_waterways(kit.db, bundle(tmp_path))}
    assert all(not (w.storage_to or "").endswith("_sink") for w in out.values())
