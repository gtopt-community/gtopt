"""Agreements in their own files, out of the uninodal cascade levels."""

from __future__ import annotations

import json
import logging
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.agreement_files import (
    agreement_files,
    case_file_names,
    exclude_from_uninodal,
    split_agreements,
)
from gtopt_shared.case_files import load_case_planning


def _case(d: Path) -> Path:
    (d / "laja_water_rights.json").write_text(
        json.dumps(
            {
                "system": {
                    "volume_right_array": [{"uid": 1, "name": "v"}],
                    "user_constraint_files": ["laja.pampl"],
                }
            }
        )
    )
    (d / "maule_water_rights.json").write_text(
        json.dumps({"system": {"flow_right_array": [{"uid": 1, "name": "f"}]}})
    )
    main = {
        "system": {
            "volume_right_array": [{"uid": 9, "name": "own"}],
            "user_constraint_files": ["uc.pampl"],
            "system_files": ["laja_water_rights.json", "maule_water_rights.json"],
        }
    }
    path = d / "case.json"
    path.write_text(json.dumps(main))
    return path


def test_split_is_the_inverse_of_the_merge(tmp_path: Path) -> None:
    path = _case(tmp_path)
    files = agreement_files(json.loads(path.read_text()), path)
    assert case_file_names(files) == [
        "laja_water_rights.json",
        "laja.pampl",
        "maule_water_rights.json",
    ]
    merged = load_case_planning(path)
    merged["system"]["volume_right_array"][1]["eini"] = 5.0
    out = tmp_path / "out"
    out.mkdir()
    split_agreements(merged["system"], files, out)
    system = merged["system"]
    assert [v["name"] for v in system["volume_right_array"]] == ["own"]
    assert system["user_constraint_files"] == ["uc.pampl"]
    (out / "case.json").write_text(json.dumps(merged))
    again = load_case_planning(out / "case.json")["system"]
    assert again["volume_right_array"][1] == {"uid": 1, "name": "v", "eini": 5.0}
    assert again["flow_right_array"] == [{"uid": 1, "name": "f"}]
    assert again["user_constraint_files"] == ["uc.pampl", "laja.pampl"]


def _levels(*single_bus: bool | None) -> dict[str, Any]:
    return {
        "cascade_options": {
            "level_array": [
                {"name": f"L{i}"}
                | ({} if s is None else {"model_options": {"use_single_bus": s}})
                for i, s in enumerate(single_bus)
            ]
        }
    }


def test_exclude_follows_the_inherited_single_bus() -> None:
    options = _levels(True, None, False, None)
    assert exclude_from_uninodal(options, ["a.json"]) == ["L0", "L1"]
    levels = options["cascade_options"]["level_array"]
    assert [lv.get("exclude_files") for lv in levels] == [["a.json"]] * 2 + [None] * 2


def test_last_level_keeps_the_agreements(caplog: pytest.LogCaptureFixture) -> None:
    options = _levels(None, None) | {"model_options": {"use_single_bus": True}}
    with caplog.at_level(logging.WARNING):
        assert exclude_from_uninodal(options, ["a.json"]) == ["L0"]
    assert "keeps the agreements" in caplog.text


def test_nothing_to_exclude() -> None:
    options = _levels(True, False)
    assert not exclude_from_uninodal(options, [])
    assert "exclude_files" not in options["cascade_options"]["level_array"][0]
