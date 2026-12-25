# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the independent DC-OPF + reserve reference LP."""

from __future__ import annotations

import copy

import pytest

from gtopt_shared.dc_reference import UnsupportedCase, solve_dc_reference


def _case() -> dict:
    """Two buses, one 100 MW line (x 0.1 p.u.), cheap and dear unit."""
    return {
        "options": {"model_options": {"demand_fail_cost": 500.0}},
        "simulation": {
            "block_array": [{"uid": 1, "duration": 2}, {"uid": 2, "duration": 1}],
            "stage_array": [{"uid": 1}],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "name": "two",
            "bus_array": [
                {"uid": 1, "name": "a", "reference_theta": 0.0},
                {"uid": 2, "name": "b"},
            ],
            "generator_array": [
                {"uid": 1, "name": "cheap", "bus": "a", "capacity": 200, "gcost": 10},
                {
                    "uid": 2,
                    "name": "dear",
                    "bus": 2,
                    "pmin": 5,
                    "pmax": 50,
                    "gcost": 40,
                },
            ],
            "demand_array": [
                {"uid": 1, "name": "d", "bus": "b", "lmax": [[120.0, 200.0]]},
            ],
            "line_array": [
                {
                    "uid": 1,
                    "name": "l",
                    "bus_a": "a",
                    "bus_b": "b",
                    "reactance": 0.1,
                    "tmax_ab": 100,
                    "tmax_ba": 100,
                },
            ],
            "reserve_zone_array": [
                {"uid": 1, "name": "z", "urreq": 10, "drreq": 0},
            ],
            "reserve_provision_array": [
                {
                    "uid": 1,
                    "name": "r1",
                    "generator": "cheap",
                    "reserve_zones": "1",
                    "urmax": 50,
                    "drmax": 50,
                    "urcost": 1,
                },
                {
                    "uid": 2,
                    "name": "r2",
                    "generator": 2,
                    "reserve_zones": ["z"],
                    "urmax": 50,
                    "urcost": 2,
                },
            ],
        },
    }


def test_congested_dispatch_prices_and_reserve() -> None:
    ref = solve_dc_reference(_case())
    # block 1: the line carries 100 MW, the dear unit serves 20 MW
    assert ref.flow["l"][0] == pytest.approx(100.0)
    assert ref.generation["dear"][0] == pytest.approx(20.0)
    assert ref.lmp["b"][0] == pytest.approx(40.0)
    assert ref.lmp["a"][0] == pytest.approx(10.0)
    # block 2: 200 MW load, 150 MW supply at b side -> 50 MW shed at 500
    assert ref.shed["d"][1] == pytest.approx(50.0)
    assert ref.lmp["b"][1] == pytest.approx(500.0)
    # up reserve from the cheap unit (1 $/MW·h, headroom 100 MW)
    assert ref.up_reserve["cheap"][0] == pytest.approx(10.0)
    assert ref.up_price["z"][0] == pytest.approx(1.0)
    assert ref.down_price["z"][0] == pytest.approx(0.0)
    cost = 2 * (100 * 10 + 20 * 40 + 10) + (100 * 10 + 50 * 40 + 50 * 500 + 10)
    assert ref.objective == pytest.approx(cost)


def test_voltage_lines_and_scalar_values() -> None:
    case = _case()
    line = case["system"]["line_array"][0]
    line["reactance"] = 0.1 * 380**2 / 100
    line["voltage"] = 380
    case["system"]["demand_array"][0]["lmax"] = 120.0
    case["system"]["reserve_zone_array"][0].pop("drreq")
    ref = solve_dc_reference(case)
    assert ref.flow["l"] == pytest.approx([100.0, 100.0])
    assert "z" not in ref.down_price


@pytest.mark.parametrize(
    ("mutate", "msg"),
    [
        (lambda c: c["simulation"]["stage_array"].append({"uid": 2}), "one stage"),
        (lambda c: c["system"].update(battery_array=[]), "battery_array"),
        (lambda c: c["system"]["line_array"][0].pop("reactance"), "reactance"),
        (lambda c: c["system"]["demand_array"][0].update(lmax="file"), "inline"),
    ],
)
def test_unsupported(mutate, msg: str) -> None:
    case = copy.deepcopy(_case())
    mutate(case)
    with pytest.raises(UnsupportedCase, match=msg):
        solve_dc_reference(case)


def test_infeasible_raises() -> None:
    case = _case()
    case["system"]["generator_array"][1]["pmin"] = 500
    with pytest.raises(RuntimeError, match="reference LP failed"):
        solve_dc_reference(case)
