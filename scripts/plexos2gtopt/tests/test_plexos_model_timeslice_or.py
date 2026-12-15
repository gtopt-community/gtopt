# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``;``-separated timeslice patterns in ``--plexos-model``.

The CEN "Plan de Obras 2026" database gives reservoir
volume bounds per season as ``M4;M5;M6;M7;M8;M9`` /
``M1;M2;M3;M10;M11;M12``.  ``;`` OR-s alternative patterns (PLEXOS
syntax, already understood by the constraint and reserve readers); the
materialiser did not parse it and dropped both rows, so the reservoir
fell back to its unbounded default.
"""

from __future__ import annotations

import xml.etree.ElementTree as ET
from datetime import datetime
from pathlib import Path

from plexos2gtopt.plexos_model import (
    materialise_model,
    pattern_is_hour_only,
    pattern_is_month_only,
    timeslice_matcher,
)
from plexos2gtopt.plexos_xml import NS
from plexos2gtopt.tests.test_cov_plexos_model import _Flex, _opts


def test_semicolon_ors_patterns() -> None:
    match = timeslice_matcher("M4;M5;M6")
    assert match is not None
    assert match(datetime(2026, 5, 3), 1)
    assert not match(datetime(2026, 7, 3), 1)
    both = timeslice_matcher("M1-3,H9-19;M10-12")
    assert both is not None
    assert both(datetime(2026, 2, 1), 10)
    assert not both(datetime(2026, 2, 1), 20)
    assert both(datetime(2026, 11, 1), 20)
    assert timeslice_matcher("M4;Q1") is None
    assert timeslice_matcher(";") is None
    assert pattern_is_month_only("M4;M5")
    assert not pattern_is_month_only("M4;H5")
    assert pattern_is_hour_only("H1-6;H20-24")


def test_seasonal_storage_bounds_materialised(tmp_path: Path) -> None:
    b = _Flex()
    b.add("Model", "M")
    b.add("Storage", "Colbun")
    winter = b.sd("Storage", "Colbun", "Max Volume", 1508.0, pattern="M4;M5;M6")
    summer = b.sd("Storage", "Colbun", "Max Volume", 1557.0, pattern="M1;M2;M3")
    report = materialise_model(b.write(tmp_path / "x.xml"), _opts(), tmp_path / "o")
    assert not any("unparsed timeslice" in n for n in report.notes)
    out = ET.parse(tmp_path / "o" / "x.xml").getroot()
    values = {
        e.findtext(f"{NS}data_id"): e.findtext(f"{NS}value")
        for e in out.findall(f"{NS}t_data")
    }
    # January start: the summer row is the one in force, the winter row
    # is not active and dropped.
    assert values.get(str(summer)) == "1557"
    assert str(winter) not in values
