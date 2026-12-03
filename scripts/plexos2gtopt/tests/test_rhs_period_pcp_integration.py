# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Real-bundle check of the RHS-period Scenario / Data File resolution.

Gated on ``$GTOPT_CASES_DIR/chile/daily_scheduling/pcp_2026-11-09`` (private
case repository; no CEN data in this repo).  On that bundle the ``Diesel_*``
constraints carry ``RHS Day = 0`` tagged with the ``Diesel_stock`` Data
File (and most with the inactive ``Escenario_Desactivador`` Scenario);
PLEXOS formulates only the three with a ``Diesel_stock.csv`` row, RHS 10
(x 1000 per day).

Run::

    cd scripts && python -m pytest -m integration \
        plexos2gtopt/tests/test_rhs_period_pcp_integration.py
"""

from __future__ import annotations

from pathlib import Path

import pytest

from gtopt_shared.testing.external_cases import (
    external_case_path,
    missing_case_reason,
)
from plexos2gtopt._rhs_period import RhsPeriodResolver
from plexos2gtopt.plexos_loader import locate_bundle
from plexos2gtopt.plexos_xml import load_xml

_CASE_REL = "chile/daily_scheduling/pcp_2026-11-09"
_CASE = external_case_path(_CASE_REL)

pytestmark = [
    pytest.mark.integration,
    pytest.mark.skipif(_CASE is None, reason=missing_case_reason(_CASE_REL)),
]

_FORMULATED = {"Diesel_ElSalvador", "Diesel_Huasco", "Diesel_DiegodeAlmagro"}
_NOT_FORMULATED = {
    "Diesel_Kelar",
    "Diesel_Atacama",
    "Diesel_Tocopillal",
    "Diesel_Candelaria",
    "Diesel_Newen",
    "Diesel_Coronel",
    "Diesel_Taltal",
    "Diesel_Colmito",
    "Diesel_Vegas",
    "Diesel_Olivos",
}


def test_diesel_rhs_day_resolution() -> None:
    """Only the Diesel_* with a Data File row keep an RHS Day (= 10)."""
    assert _CASE is not None
    archive = next((_CASE / "source").glob("DATOS*.zip*"))
    bundle = locate_bundle(Path(archive))
    db = load_xml(bundle.xml_path)
    assert db.horizon_start is not None
    resolver = RhsPeriodResolver(
        db, bundle, db.active_scenario_ids(), db.horizon_start.date(), 24
    )
    coll = db.collection_for("System", "Constraint")
    assert coll is not None
    pid = db.property_by_name(coll.collection_id, "RHS Day")
    assert pid is not None
    seen: dict[str, list[float]] = {}
    for obj in db.objects_of_class("Constraint"):
        if obj.name in _FORMULATED | _NOT_FORMULATED:
            mid = db.system_membership_id("Constraint", obj.object_id)
            assert mid is not None
            res = resolver.resolve(db.data_for(mid, pid), obj.name, "RHS Day")
            seen[obj.name] = [r.value for r in res.rows]
    assert set(seen) == _FORMULATED | _NOT_FORMULATED
    for name in _FORMULATED:
        assert seen[name] == [pytest.approx(10.0)], name
    for name in _NOT_FORMULATED:
        assert not seen[name], name
