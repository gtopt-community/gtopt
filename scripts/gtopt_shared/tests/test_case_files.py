# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_shared.case_files: the case with its system_files fragments."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.case_files import (
    FragmentError,
    fragment_paths,
    load_case_planning,
    merge_system_files,
)
from gtopt_shared.json_input import load_json


def _write(path: Path, data: object) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data), encoding="utf-8")
    return path


def _case(tmp_path: Path, **system: Any) -> Path:
    return _write(
        tmp_path / "case.json",
        {
            "options": {"input_directory": "data"},
            "simulation": {},
            "system": {
                "name": "main",
                "flow_right_array": [{"name": "phys"}],
                "user_constraint_files": ["uc.pampl"],
                **system,
            },
        },
    )


def test_no_fragments_unchanged(tmp_path: Path) -> None:
    path = _case(tmp_path)
    assert load_case_planning(path) == load_json(path)
    _write(tmp_path / "list.json", [1, 2])
    assert load_case_planning(tmp_path / "list.json") == [1, 2]


def test_merge_order_nested_and_input_directory(tmp_path: Path) -> None:
    path = _case(tmp_path, system_files=["a.json", "b.json"])
    _write(
        tmp_path / "a.json",
        {
            "system": {
                "name": "not-the-name",
                "version": "frag",
                "flow_right_array": [{"name": "a1"}],
                "user_constraint_files": ["a.pampl"],
                "system_files": ["sub/c.json"],
            }
        },
    )
    _write(
        tmp_path / "sub" / "c.json",
        {"system": {"volume_right_array": [{"name": "c1"}]}},
    )
    # not next to the main JSON: found under options.input_directory
    _write(
        tmp_path / "data" / "b.json", {"system": {"flow_right_array": [{"name": "b1"}]}}
    )
    planning = load_case_planning(path)
    system = planning["system"]
    assert "system_files" not in system  # complete: nothing left to read
    assert system["name"] == "main"
    assert system["version"] == "frag"
    assert [e["name"] for e in system["flow_right_array"]] == ["phys", "a1", "b1"]
    assert [e["name"] for e in system["volume_right_array"]] == ["c1"]
    assert system["user_constraint_files"] == ["uc.pampl", "a.pampl"]
    assert [p.name for p in fragment_paths(load_json(path), path)] == [
        "a.json",
        "c.json",
        "b.json",
    ]
    # the loaded planning itself is not modified
    raw = load_json(path)
    merge_system_files(raw, path)
    assert raw["system"]["system_files"] == ["a.json", "b.json"]


def test_missing_fragment_is_an_error(tmp_path: Path) -> None:
    path = _case(tmp_path, system_files=["gone.json"])
    with pytest.raises(FragmentError, match="gone.json"):
        load_case_planning(path)
    # a FileNotFoundError: callers that report OSError see it
    with pytest.raises(FileNotFoundError):
        load_case_planning(path)


def test_fragment_read_twice_is_an_error(tmp_path: Path) -> None:
    path = _case(tmp_path, system_files=["a.json", "a.json"])
    _write(tmp_path / "a.json", {"system": {}})
    with pytest.raises(FragmentError, match="read twice"):
        load_case_planning(path)


def test_fragment_not_an_object(tmp_path: Path) -> None:
    path = _case(tmp_path, system_files=["a.json"])
    _write(tmp_path / "a.json", [1])
    with pytest.raises(FragmentError, match="not a JSON object"):
        load_case_planning(path)


def test_custom_reader(tmp_path: Path) -> None:
    path = _case(tmp_path, system_files=[str(tmp_path / "a.json")])
    _write(tmp_path / "a.json", {"system": {"bus_array": [{"name": "b"}]}})
    seen: list[Path] = []

    def reader(p: Path) -> Any:
        seen.append(p)
        return load_json(p)

    merged = merge_system_files(load_json(path), path, reader)
    assert merged["system"]["bus_array"] == [{"name": "b"}]
    assert seen and all(p.name == "a.json" for p in seen)
