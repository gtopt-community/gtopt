# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_check_output reads the case with its system_files fragments."""

from __future__ import annotations

import json

import pytest

from gtopt_check_output._reader import load_planning


def _write(path, data):
    path.write_text(json.dumps(data), encoding="utf-8")


def test_load_planning_merges_fragments(tmp_path):
    _write(
        tmp_path / "case.json",
        {
            "simulation": {"block_array": [{"uid": 1, "duration": 1}]},
            "system": {
                "reservoir_array": [{"uid": 1, "name": "ELTORO"}],
                "system_files": ["laja_water_rights.json"],
            },
        },
    )
    _write(
        tmp_path / "laja_water_rights.json",
        {"system": {"volume_right_array": [{"uid": 3, "name": "laja_vol"}]}},
    )
    planning = load_planning(tmp_path / "case.json")
    assert [v["name"] for v in planning["system"]["volume_right_array"]] == ["laja_vol"]
    assert planning["system"]["reservoir_array"][0]["name"] == "ELTORO"


def test_load_planning_missing_fragment(tmp_path):
    _write(tmp_path / "case.json", {"system": {"system_files": ["gone.json"]}})
    with pytest.raises(FileNotFoundError, match="gone.json"):
        load_planning(tmp_path / "case.json")


def test_output_planning_json_unchanged(tmp_path):
    """The gtopt sidecar results/planning.json names no fragment."""
    data = {"system": {"volume_right_array": [{"name": "v"}]}}
    _write(tmp_path / "planning.json", data)
    assert load_planning(tmp_path / "planning.json") == data
