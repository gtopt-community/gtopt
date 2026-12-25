"""Rule and default of ``--daily-cycle-reservoirs``."""

from __future__ import annotations

import argparse

import pytest

from gtopt_shared.cyclic_reservoirs import (
    add_daily_cycle_argument,
    daily_cycle_names,
    drop_volume_state,
)


@pytest.mark.parametrize(
    ("text", "names"),
    [
        (None, {"PANGUE", "PEHUENCHE"}),
        ("none", set()),
        ("", set()),
        ("cl_pangue, Ralco", {"PANGUE", "RALCO"}),
    ],
)
def test_names(text: str | None, names: set[str]) -> None:
    assert daily_cycle_names(text) == names


@pytest.mark.parametrize("daily", [True, False])
def test_drop_volume_state(daily: bool) -> None:
    res = {"name": "P", "eini": 1.0, "efin": 2.0, "efin_cost": 3.0, "emax": 4.0}
    drop_volume_state(res, daily_cycle=daily)
    assert res == {
        "name": "P",
        "emax": 4.0,
        "daily_cycle": daily,
        "use_state_variable": False,
    }


def test_argument_default() -> None:
    parser = argparse.ArgumentParser()
    add_daily_cycle_argument(parser, "help")
    assert parser.parse_args([]).daily_cycle_reservoirs == "PANGUE,PEHUENCHE"
