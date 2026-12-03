# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Row-resolution invariants on a real PLEXOS bundle (``GTOPT_CASES_DIR``).

Takes the newest daily PLEXOS bundle (``*/*/*/source/DATOS*.zip*``) of the
external case repository and checks, for every System-collection property
of every object, name-free invariants of ``--plexos-row-resolution``:

* ``plexos`` never picks a row tagged only with Scenarios outside the
  Model, and never a dated row out of its window;
* when an active-Scenario row is in force (band 1, no timeslice), the pick
  is an active-Scenario row;
* ``legacy`` reproduces the lowest ``data_id``.

Object-level checks against the PLEXOS solution live with the case data
(case repository), not here.

Run::

    cd scripts && python -m pytest -m integration \
        plexos2gtopt/tests/test_row_resolution_cases_integration.py
"""

from __future__ import annotations

from pathlib import Path

import pytest

from gtopt_shared.testing.external_cases import cases_root
from plexos2gtopt.plexos_loader import locate_bundle
from plexos2gtopt.plexos_xml import PlexosDb, load_xml


def _newest_bundle() -> Path | None:
    root = cases_root()
    if root is None:
        return None
    found = sorted(
        root.glob("*/*/*/source/DATOS*.zip*"), key=lambda p: p.parent.parent.name
    )
    return found[-1] if found else None


_BUNDLE = _newest_bundle()

pytestmark = [
    pytest.mark.integration,
    pytest.mark.skipif(
        _BUNDLE is None, reason="no PLEXOS bundle under GTOPT_CASES_DIR"
    ),
]


@pytest.fixture(name="db", scope="module")
def _db() -> PlexosDb:
    assert _BUNDLE is not None
    bundle = locate_bundle(_BUNDLE)  # keeps the extracted XML alive
    return load_xml(bundle.xml_path)


def _system_groups(db: PlexosDb) -> dict[tuple[int, int], list]:
    sys_cid = db.class_id("System")
    sys_colls = {
        c.collection_id for c in db.collections if c.parent_class_id == sys_cid
    }
    sys_mids = {m.membership_id for m in db.memberships if m.collection_id in sys_colls}
    groups: dict[tuple[int, int], list] = {}
    for r in db.data_rows:
        if r.membership_id in sys_mids:
            groups.setdefault((r.membership_id, r.property_id), []).append(r)
    return groups


def test_plexos_picks_respect_scenarios_and_windows(db: PlexosDb) -> None:
    assert db.horizon_start is not None
    db.row_resolution = "plexos"
    groups = _system_groups(db)
    assert groups
    scenario_overrides = 0
    for rows in groups.values():
        res = db.resolve_rows(rows, when=db.horizon_start, band=1)
        win = res.winner
        if win is None:
            continue
        assert db.row_tier(win) < 2
        assert db.row_in_window(win, db.horizon_start)
        active_in_force = [
            r
            for r in rows
            if r.band == 1
            and not r.timeslice
            and db.row_tier(r) == 0
            and db.row_in_window(r, db.horizon_start)
        ]
        if active_in_force:
            scenario_overrides += 1
            assert db.row_tier(win) == 0
    assert scenario_overrides > 0


def test_legacy_picks_lowest_data_id(db: PlexosDb) -> None:
    db.row_resolution = "legacy"
    try:
        for rows in list(_system_groups(db).values())[:2000]:
            res = db.resolve_rows(rows, when=db.horizon_start, band=1)
            assert res.winner is not None
            assert res.winner.data_id == min(r.data_id for r in rows)
    finally:
        db.row_resolution = "plexos"
