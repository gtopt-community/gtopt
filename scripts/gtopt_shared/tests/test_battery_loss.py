# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Battery self-discharge default and the SoC floors it cannot meet."""

from __future__ import annotations

from typing import Any

import pytest

from gtopt_shared.battery_loss import (
    LITHIUM_ANNUAL_STANDING_LOSS,
    SocHold,
    block_values,
    soc_hold_conflicts,
)

OFF = [80.0] * 11 + [0.0] * 8 + [80.0] * 5
FULL = [0.0] * 12 + [268.8] * 7 + [0.0] * 5
ROW = {"expression": '1 * battery("B").energy >= 0', "rhs": [FULL]}


def _sim(*counts: int) -> dict[str, Any]:
    stages, first = [], 0
    for c in counts:
        stages.append({"first_block": first, "count_block": c})
        first += c
    return {"block_array": [{"duration": 1.0}] * first, "stage_array": stages}


def _bat(**kw: Any) -> dict[str, Any]:
    return {
        "uid": 1,
        "name": "B",
        "emax": 268.8,
        "eini": 268.8,
        "pmax_charge": [OFF],
        "daily_cycle": False,
        "input_efficiency": 0.97,
        **kw,
    }


def _run(bat: dict[str, Any], rows: list[Any], sim: Any = None, **kw: Any) -> Any:
    system = {"battery_array": [bat], "generator_array": kw.pop("gens", [])}
    return soc_hold_conflicts(system, sim or _sim(24), rows, ["B"], **kw)


def _one(*args: Any, **kw: Any) -> SocHold:
    holds = _run(*args, **kw)
    assert len(holds) == 1
    hold: SocHold = holds[0]
    return hold


def test_default_is_two_percent_a_month() -> None:
    assert LITHIUM_ANNUAL_STANDING_LOSS == pytest.approx(0.02 * 12)


def test_block_values() -> None:
    assert block_values(2, 3, 0.0) == [2.0] * 3
    assert block_values([[1.0, 2.0], [3.0]], 2, 0.0) == [1.0, 2.0]
    assert block_values([1.0], 2, 9.0) == [9.0] * 2
    assert block_values("file", 1, 9.0) == [9.0]
    assert block_values(True, 1, 9.0) == [9.0]


def test_full_soc_held_without_charge() -> None:
    """CEN PCP BAT_ANDES_2A_FV_Export: SoC >= Capacity, charge off."""
    hold = _one(_bat(), [ROW])
    assert (hold.name, hold.stages, hold.hours) == ("B", [0], "13-19")
    # the same week as a circular cycle with a free start
    hold = _one(_bat(eini=0.0), [ROW], cyclic=True)
    assert hold.hours == "13-19"


def test_only_the_stages_that_need_it() -> None:
    sim = _sim(24, 24, 24)
    bat = _bat(pmax_charge=[OFF, OFF, [80.0] * 24])
    row = {**ROW, "rhs": [[0.0] * 24, FULL, FULL]}
    hold = _one(bat, [row], sim)
    assert (hold.stages, hold.hours) == ([1], "37-43")
    # charge off since the stage before: the loss accumulates in both
    bat = _bat(pmax_charge=[OFF[:11] + [0.0] * 13, [0.0] * 24, [80.0] * 24])
    hold = _one(bat, [row], sim)
    assert hold.stages == [0, 1]
    # circular: the day before the first one is the last one
    bat = _bat(pmax_charge=[[0.0] * 24, [80.0] * 24, [80.0] * 12 + [0.0] * 12])
    row = {**ROW, "rhs": [FULL, [0.0] * 24, [0.0] * 24]}
    hold = _one(bat, [row], sim, cyclic=True)
    assert hold.stages == [0, 2]


@pytest.mark.parametrize(
    "row",
    [
        {**ROW, "active": False},
        {**ROW, "penalty": 10.0},
        {**ROW, "penalty_mode": "soft"},
        {**ROW, "daily_sum": True},
        {**ROW, "expression": '0 * battery("B").energy >= 0'},
        {**ROW, "expression": '1 * battery("B").energy <= 0', "rhs": [[300.0] * 24]},
        {**ROW, "expression": 'battery("B").energy + battery("C").energy >= 0'},
        {**ROW, "rhs": [[100.0] * 24]},
    ],
)
def test_rows_that_hold_nothing(row: dict[str, Any]) -> None:
    assert not _run(_bat(), [row])


def test_row_forms() -> None:
    neg = [[-v for v in FULL]]
    assert _run(_bat(), [{"expression": "-1 * battery('B').energy <= 0", "rhs": neg}])
    held = {"expression": 'battery("B").energy = 268.8;'}
    assert _run(_bat(pmax_charge=0.0), [held])
    # a hard discharge program written for a lossless battery
    prog = [{"expression": 'battery("B").discharge = 11.2'}]
    assert _run(_bat(pmax_charge=0.0), prog)
    # a cap on the charge does the same as pmax_charge
    cap = {"expression": 'battery("B").charge <= 0', "rhs": [OFF]}
    assert _run(_bat(pmax_charge=80.0), [ROW, cap])
    assert not _run(_bat(pmax_charge=80.0), [ROW])


def test_charge_source_bounds_the_charge() -> None:
    bat = _bat(pmax_charge=80.0, charge_source="PV")
    gens = [{"uid": 7, "name": "PV", "pmax": [OFF]}]
    assert _run(bat, [ROW], gens=gens)
    assert _run({**bat, "charge_source": 7}, [ROW], gens=gens)


def test_other_floors() -> None:
    dead = {"pmax_charge": 0.0}
    assert _run(_bat(emin=268.8, **dead), [])
    assert _run(_bat(efin=268.8, **dead), [])
    assert not _run(_bat(efin=268.8, efin_cost=100.0, **dead), [])
    # gtopt's daily close (daily_cycle unset): efin == eini
    closed = _bat(**dead)
    del closed["daily_cycle"]
    hold = _one(closed, [])
    assert hold.hours == "24"


def test_not_the_loss() -> None:
    """Infeasible without any loss too: the self-discharge stays."""
    assert not _run(_bat(eini=0.0, pmax_charge=0.0), [ROW])
    # no emin, no charge: the cycle can stay empty
    assert not _run(_bat(pmax_charge=0.0), [], cyclic=True)
    # an emin the cycle cannot sustain
    assert _run(_bat(pmax_charge=0.0, emin=5.0), [], cyclic=True)
    # other batteries are not looked at
    system = {"battery_array": [_bat()]}
    assert not soc_hold_conflicts(system, _sim(24), [ROW], ["C"])


def test_weak_recharge_cycle() -> None:
    """The cycle settles where a small charge makes up the loss.

    ``0.97 * p`` MWh/h covers ``0.24 / 8760`` of the stored energy per hour:
    a charge of 2 kW holds 70.8 MWh, one of 5 kW 177 MWh.
    """
    row = {"expression": 'battery("B").energy >= 100'}
    assert not _run(_bat(pmax_charge=0.005), [row], cyclic=True)
    assert _run(_bat(pmax_charge=0.002), [row], cyclic=True)


def test_hours_text() -> None:
    assert SocHold("B", [0, 1, 2, 5, 7, 8]).hours == "1-3, 6, 8-9"
