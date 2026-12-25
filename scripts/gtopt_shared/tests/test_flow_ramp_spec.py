# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for gtopt_shared.flow_ramp_spec (``--flow-ramp`` specs)."""

import pytest

from gtopt_shared.flow_ramp_spec import apply_flow_ramps, parse_flow_ramp_spec


def test_parse_full_spec():
    name, ramp = parse_flow_ramp_spec(
        "RALCO:ramp_up=40,ramp_down=25.5,daily_band=120,initial_flow=80,"
        "soft=true,penalty=5,energy_factor=1.5"
    )
    assert name == "RALCO"
    assert ramp == {
        "ramp_up": 40.0,
        "ramp_down": 25.5,
        "daily_band": 120.0,
        "initial_flow": 80.0,
        "soft": True,
        "penalty": 5.0,
        "energy_factor": 1.5,
    }


def test_parse_soft_false_and_spaces():
    name, ramp = parse_flow_ramp_spec(" ww : ramp_down = 10 , soft = off ")
    assert name == "ww"
    assert ramp == {"ramp_down": 10.0, "soft": False}


@pytest.mark.parametrize(
    "spec",
    [
        "RALCO",  # no ':'
        ":ramp_up=1",  # no name
        "RALCO:",  # no body
        "RALCO:ramp_up",  # not key=value
        "RALCO:ramp_up=",  # empty value
        "RALCO:bogus=1",  # unknown key
        "RALCO:ramp_up=abc",  # not a number
        "RALCO:ramp_up=-1",  # negative
        "RALCO:ramp_up=1,energy_factor=0",  # zero energy factor
        "RALCO:soft=maybe",  # bad bool
        "RALCO:initial_flow=3",  # no limit set
    ],
)
def test_parse_errors(spec):
    with pytest.raises(ValueError):
        parse_flow_ramp_spec(spec)


def test_apply_turbine_wins_over_waterway():
    system = {
        "turbine_array": [{"name": "X"}, {"name": "T2"}],
        "waterway_array": [{"name": "X"}, {"name": "W"}],
    }
    missing = apply_flow_ramps(
        system, ["X:ramp_up=10", "W:daily_band=50", "nope:ramp_down=1"]
    )
    assert missing == ["nope"]
    assert system["turbine_array"][0]["flow_ramp"] == {"ramp_up": 10.0}
    assert "flow_ramp" not in system["waterway_array"][0]
    assert system["waterway_array"][1]["flow_ramp"] == {"daily_band": 50.0}
    assert "flow_ramp" not in system["turbine_array"][1]


def test_apply_no_specs_is_noop():
    system: dict = {"turbine_array": [{"name": "X"}]}
    assert not apply_flow_ramps(system, None)
    assert not apply_flow_ramps(system, [])
    assert "flow_ramp" not in system["turbine_array"][0]
    # Missing arrays are tolerated.
    assert apply_flow_ramps({}, ["X:ramp_up=1"]) == ["X"]
