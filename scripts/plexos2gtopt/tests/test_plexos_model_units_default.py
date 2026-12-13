# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``Units`` with no row in force takes the database's own default.

PLEXOS declares ``Units`` default 0 for Generator and Battery
(``t_property default_value``): an object without a Units row in the
model is not built.  The CEN "Plan de Obras 2026" database
 has 343 generator and 80 battery expansion candidates
whose only Units rows belong to scenarios of other models; the
materialiser assumed 1 unit, so every candidate entered the dispatch as
existing capacity (e.g. a 239 MW / 239 000 MWh Carnot battery).
"""

from __future__ import annotations

from pathlib import Path

from plexos2gtopt.plexos_model import materialise_model
from plexos2gtopt.plexos_xml import NS
from plexos2gtopt.tests.test_cov_plexos_model import _Flex, _long, _opts


def _set_default(b: _Flex, cls: str, prop: str, value: str) -> None:
    coll = b.coll[("System", cls, f"{cls}s")]
    pid = b.prop[(coll, prop)]
    for e in b.root.findall(f"{NS}t_property"):
        if e.findtext(f"{NS}property_id") == str(pid):
            sub = e.makeelement(f"{NS}default_value", {})
            sub.text = value
            e.append(sub)


def _db(with_defaults: bool) -> _Flex:
    b = _Flex()
    b.add("Model", "M")
    b.add("Scenario", "Sim")  # a scenario of another model
    b.add("Node", "N")
    b.add("Generator", "Built")
    b.add("Generator", "Candidate")
    b.add("Battery", "BCand")
    for g in ("Built", "Candidate"):
        b.sd("Generator", g, "Max Capacity", 100.0)
    b.sd("Generator", "Built", "Units", 1.0)
    b.sd("Generator", "Candidate", "Units", 0.0, tags=(("Sim", None),))
    b.sd("Battery", "BCand", "Units", 0.0, tags=(("Sim", None),))
    b.sd("Battery", "BCand", "Capacity", 400.0)
    b.sd("Battery", "BCand", "Max Power", 100.0)
    if with_defaults:
        _set_default(b, "Generator", "Units", "0")
        _set_default(b, "Battery", "Units", "0")
    return b


def test_units_default_zero_drops_candidates(tmp_path: Path) -> None:
    report = materialise_model(
        _db(True).write(tmp_path / "x.xml"), _opts(), tmp_path / "o"
    )
    rating = _long(tmp_path / "o" / "Gen_Rating.csv")
    assert rating["Built"][0] == 100.0
    assert rating["Candidate"] == [0.0] * 24
    assert any("BCand" in r for r in report.rewrites)


def test_no_declared_default_keeps_one_unit(tmp_path: Path) -> None:
    """A database without ``default_value`` keeps the previous 1 unit."""
    report = materialise_model(
        _db(False).write(tmp_path / "x.xml"), _opts(), tmp_path / "o"
    )
    assert _long(tmp_path / "o" / "Gen_Rating.csv")["Candidate"][0] == 100.0
    assert not any("BCand" in r for r in report.rewrites)
