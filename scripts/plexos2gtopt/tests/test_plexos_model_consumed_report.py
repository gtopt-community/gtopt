# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The "NOT converted" report of ``--plexos-model`` lists only real gaps.

Converting the CEN "Plan de Obras 2026" database the
warning listed ~25 properties the extractors DO read statically (line
``Reactance``, waterway ``Max Flow``, generator ``Fuel Price`` /
``Efficiency Incr``, decision-variable bounds, the mapped UserConstraint
coefficients, ...) as ignored, burying the real gaps (``Storage.Natural
Inflow``, ``Generator.Start Cost``) among false alarms.
"""

from __future__ import annotations

from pathlib import Path

from plexos2gtopt.plexos_model import materialise_model
from plexos2gtopt.tests.test_cov_plexos_model import _Flex, _opts


def _add_prop(b: _Flex, cls: str, name: str) -> None:
    coll = b.coll[("System", cls, f"{cls}s")]
    pid = 10_000 + len(b.prop)
    b.prop[(coll, name)] = pid
    b.row("t_property", property_id=pid, collection_id=coll, name=name)


def test_statically_read_properties_are_not_reported(tmp_path: Path) -> None:
    b = _Flex()
    b.add("Model", "M")
    b.add("Line", "L")
    b.add("Generator", "G")
    b.add("Storage", "S")
    for cls, prop in (
        ("Line", "Reactance"),
        ("Line", "Resistance"),
        ("Generator", "Fuel Price"),
        ("Generator", "Efficiency Incr"),
        ("Storage", "Water Value"),
        ("Storage", "Natural Inflow"),
    ):
        _add_prop(b, cls, prop)
    b.sd("Line", "L", "Reactance", 0.01)
    b.sd("Line", "L", "Resistance", 0.001)
    b.sd("Generator", "G", "Fuel Price", 3.0)
    b.sd("Generator", "G", "Efficiency Incr", 1.4)
    b.sd("Generator", "G", "Marginal Loss Factor", 1.0)
    b.sd("Storage", "S", "Water Value", 5.0)
    b.sd("Storage", "S", "Natural Inflow", 40.0)
    report = materialise_model(b.write(tmp_path / "x.xml"), _opts(), tmp_path / "o")
    for consumed in (
        "Line.Reactance",
        "Line.Resistance",
        "Generator.Fuel Price",
        "Generator.Efficiency Incr",
        "Storage.Water Value",
    ):
        assert consumed not in report.not_converted
    # Real gaps stay reported.
    assert report.not_converted["Storage.Natural Inflow"] == 1
    assert report.not_converted["Generator.Marginal Loss Factor"] == 1
