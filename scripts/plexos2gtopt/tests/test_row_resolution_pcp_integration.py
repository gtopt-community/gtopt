# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--plexos-row-resolution`` on a real CEN PCP bundle.

Gated on ``$GTOPT_CASES_DIR/chile/daily_scheduling/pcp_2026-11-09`` (CEN
PCP input data, Coordinador Eléctrico Nacional, https://www.coordinador.cl;
not stored in this repo).  The expected picks were checked against the
PLEXOS solution (RES) of the day:

* ``BAT_NUEVO_QUILLAGUA_2_FV`` ``Max Cycles Day``: an inactive-Scenario row
  of 1 (lowest ``data_id``) and an untagged 10 -> PLEXOS uses 10;
* ``ARICA_GM`` / ``ARICA_M1`` / ``ARICA_M2`` ``Max Ramp Down`` exist only
  under a Scenario outside the Model -> unset;
* ``Vert_CIPRESES`` ``Max Flow Penalty``: an inactive-Scenario 360 -> not
  360;
* ``limited_generation_calculation``: the inactive-tagged solar
  coefficients drop out, leaving one generator and the decision variable.

Run::

    cd scripts && python -m pytest -m integration \
        plexos2gtopt/tests/test_row_resolution_pcp_integration.py
"""

from __future__ import annotations

import math
import re
from pathlib import Path

import pytest

from gtopt_shared.testing.external_cases import (
    external_case_path,
    missing_case_reason,
)
from plexos2gtopt.parsers import extract_case
from plexos2gtopt.plexos_loader import PlexosBundle, locate_bundle
from plexos2gtopt.plexos_xml import PlexosDb, load_xml

_CASE_REL = "chile/daily_scheduling/pcp_2026-11-09"
_CASE = external_case_path(_CASE_REL)

pytestmark = [
    pytest.mark.integration,
    pytest.mark.skipif(_CASE is None, reason=missing_case_reason(_CASE_REL)),
]


@pytest.fixture(name="bundle", scope="module")
def _bundle() -> PlexosBundle:
    assert _CASE is not None
    return locate_bundle(Path(next((_CASE / "source").glob("DATOS*.zip*"))))


def _pick(db: PlexosDb, cls: str, name: str, prop: str) -> float:
    cid = db.class_id(cls)
    oid = next(o.object_id for o in db.objects if o.class_id == cid and o.name == name)
    return db.static_property(cls, oid, prop, default=float("nan"))


@pytest.mark.parametrize("mode", ["plexos", "legacy"])
def test_static_picks(bundle: PlexosBundle, mode: str) -> None:
    db = load_xml(bundle.xml_path)
    db.row_resolution = mode
    cycles = _pick(db, "Battery", "BAT_NUEVO_QUILLAGUA_2_FV", "Max Cycles Day")
    penalty = _pick(db, "Waterway", "Vert_CIPRESES", "Max Flow Penalty")
    ramps = [
        _pick(db, "Generator", g, "Max Ramp Down")
        for g in ("ARICA_GM", "ARICA_M1", "ARICA_M2")
    ]
    if mode == "plexos":
        assert cycles == 10.0
        assert penalty != 360.0
        assert all(math.isnan(r) for r in ramps)  # unset -> default
    else:
        assert cycles == 1.0
        assert penalty == 360.0
        assert not any(math.isnan(r) for r in ramps)


def test_case_structure(bundle: PlexosBundle) -> None:
    case = extract_case(bundle)
    uc = next(
        u for u in case.user_constraints if u.name == "limited_generation_calculation"
    )
    lhs = uc.expression.split("=", 1)[0]
    assert len(re.findall(r'[a-z_]+\("[^"]+"\)\.[a-z_]+', lhs)) == 2, uc.expression
    assert not any(
        c.generator_name.startswith("ARICA_") and c.ramp_down for c in case.commitments
    )
