# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--fuel-day-limits``: daily fuel rows as ``Fuel.max_offtake_day``."""

from __future__ import annotations

import copy
from typing import Any

import pytest

from plexos2gtopt._day_limits import FUEL_DAY_LIMIT_MODES, lift_fuel_day_limits
from plexos2gtopt.main import PLEXOS_LEGACY_PROFILES, make_parser

HOURS = 72


def _planning(**stage: Any) -> dict[str, Any]:
    return {
        "simulation": {
            "block_array": [{"uid": h + 1, "duration": 1} for h in range(HOURS)],
            "stage_array": [
                {
                    "uid": 1,
                    "first_block": 0,
                    "count_block": HOURS,
                    "chronological": True,
                    **stage,
                }
            ],
        },
        "system": {
            "fuel_array": [{"uid": 1, "name": "gas"}, {"uid": 2, "name": "diesel"}],
            "generator_array": [
                {"uid": 1, "name": "a", "fuel": "gas", "heat_rate": 0.2, "pmax": 100},
                {"uid": 2, "name": "b", "fuel": 1, "heat_rate": 0.3, "pmax": [[50]]},
                {"uid": 3, "name": "off", "fuel": "gas", "heat_rate": 0.4, "pmax": 0.0},
                {"uid": 4, "name": "d", "fuel": "diesel", "heat_rate": 0.25},
            ],
        },
    }


LHS = '0.2 * generator("a").generation + 0.3 * generator("b").generation'


def _gas_rows(lhs: str = LHS) -> list[dict[str, Any]]:
    """Day0 = 6 h, two whole days, Day3 = 18 h with a prorated cap."""
    windows = [range(1, 7), range(7, 31), range(31, 55), range(55, 73)]
    caps = [100, 500, 0, 375]
    return [
        {
            "uid": k + 1,
            "name": f"Gas_MaxOpDay{k}_Own",
            "expression": f"{lhs} <= {cap}, for(block in "
            f"{{{', '.join(map(str, blocks))}}})",
            "constraint_type": "energy",
            "daily_sum": True,
            "directive": {"kind": "daily_budget", "scope": "gas_maxopday:Own"},
        }
        for k, (cap, blocks) in enumerate(zip(caps, windows, strict=True))
    ]


def _fuel_row(caps: list[float]) -> dict[str, Any]:
    return {
        "uid": 9,
        "name": "FueMaxOffDay_diesel",
        "expression": '0.25 * generator("d").generation <= 1e+12',
        "rhs": [[c for c in caps for _ in range(24)]],
        "penalty": 1000.0,
        "constraint_type": "energy",
        "daily_sum": True,
        "directive": {"kind": "daily_budget", "scope": "fuel:diesel"},
    }


OTHER = {"uid": 20, "name": "other", "expression": 'generator("a").generation <= 5'}


def test_gas_days_become_a_rate_from_six() -> None:
    planning = _planning()
    kept, report = lift_fuel_day_limits(planning, [*_gas_rows(), OTHER])
    assert kept == [OTHER]
    assert not report.kept
    assert len(report.native["gas"]) == 4
    gas = planning["system"]["fuel_array"][0]
    assert gas["offtake_day_start_hour"] == 6.0
    assert "max_offtake_day_cost" not in gas
    [rates] = gas["max_offtake_day"]
    assert len(rates) == HOURS
    # sum of rate * hours / 24 gives back each cap
    assert sum(rates[:6]) / 24 == pytest.approx(100)
    assert sum(rates[6:30]) / 24 == pytest.approx(500)
    assert sum(rates[30:54]) == 0
    assert sum(rates[54:]) / 24 == pytest.approx(375)


@pytest.mark.parametrize("hours", [24, 48])
def test_shorter_horizon_keeps_the_days_it_has(hours: int) -> None:
    """The rows of the whole week in a case of its first day or two days."""
    planning = _planning(count_block=hours)
    del planning["simulation"]["block_array"][hours:]
    kept, report = lift_fuel_day_limits(planning, _gas_rows())
    assert not kept
    assert not report.kept
    [rates] = planning["system"]["fuel_array"][0]["max_offtake_day"]
    assert len(rates) == hours
    assert sum(rates[:6]) / 24 == pytest.approx(100)
    # each row keeps its own cap on the hours of the case
    assert sum(rates[6:30]) / 24 == pytest.approx(500)
    assert sum(rates[30:]) == 0


def test_rows_after_the_horizon_limit_nothing() -> None:
    planning = _planning(count_block=24)
    del planning["simulation"]["block_array"][24:]
    rows = _gas_rows()[2:]
    kept, report = lift_fuel_day_limits(planning, rows)
    assert kept == rows
    assert "no day of the horizon" in report.kept["gas_maxopday:Own"]
    assert "max_offtake_day" not in planning["system"]["fuel_array"][0]


def test_solution_caps_are_soft_calendar_days() -> None:
    planning = _planning()
    kept, _ = lift_fuel_day_limits(planning, [_fuel_row([260, 300, 280])])
    assert not kept
    fuel = planning["system"]["fuel_array"][1]
    assert fuel["max_offtake_day_cost"] == 1000.0
    assert "offtake_day_start_hour" not in fuel
    assert fuel["max_offtake_day"][0][::24] == [260, 300, 280]
    planning = _planning()
    lift_fuel_day_limits(planning, [_fuel_row([40, 40, 40])])
    assert planning["system"]["fuel_array"][1]["max_offtake_day"] == 40


def test_option_keeps_the_rows() -> None:
    planning = _planning()
    before = copy.deepcopy(planning)
    rows = _gas_rows()
    kept, report = lift_fuel_day_limits(planning, rows, mode="constraints")
    assert kept == rows
    assert planning == before
    assert not report.native
    with pytest.raises(ValueError, match="--fuel-day-limits"):
        lift_fuel_day_limits(planning, rows, mode="x")
    args = make_parser().parse_args(["-i", "x"])
    assert args.fuel_day_limits == FUEL_DAY_LIMIT_MODES[0] == "native"


@pytest.mark.parametrize(
    "stage",
    [
        {"chronological": False},
        {"period_hours": 24},
        {"periodic": True},
        {"start_hour": 12},
    ],
)
def test_other_stages_keep_the_rows(stage: dict[str, Any]) -> None:
    rows = _gas_rows()
    kept, _ = lift_fuel_day_limits(_planning(**stage), rows)
    assert kept == rows


def test_not_selected_or_inactive_rows_are_not_touched() -> None:
    rows = _gas_rows()
    kept, _ = lift_fuel_day_limits(_planning(), rows, selected=lambda uc: False)
    assert kept == rows
    off = [{**r, "active": False} for r in rows]
    assert lift_fuel_day_limits(_planning(), off)[0] == off


def _two_fuels() -> list[dict[str, Any]]:
    return _gas_rows(LHS + ' + 0.25 * generator("d").generation')


def _penalty_on_one_day() -> list[dict[str, Any]]:
    rows = _gas_rows()
    rows[1]["penalty"] = 5.0
    return rows


def _short_rhs() -> list[dict[str, Any]]:
    row = _fuel_row([1, 1, 1])
    row["rhs"] = [[1.0]]
    return [row]


def _calendar_blocks() -> list[dict[str, Any]]:
    rows = _gas_rows()[:2]
    for row, blocks in zip(rows, ("1, 2", "3, 4"), strict=True):
        row["expression"] = f"{LHS} <= 5, for(block in {{{blocks}}})"
    return rows


@pytest.mark.parametrize(
    ("rows", "reason"),
    [
        (_gas_rows('0.2 * generator("a").generation'), "burn gas outside"),
        (_gas_rows(LHS.replace("0.3", "0.31")), "not its heat rate times"),
        (_gas_rows(LHS.replace('"b"', '"zz"')), "has no fuel"),
        (_gas_rows(LHS + ' + 1 * line("l").flow'), "other terms"),
        ([{**_gas_rows()[0], "expression": "0 >= 1"}], "plain '<='"),
        (_gas_rows()[:-1], "not one per day"),
        (_calendar_blocks(), "not one per day"),
        (_penalty_on_one_day(), "different units or penalties"),
        ([_fuel_row([5, 5, 1e12])], "no limit"),
        (_short_rhs(), "one value per block"),
    ],
)
def test_rows_that_stay(rows: list[dict[str, Any]], reason: str) -> None:
    planning = _planning()
    before = copy.deepcopy(planning)
    kept, report = lift_fuel_day_limits(planning, rows)
    assert kept == rows
    assert planning == before
    assert reason in next(iter(report.kept.values()))


def test_a_row_over_several_days_stays() -> None:
    """Two rows that do not follow the gas days cannot be one field."""
    rows = _gas_rows()[:2]
    for row, blocks in zip(rows, (range(1, 37), range(37, 73)), strict=True):
        text = ", ".join(map(str, blocks))
        row["expression"] = f"{LHS} <= 5, for(block in {{{text}}})"
    kept, report = lift_fuel_day_limits(_planning(), rows)
    assert kept == rows
    assert "not one per day" in report.kept["gas_maxopday:Own"]


def test_a_fuel_takes_one_daily_limit() -> None:
    planning = _planning()
    second = _fuel_row([7, 7, 7])
    second["expression"] = f"{LHS} <= 1e+12"
    second["directive"] = {"kind": "daily_budget", "scope": "fuel:gas"}
    kept, report = lift_fuel_day_limits(planning, [*_gas_rows(), second])
    assert not kept
    assert report.groups == {"fuel_gas": ["FueMaxOffDay_diesel"]}
    assert planning["system"]["fuel_group_array"] == [
        {
            "uid": 1,
            "name": "fuel_gas",
            "fuels": ["gas"],
            "max_offtake_day": 7,
            "max_offtake_day_cost": 1000.0,
        }
    ]


def test_gas_days_of_two_fuels_become_a_group() -> None:
    planning = _planning()
    kept, report = lift_fuel_day_limits(planning, _two_fuels())
    assert not kept
    assert len(report.groups["gas_maxopday_Own"]) == 4
    [group] = planning["system"]["fuel_group_array"]
    assert group["fuels"] == ["gas", "diesel"]
    assert "coefficients" not in group
    assert group["offtake_day_start_hour"] == 6.0
    assert sum(group["max_offtake_day"][0][6:30]) / 24 == pytest.approx(500)
    assert all("max_offtake_day" not in f for f in planning["system"]["fuel_array"])


def _day_row(
    lhs: str, caps: list[float], name: str = "Diesel_OffTakeDay"
) -> dict[str, Any]:
    """An ``RHS Day`` row: 1/24 of the cap in every hour, rounded."""
    return {
        "uid": 30,
        "name": name,
        "expression": f"{lhs} <= {caps[0]}",
        "rhs": [[round(c / 24, 6) for c in caps for _ in range(24)]],
    }


def test_rhs_day_row_becomes_a_group() -> None:
    lhs = LHS + ' + 0.25 * generator("d").generation'
    row = _day_row(lhs, [9277.0] * 3)
    planning = _planning()
    # Without the mark of the parser the row is a limit of each hour.
    assert lift_fuel_day_limits(planning, [row])[0] == [row]
    kept, report = lift_fuel_day_limits(
        planning, [row, OTHER], day_budgets={"Diesel_OffTakeDay"}
    )
    assert kept == [OTHER]
    assert report.groups == {"Diesel_OffTakeDay": ["Diesel_OffTakeDay"]}
    assert planning["system"]["fuel_group_array"] == [
        {
            "uid": 1,
            "name": "Diesel_OffTakeDay",
            "fuels": ["gas", "diesel"],
            "max_offtake_day": 9277.0,
        }
    ]


def test_weights_and_days_of_a_group() -> None:
    # Diesel counts double: coefficient 0.5, heat rate 0.25.
    row = _day_row(LHS + ' + 0.5 * generator("d").generation', [240, 480, 0])
    row["penalty"] = 7.0
    planning = _planning()
    kept, _ = lift_fuel_day_limits(planning, [row], day_budgets={row["name"]})
    assert not kept
    [group] = planning["system"]["fuel_group_array"]
    assert group["coefficients"] == pytest.approx([1.0, 2.0])
    assert group["max_offtake_day"][0][::24] == pytest.approx([240, 480, 0])
    assert group["max_offtake_day_cost"] == 7.0


def test_rhs_day_row_of_one_fuel_is_a_field_of_the_fuel() -> None:
    row = _day_row('0.25 * generator("d").generation', [10000.0] * 3, "Diesel_X")
    planning = _planning()
    kept, report = lift_fuel_day_limits(planning, [row], day_budgets={"Diesel_X"})
    assert not kept
    assert report.native == {"diesel": ["Diesel_X"]}
    assert planning["system"]["fuel_array"][1]["max_offtake_day"] == 10000.0
    assert "fuel_group_array" not in planning["system"]


def _some_hours() -> dict[str, Any]:
    row = _day_row(LHS, [5.0] * 3)
    del row["rhs"]
    row["expression"] = f"{LHS} <= 5, for(block in {{1, 2}})"
    return row


@pytest.mark.parametrize(
    ("row", "gen", "reason"),
    [
        (_some_hours(), {}, "has no limit"),
        (_day_row(LHS, [5.0, 5.0, 1e12]), {}, "a day of the horizon has no limit"),
        (_day_row(LHS, [5.0] * 3), {"heat_rate": [[0.2]]}, "no single heat rate"),
        (
            _day_row(LHS, [5.0] * 3),
            {"heat_rate_segments": [0.1, 0.3]},
            "heat rate per segment",
        ),
    ],
)
def test_rhs_day_rows_that_stay(
    row: dict[str, Any], gen: dict[str, Any], reason: str
) -> None:
    planning = _planning()
    planning["system"]["generator_array"][0].update(gen)
    kept, report = lift_fuel_day_limits(planning, [row], day_budgets={row["name"]})
    assert kept == [row]
    assert reason in report.kept[row["name"]]


def test_fuel_without_load_keeps_the_row() -> None:
    planning = _planning()
    planning["system"]["commitment_array"] = [
        {"uid": 1, "name": "a", "generator": "a", "noload_fuel": 3.0}
    ]
    row = _day_row(LHS, [5.0] * 3)
    kept, report = lift_fuel_day_limits(planning, [row], day_budgets={row["name"]})
    assert kept == [row]
    assert "without load" in report.kept[row["name"]]


def test_legacy_profile_keeps_the_rows() -> None:
    parser = make_parser()
    toggles = {t.dest: t.value for t in PLEXOS_LEGACY_PROFILES["cen"]}
    assert toggles["fuel_day_limits"] == "constraints"
    args = parser.parse_args(["-i", "x", "--legacy-profile", "cen"])
    assert args.legacy_profile == "cen"
