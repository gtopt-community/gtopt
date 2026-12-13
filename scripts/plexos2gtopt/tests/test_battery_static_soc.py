# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Battery ``Initial SoC`` / ``Min SoC`` from the static XML properties.

The CEN PCP bundles ship the initial SoC in ``BESS_IniValue.csv``; an
XML-only database (the CEN "Plan de Obras 2026" DB)
carries ``Initial SoC`` and ``Min SoC`` as static properties.  Both
were ignored: every battery started empty (``eini = 0``) and had no
SoC floor (``emin = 0``).
"""

from __future__ import annotations

from pathlib import Path

import pytest

from plexos2gtopt import parsers as P
from plexos2gtopt.tests.cov_parsers_kit import DbKit, bundle


def _battery(kit: DbKit, name: str, node: int, **props: float) -> int:
    bid = kit.obj("Battery", name)
    kit.mem("Battery", "Node", bid, node, coll_name="Nodes")
    for prop, value in {"Capacity": 400.0, "Max Power": 100.0, **props}.items():
        kit.sysprop("Battery", bid, prop, value)
    return bid


def test_static_initial_and_min_soc(tmp_path: Path) -> None:
    kit = DbKit()
    node = kit.obj("Node", "n1")
    _battery(kit, "BESS_A", node, **{"Initial SoC": 50.0, "Min SoC": 10.0})
    _battery(kit, "BESS_B", node)
    out = {b.name: b for b in P.extract_batteries(kit.db, bundle(tmp_path))}
    assert out["BESS_A"].eini == pytest.approx(200.0)
    assert out["BESS_A"].emin == pytest.approx(40.0)
    assert out["BESS_A"].emax == pytest.approx(400.0)
    # Unset properties: empty start, no floor (PLEXOS defaults).
    assert out["BESS_B"].eini == 0.0
    assert out["BESS_B"].emin == 0.0


def test_csv_initial_soc_wins_over_static(tmp_path: Path) -> None:
    kit = DbKit()
    node = kit.obj("Node", "n1")
    _battery(kit, "BESS_A", node, **{"Initial SoC": 50.0})
    csvs = {
        "BESS_IniValue.csv": "NAME,YEAR,MONTH,DAY,PERIOD,VALUE\nBESS_A,2026,1,1,1,25\n"
    }
    (bat,) = P.extract_batteries(kit.db, bundle(tmp_path, csvs))
    assert bat.eini == pytest.approx(100.0)
