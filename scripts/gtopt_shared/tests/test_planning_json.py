# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of gtopt_shared.testing.planning_json."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from gtopt_shared.testing.planning_json import find_planning_json, load_case_system


def _write(path: Path, data: object) -> None:
    path.write_text(json.dumps(data), encoding="utf-8")


def test_side_files_are_ignored(tmp_path: Path) -> None:
    plan = {"system": {}, "simulation": {}, "options": {}}
    _write(tmp_path / "case.json", plan)
    _write(tmp_path / "gtopt_case.cred.json", {"simulation": 1, "system": 1})
    _write(tmp_path / "boundary_cuts.csv.manifest.json", plan)
    _write(tmp_path / "plp2gtopt_state.json", plan)
    _write(tmp_path / "laja_water_rights.json", {"system": {}})
    _write(tmp_path / "list.json", [1, 2])
    (tmp_path / "broken.json").write_text("{", encoding="utf-8")
    assert find_planning_json(tmp_path) == tmp_path / "case.json"


def test_none_or_several_fail(tmp_path: Path) -> None:
    with pytest.raises(AssertionError, match="expected 1 planning JSON"):
        find_planning_json(tmp_path)
    plan = {"system": {}, "simulation": {}}
    _write(tmp_path / "a.json", plan)
    _write(tmp_path / "b.json", plan)
    with pytest.raises(AssertionError, match=r"a\.json"):
        find_planning_json(str(tmp_path))


def test_load_case_system_merges_fragments(tmp_path: Path) -> None:
    sub = tmp_path / "frag"
    sub.mkdir()
    _write(
        tmp_path / "case.json",
        {
            "system": {
                "name": "main",
                "flow_right_array": [{"name": "phys"}],
                "user_constraint_files": ["uc.pampl"],
                "system_files": ["a.json", str(sub / "b.json")],
            },
            "simulation": {},
        },
    )
    _write(
        tmp_path / "a.json",
        {
            "system": {
                "name": "ignored",
                "flow_right_array": [{"name": "a1"}],
                "user_constraint_files": ["a.pampl"],
                "system_files": ["c.json"],
            }
        },
    )
    _write(tmp_path / "c.json", {"system": {"volume_right_array": [{"name": "c1"}]}})
    _write(sub / "b.json", {"system": {"flow_right_array": [{"name": "b1"}]}})
    system = load_case_system(tmp_path / "case.json")
    assert system["name"] == "main"
    assert [e["name"] for e in system["flow_right_array"]] == ["phys", "a1", "b1"]
    assert [e["name"] for e in system["volume_right_array"]] == ["c1"]
    assert system["user_constraint_files"] == ["uc.pampl", "a.pampl"]


def test_load_case_system_without_fragments(tmp_path: Path) -> None:
    _write(tmp_path / "case.json", {"system": {"bus_array": [{"name": "b"}]}})
    assert load_case_system(tmp_path / "case.json") == {"bus_array": [{"name": "b"}]}
