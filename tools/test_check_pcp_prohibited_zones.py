"""Tests for tools/check_pcp_prohibited_zones.py (zone-violation checker).

Run:  cd tools && python -m pytest test_check_pcp_prohibited_zones.py -q
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import check_pcp_prohibited_zones as cpz  # pylint: disable=wrong-import-position

_PLAN = {
    "system": {
        "generator_array": [
            {"uid": 7, "name": "PANGUE_U1"},
            {"uid": 8, "name": "PLAIN"},
        ],
        "commitment_array": [
            {
                "uid": 1,
                "name": "uc_PANGUE_U1",
                "generator": "PANGUE_U1",
                "prohibited_zones": [{"lower": 21, "upper": 80}],
            },
            {"uid": 2, "name": "uc_PLAIN", "generator": 8},
            {"uid": 3, "name": "uc_demand", "demand": "d1"},
        ],
    }
}


def test_zone_units() -> None:
    units = cpz.zone_units(_PLAN)
    assert units == {7: ("PANGUE_U1", [(21.0, 80.0)])}


def test_zone_violations_counts() -> None:
    units = cpz.zone_units(_PLAN)
    rows = [
        (1.0, 7, 0.0),  # off
        (2.0, 7, 21.0),  # lower edge
        (3.0, 7, 80.0),  # upper edge
        (4.0, 7, 150.0),  # upper band
        (5.0, 7, 50.0),  # inside
        (5.0, 8, 50.0),  # no zone
    ]
    bad, stats = cpz.zone_violations(units, rows)
    assert len(bad) == 1
    assert "block 5" in bad[0]
    assert stats["PANGUE_U1"] == {"blocks": 5, "off": 1, "edge": 2, "inside": 1}


def test_find_case_json(tmp_path: Path) -> None:
    (tmp_path / "a.provenance.json").write_text(json.dumps({"x": 1}))
    (tmp_path / "bad.json").write_text("{")
    (tmp_path / "case.json").write_text(json.dumps(_PLAN))
    assert cpz.find_case_json(tmp_path) == tmp_path / "case.json"
    assert cpz.find_case_json(tmp_path / "missing") is None


def test_check_only_without_zones_fails(tmp_path: Path) -> None:
    case = tmp_path / "case"
    case.mkdir()
    (case / "c.json").write_text(json.dumps({"system": {"generator_array": []}}))
    assert cpz.main(["--work-dir", str(tmp_path), "--check-only"]) == 1
    assert cpz.main(["--work-dir", str(tmp_path / "none"), "--check-only"]) == 2
    assert cpz.main(["--work-dir", str(tmp_path)]) == 2  # no --gtopt
