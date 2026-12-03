# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests for :mod:`gtopt_shared.system_builder`."""

from __future__ import annotations

import json

import pytest

from gtopt_shared.json_contracts import find_schema_problems
from gtopt_shared.system_builder import (
    UnknownFieldError,
    check_commitment_pmin,
    checked_item,
    commitment,
    committed_pmin_violations,
    demand,
    element,
    generator,
    reserve_prefix,
    reserve_provision,
    reserve_zone,
)


def test_element_keeps_caller_order_and_drops_none() -> None:
    item = element("generator_array", 3, "g3", pmax=10.0, bus=1, pmin=None, gcost=5)
    assert list(item) == ["uid", "name", "pmax", "bus", "gcost"]
    assert item == {"uid": 3, "name": "g3", "pmax": 10.0, "bus": 1, "gcost": 5}


def test_element_keeps_falsy_values() -> None:
    item = element("generator_array", 1, "g", pmin=0.0, gcost=0, capacity=[])
    assert item["pmin"] == 0.0
    assert item["gcost"] == 0
    assert item["capacity"] == []


def test_element_rejects_unknown_field() -> None:
    with pytest.raises(UnknownFieldError, match=r"'g1'.*pmn, zz"):
        element("generator_array", 1, "g1", zz=1, pmn=2.0)


def test_unknown_field_error_is_value_error() -> None:
    assert issubclass(UnknownFieldError, ValueError)


def test_element_rejects_unknown_array() -> None:
    with pytest.raises(ValueError, match="unknown System array 'nope_array'"):
        element("nope_array", 1, "x")


def test_generator_and_demand_wrappers() -> None:
    assert generator(1, "g", "b1", pmax=5.0) == {
        "uid": 1,
        "name": "g",
        "bus": "b1",
        "pmax": 5.0,
    }
    assert demand(2, "d", 7, lmax=[[1.0, 2.0]]) == {
        "uid": 2,
        "name": "d",
        "bus": 7,
        "lmax": [[1.0, 2.0]],
    }


def test_commitment_wrapper_order() -> None:
    uc = commitment(1, "g_uc", "g", pmin=2.0, relax=None, startup_cost=3.0)
    assert list(uc) == ["uid", "name", "generator", "pmin", "startup_cost"]
    with pytest.raises(UnknownFieldError):
        commitment(1, "g_uc", "g", min_up=3)


def test_reserve_zone_and_provision() -> None:
    zone = reserve_zone(1, "spin", urreq=[[5.0]], urcost=None, drreq=2.0)
    assert zone == {"uid": 1, "name": "spin", "urreq": [[5.0]], "drreq": 2.0}
    prov = reserve_provision(
        4, "g_spin", 2, [1], shared_headroom=True, urmax=3.0, urcost=None
    )
    assert list(prov) == [
        "uid",
        "name",
        "generator",
        "reserve_zones",
        "shared_headroom",
        "urmax",
    ]
    assert prov["reserve_zones"] == [1]


def test_built_items_pass_the_schema_walker() -> None:
    planning = {
        "system": {
            "generator_array": [generator(1, "g", 1, pmax=5.0)],
            "commitment_array": [commitment(1, "g_uc", 1, pmin=1.0)],
            "reserve_zone_array": [reserve_zone(1, "z", urreq=1.0)],
            "reserve_provision_array": [
                reserve_provision(1, "p", 1, [1], urmax=1.0, ur_provision_factor=1.0)
            ],
        }
    }
    # Round-trip through JSON: the builders emit plain JSON values.
    assert not find_schema_problems(json.loads(json.dumps(planning)))


@pytest.mark.parametrize(
    ("direction", "prefix"),
    [
        ("up", "ur"),
        ("Up", "ur"),
        (" UR ", "ur"),
        ("raise", "ur"),
        ("down", "dr"),
        ("Down", "dr"),
        ("dr", "dr"),
        ("Lower", "dr"),
    ],
)
def test_reserve_prefix(direction: str, prefix: str) -> None:
    assert reserve_prefix(direction) == prefix


def test_reserve_prefix_rejects_unknown() -> None:
    with pytest.raises(ValueError, match="unknown reserve direction 'sideways'"):
        reserve_prefix("sideways")


def test_committed_pmin_violations_by_uid_and_name() -> None:
    gens = [
        {"uid": 1, "name": "by_uid", "pmin": 5.0},
        {"uid": 2, "name": "by_name", "pmin": [[0.0, 2.0]]},
        {"uid": 3, "name": "zero", "pmin": 0.0},
        {"uid": 4, "name": "uncommitted", "pmin": 9.0},
        {"uid": 5, "name": "no_pmin"},
        {"uid": 6, "name": "file", "pmin": "pmin"},
        {"uid": 7, "name": "flag", "pmin": True},
        {"uid": 8, "name": "zeros", "pmin": [[0.0, 0.0]]},
    ]
    ucs = [
        {"generator": 1},
        {"generator": "by_name"},
        {"generator": 3},
        {"generator": 5},
        {"generator": "file"},
        {"generator": 7},
        {"generator": 8},
        {"name": "orphan"},
    ]
    assert committed_pmin_violations(gens, ucs) == ["by_uid", "by_name"]


def test_must_run_commitment_is_exempt() -> None:
    gens = [{"uid": 1, "name": "g", "pmin": 5.0}]
    assert committed_pmin_violations(gens, [{"generator": 1, "must_run": True}]) == []
    assert committed_pmin_violations(gens, [{"generator": 1, "must_run": False}]) == [
        "g"
    ]


def test_check_commitment_pmin() -> None:
    check_commitment_pmin({})
    check_commitment_pmin({"generator_array": None, "commitment_array": None})
    ok = {
        "generator_array": [{"uid": 1, "name": "g", "pmin": 0.0}],
        "commitment_array": [{"generator": 1, "pmin": 4.0}],
    }
    check_commitment_pmin(ok)
    bad = {
        "generator_array": [{"uid": 1, "name": "g", "pmin": 4.0}],
        "commitment_array": [{"generator": 1}],
    }
    with pytest.raises(ValueError, match="Commitment.pmin: g$"):
        check_commitment_pmin(bad)


def test_checked_item_returns_same_object() -> None:
    item = {"uid": 1, "name": "z", "urreq": None, "urcost": 5.0}
    assert checked_item("reserve_zone_array", item) is item
    assert item == {"uid": 1, "name": "z", "urreq": None, "urcost": 5.0}


def test_checked_item_rejects_unknown_field() -> None:
    with pytest.raises(UnknownFieldError, match="reserve_zone_array item 'z'"):
        checked_item("reserve_zone_array", {"uid": 1, "name": "z", "ureq": 1.0})
