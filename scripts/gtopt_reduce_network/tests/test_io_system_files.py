# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt-net never reduces a partial case: system_files fragments."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from gtopt_reduce_network._io import load_case, save_case


def _write(path: Path, data: object) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data), encoding="utf-8")


def _case(tmp_path: Path, fragment: dict) -> Path:
    _write(
        tmp_path / "case" / "case.json",
        {
            "options": {"input_directory": "."},
            "system": {
                "bus_array": [{"uid": 1, "name": "b1"}],
                "system_files": ["frag.json"],
            },
        },
    )
    _write(tmp_path / "case" / "frag.json", {"system": fragment})
    return tmp_path / "case" / "case.json"


def test_hydro_only_fragment_stays_external(tmp_path: Path) -> None:
    path = _case(tmp_path, {"flow_right_array": [{"uid": 1, "name": "fr"}]})
    case = load_case(path)
    assert [f.name for f in case.fragments] == ["frag.json"]
    assert "flow_right_array" not in case.system
    # saved elsewhere: the fragment is named from the output directory
    out = tmp_path / "out" / "L1.json"
    save_case(case, out)
    saved = json.loads(out.read_text(encoding="utf-8"))
    assert saved["system"]["system_files"] == ["../case/frag.json"]
    save_case(case, path.parent / "L0.json")
    saved = json.loads((path.parent / "L0.json").read_text(encoding="utf-8"))
    assert saved["system"]["system_files"] == ["frag.json"]


def test_network_fragment_is_merged(tmp_path: Path) -> None:
    path = _case(tmp_path, {"generator_array": [{"uid": 5, "name": "g", "bus": 1}]})
    case = load_case(path)
    assert not case.fragments
    assert [g["name"] for g in case.system["generator_array"]] == ["g"]
    assert "system_files" not in case.system


def test_fragment_rule_on_a_line_is_merged(tmp_path: Path) -> None:
    path = _case(tmp_path, {"user_constraint_files": ["r.pampl"]})
    (path.parent / "r.pampl").write_text(
        "constraint c: line('l1').flow <= 1;\n", encoding="utf-8"
    )
    case = load_case(path)
    assert not case.fragments
    assert case.system["user_constraint_files"] == ["r.pampl"]


def test_inline_fragments_for_hydro(tmp_path: Path) -> None:
    path = _case(tmp_path, {"flow_right_array": [{"uid": 1, "name": "fr"}]})
    case = load_case(path, inline_fragments=True)
    assert not case.fragments
    assert case.system["flow_right_array"][0]["name"] == "fr"


def test_missing_fragment_is_an_error(tmp_path: Path) -> None:
    path = _case(tmp_path, {})
    (path.parent / "frag.json").unlink()
    with pytest.raises(FileNotFoundError, match="frag.json"):
        load_case(path)
