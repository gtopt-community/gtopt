# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_check_json checks the whole case: system_files fragments merged."""

from __future__ import annotations

import json

import pytest

from gtopt_check_json.gtopt_check_json import _load_planning


def _write(path, data):
    path.write_text(json.dumps(data), encoding="utf-8")


def test_fragment_elements_are_checked(tmp_path):
    _write(
        tmp_path / "case.json",
        {
            "system": {
                "name": "c",
                "junction_array": [{"uid": 1, "name": "j1"}],
                "system_files": ["laja_water_rights.json"],
            }
        },
    )
    _write(
        tmp_path / "laja_water_rights.json",
        {
            "system": {
                "flow_right_array": [{"uid": 7, "name": "laja_fr", "junction_a": "j1"}],
                "user_constraint_files": ["laja.pampl"],
            }
        },
    )
    planning, _ = _load_planning([str(tmp_path / "case.json")])
    system = planning["system"]
    assert [fr["name"] for fr in system["flow_right_array"]] == ["laja_fr"]
    assert system["user_constraint_files"] == ["laja.pampl"]
    assert "system_files" not in system


def test_missing_fragment_fails(tmp_path, capsys):
    _write(tmp_path / "case.json", {"system": {"system_files": ["gone.json"]}})
    with pytest.raises(SystemExit):
        _load_planning([str(tmp_path / "case.json")])
    assert "gone.json" in capsys.readouterr().err
