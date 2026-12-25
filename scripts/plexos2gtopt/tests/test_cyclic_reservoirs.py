"""PANGUE without a volume state in a PLEXOS conversion."""

from __future__ import annotations

import logging
from typing import Any

import pytest

from plexos2gtopt._cyclic_reservoirs import apply_cyclic_reservoirs
from plexos2gtopt.main import PLEXOS_LEGACY_PROFILES, make_parser


def _system(**arc: Any) -> dict[str, Any]:
    return {
        "junction_array": [
            {"name": "PANGUE"},
            {"name": "ANGOSTURA"},
            {"name": "PANGUE_ocean", "drain": True},
        ],
        "reservoir_array": [
            {
                "name": n,
                "eini": 8.0,
                "efin": 6.0,
                "efin_cost": 1.0,
                "spillway_cost": 3.6,
            }
            for n in ("PANGUE", "RALCO")
        ],
        "waterway_array": [
            {"name": "Vert_PANGUE", "junction_a": "PANGUE", "junction_b": "ANGOSTURA"}
            | arc
        ],
    }


def test_pangue_closes_over_the_week_and_spills_to_its_river() -> None:
    system = _system()
    assert apply_cyclic_reservoirs(system, None) == {"PANGUE": "Vert_PANGUE"}
    pangue, ralco = system["reservoir_array"]
    # daily_cycle false: a chronological week is not scaled to one day
    assert pangue == {
        "name": "PANGUE",
        "daily_cycle": False,
        "use_state_variable": False,
        "spillway_capacity": 0.0,
    }
    assert ralco["eini"] == 8.0 and "use_state_variable" not in ralco


@pytest.mark.parametrize("arc", [{"junction_b": "PANGUE_ocean"}, {"fmax": 10.0}])
def test_drain_stays_without_a_free_river_arc(
    arc: dict[str, Any], caplog: pytest.LogCaptureFixture
) -> None:
    system = _system(**arc)
    with caplog.at_level(logging.WARNING):
        assert apply_cyclic_reservoirs(system, "PANGUE") == {"PANGUE": None}
    assert system["reservoir_array"][0]["spillway_cost"] == 3.6
    assert "goes to the sink" in caplog.text


def test_no_spill_reservoir_has_no_warning(caplog: pytest.LogCaptureFixture) -> None:
    system = _system(fmax=10.0)
    del system["reservoir_array"][0]["spillway_cost"]
    with caplog.at_level(logging.WARNING):
        apply_cyclic_reservoirs(system, None)
    assert not caplog.records


def test_none_and_unknown_names(caplog: pytest.LogCaptureFixture) -> None:
    system = _system()
    assert not apply_cyclic_reservoirs(system, "none")
    assert system == _system()
    with caplog.at_level(logging.WARNING):
        assert not apply_cyclic_reservoirs(system, "NOPE")
    assert "not in the case: NOPE" in caplog.text


def test_cli_default_and_legacy() -> None:
    assert make_parser().parse_args(["x"]).daily_cycle_reservoirs == "PANGUE"
    cen = {t.dest: t.value for t in PLEXOS_LEGACY_PROFILES["cen"]}
    assert cen["daily_cycle_reservoirs"] == "none"
