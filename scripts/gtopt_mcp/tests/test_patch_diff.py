# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""JSON-pointer edits (derive_case) and planning diffs (diff_cases)."""

from __future__ import annotations

import copy

import pytest

from gtopt_mcp import _patch
from gtopt_mcp._diff import MAX_VALUE_CHARS, diff_plannings
from gtopt_mcp._patch import PatchError, apply_edits, parse_pointer

PLANNING = {
    "options": {"model_options": {"use_single_bus": False}},
    "system": {
        "name": "s",
        "generator_array": [
            {"uid": 1, "name": "g1", "pmax": 10},
            {"uid": 2, "name": "g2", "pmax": 20},
        ],
        "bus_array": [{"uid": 1, "name": "b1"}],
    },
}


def test_parse_pointer_escapes() -> None:
    assert parse_pointer("/a~1b/c~0d") == ["a/b", "c~d"]
    with pytest.raises(PatchError, match="JSON pointer"):
        parse_pointer("a/b")


def test_edits_on_objects_and_arrays() -> None:
    out = apply_edits(
        PLANNING,
        [
            {
                "op": "replace",
                "path": "/system/generator_array/name=g1/pmax",
                "value": 5,
            },
            {"op": "set", "path": "/system/generator_array/uid=2/gcost", "value": 7},
            {"op": "add", "path": "/system/generator_array/-", "value": {"uid": 3}},
            {"op": "add", "path": "/system/bus_array/0", "value": {"uid": 0}},
            {"op": "set", "path": "/system/bus_array/-", "value": {"uid": 9}},
            {"op": "set", "path": "/system/bus_array/1", "value": {"uid": 1, "x": 1}},
            {"op": "remove", "path": "/options/model_options/use_single_bus"},
            {"op": "remove", "path": "/system/generator_array/name=g2"},
            {"op": "add", "path": "/options/new", "value": None},
        ],
    )
    gens = out["system"]["generator_array"]
    assert [g["uid"] for g in gens] == [1, 3]
    assert gens[0]["pmax"] == 5
    assert [b["uid"] for b in out["system"]["bus_array"]] == [0, 1, 9]
    assert out["system"]["bus_array"][1]["x"] == 1
    assert out["options"] == {"model_options": {}, "new": None}
    # the input is untouched
    assert PLANNING["system"]["generator_array"][0]["pmax"] == 10


@pytest.mark.parametrize(
    ("edit", "match"),
    [
        ({"op": "move", "path": "/a"}, "unknown op"),
        ({"op": "set", "path": ""}, "JSON pointer"),
        ({"op": "set", "path": "/", "value": 1}, "not found|whole"),
        ({"op": "set", "path": "/system/name"}, "needs a 'value'"),
        ({"op": "replace", "path": "/system/nope", "value": 1}, "not found"),
        ({"op": "remove", "path": "/system/nope"}, "not found"),
        ({"op": "set", "path": "/nope/x", "value": 1}, "not found"),
        ({"op": "set", "path": "/system/name/x", "value": 1}, "parent is a str"),
        (
            {"op": "set", "path": "/system/generator_array/name=zz/pmax", "value": 1},
            "matches 0",
        ),
        (
            {"op": "set", "path": "/system/generator_array/x/pmax", "value": 1},
            "not an array index",
        ),
        (
            {"op": "set", "path": "/system/generator_array/9/pmax", "value": 1},
            "out of range",
        ),
        (
            {"op": "add", "path": "/system/generator_array/x", "value": 1},
            "index or '-'",
        ),
        (
            {"op": "add", "path": "/system/generator_array/9", "value": 1},
            "out of range",
        ),
        ({"op": "set", "path": "/system/name/0/x", "value": 1}, "descend"),
        (
            {"op": "set", "path": "/system/generator_array/0/pmax/x", "value": 1},
            "parent is a int",
        ),
    ],
)
def test_bad_edits(edit: dict, match: str) -> None:
    with pytest.raises(PatchError, match=match):
        apply_edits(PLANNING, [edit])


def test_whole_document_and_limits(monkeypatch: pytest.MonkeyPatch) -> None:
    doc = {"": 1}
    with pytest.raises(PatchError, match="whole document"):
        apply_edits(doc, [{"op": "set", "path": "/", "value": 2}])
    with pytest.raises(PatchError, match="not an object"):
        apply_edits(PLANNING, ["nope"])  # type: ignore[list-item]
    monkeypatch.setattr(_patch, "MAX_EDITS", 1)
    with pytest.raises(PatchError, match="at most 1"):
        apply_edits(PLANNING, [{"op": "remove", "path": "/a"}] * 2)


def test_duplicate_selector() -> None:
    doc = {"a": [{"name": "x"}, {"name": "x"}]}
    with pytest.raises(PatchError, match="matches 2"):
        apply_edits(doc, [{"op": "set", "path": "/a/name=x/v", "value": 1}])


def test_diff_identical_and_changes() -> None:
    assert diff_plannings(PLANNING, copy.deepcopy(PLANNING))["identical"]
    b = apply_edits(
        PLANNING,
        [
            {"op": "set", "path": "/system/generator_array/name=g1/pmax", "value": 11},
            {"op": "remove", "path": "/system/generator_array/name=g2"},
            {
                "op": "add",
                "path": "/system/generator_array/-",
                "value": {"uid": 4, "name": "g4"},
            },
            {
                "op": "set",
                "path": "/options/model_options/use_kirchhoff",
                "value": True,
            },
            {"op": "remove", "path": "/options/model_options/use_single_bus"},
            {"op": "set", "path": "/system/name", "value": "t"},
            {"op": "set", "path": "/simulation", "value": {"block_array": []}},
            {"op": "remove", "path": "/system/bus_array"},
            {"op": "set", "path": "/system/line_array", "value": []},
        ],
    )
    d = diff_plannings(PLANNING, b)
    assert not d["identical"]
    kinds = {(c["kind"], c["path"]) for c in d["changes"]}
    assert ("changed", "system.generator_array[name=g1].pmax") in kinds
    assert ("removed", "system.generator_array[name=g2]") in kinds
    assert ("added", "system.generator_array[name=g4]") in kinds
    assert ("added", "options.model_options.use_kirchhoff") in kinds
    assert ("removed", "options.model_options.use_single_bus") in kinds
    assert ("changed", "system.name") in kinds
    assert ("added", "simulation") in kinds
    assert ("removed", "system.bus_array") in kinds
    assert ("added", "system.line_array") in kinds
    assert d["arrays"]["system.generator_array"] == {
        "a": 2,
        "b": 2,
        "added": 1,
        "removed": 1,
        "changed": 1,
    }
    back = diff_plannings(b, PLANNING)
    assert ("removed", "simulation") in {
        (c["kind"], c["path"]) for c in back["changes"]
    }


def test_diff_keys_limits_and_rendering() -> None:
    a = {
        "system": {
            "x_array": [{"uid": 1, "v": 1}, [1], {"name": "d"}, {"name": "d", "v": 2}]
        },
        "flat": 1,
        "text": "a" * 10,
    }
    b = {
        "system": {
            "x_array": [{"uid": 1, "v": 2}, [2], {"name": "d"}, {"name": "d", "v": 3}]
        },
        "flat": 2,
        "text": "b" * (MAX_VALUE_CHARS + 5),
    }
    d = diff_plannings(a, b, limit=2)
    assert d["truncated"] and d["total_changes"] > 2 and len(d["changes"]) == 2
    full = diff_plannings(a, b)
    paths = {c["path"]: c for c in full["changes"]}
    assert "system.x_array[uid=1].v" in paths
    assert "system.x_array[1]" in paths
    assert "system.x_array[name=d#3].v" in paths
    assert paths["flat"]["b"] == 2
    assert paths["text"]["b"].endswith("...")
    big = diff_plannings({"o": {"k": list(range(100))}}, {"o": {"k": list(range(101))}})
    assert big["changes"][0]["b"].endswith("...")
    small = diff_plannings({"o": {"k": [1]}}, {"o": {"k": [2]}})
    assert small["changes"][0]["b"] == "[2]"
