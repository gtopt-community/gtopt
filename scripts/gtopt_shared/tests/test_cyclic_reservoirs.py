"""Rule and default of ``--daily-cycle-reservoirs``."""

from __future__ import annotations

import argparse
import logging
from typing import Any

import pytest

from gtopt_shared.cyclic_reservoirs import (
    add_daily_cycle_argument,
    daily_cycle_names,
    drop_volume_state,
    plain_block_stages,
    state_reservoirs_warning,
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
    # load-block stages start and end at eini; the PCP week starts free
    assert res == {
        "name": "P",
        "emax": 4.0,
        "daily_cycle": daily,
        "use_state_variable": False,
        **({"eini": 1.0} if daily else {}),
    }


@pytest.mark.parametrize(
    ("fields", "limits", "volume"),
    [
        ({"eini": 5.0, "emin": 2.0, "emax": 4.0}, {}, 4.0),
        ({"eini": 1.0, "emin": 2.0, "emax": 4.0}, {}, 2.0),
        ({"eini": 3.0, "emin": 2.0, "emax": 4.0}, {}, 3.0),
        # a schedule does not clip; the limits of the converter do
        ({"eini": 5.0, "emin": "emin", "emax": [[4.0]]}, {}, 5.0),
        ({"eini": 5.0, "emin": "emin"}, {"emin": 1.0, "emax": 4.5}, 4.5),
        ({"emin": 2.0, "emax": 4.0}, {}, None),
    ],
)
def test_initial_volume_inside_the_limits(
    fields: dict[str, Any],
    limits: dict[str, float],
    volume: float | None,
    caplog: pytest.LogCaptureFixture,
) -> None:
    res = {"name": "P", **fields}
    with caplog.at_level(logging.WARNING):
        drop_volume_state(res, **limits)
    assert res.get("eini") == volume
    assert ("hm3 used" in caplog.text) == (volume != fields.get("eini"))


def _simulation(*stages: tuple[float, dict[str, Any]]) -> dict[str, Any]:
    return {
        "block_array": [{"duration": h} for h, _ in stages],
        "stage_array": [
            {"uid": k + 1, "first_block": k, "count_block": 1, **fields}
            for k, (_, fields) in enumerate(stages)
        ],
    }


def test_plain_block_stages() -> None:
    day = {"period_hours": 24.0}
    chrono = {"chronological": True}
    assert not plain_block_stages(_simulation((168, chrono), (720, day)))
    # one stage of plain load blocks is enough; a wrapped day is needed
    assert plain_block_stages(_simulation((720, day), (720, {}))) == [2]
    not_periodic = {**day, "periodic": False}
    assert plain_block_stages(_simulation((720, not_periodic))) == [1]
    # inactive stages and stages of one day do not count
    assert not plain_block_stages(
        _simulation((720, day), (720, {"active": 0}), (24, {}))
    )
    # unless nothing in the case follows a day
    assert plain_block_stages(_simulation((24, {}), (720, {}))) == [1, 2]
    # blocks that the caller knows to be in clock order
    assert not plain_block_stages(_simulation((720, {}), (720, day)), {1})


def test_state_reservoirs_warning() -> None:
    text = state_reservoirs_warning(["PANGUE"], list(range(1, 9)), "Use --x.")
    assert (
        "PANGUE: NOT CYCLIC" in text and "8 stage(s) (uid 1, 2, 3, 4, 5, ...)" in text
    )
    assert "*** Use --x." in text and len(text.splitlines()) > 8


def test_argument_default() -> None:
    parser = argparse.ArgumentParser()
    add_daily_cycle_argument(parser, "help")
    assert parser.parse_args([]).daily_cycle_reservoirs == "PANGUE,PEHUENCHE"
