# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Week blocks of the SDDP stage (``gtopt-daily coarsen``)."""

import json
from datetime import date, timedelta
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

from gtopt_daily import coarsen
from gtopt_daily.coarsen import (
    coarsen_case,
    coarsen_stage_frame,
    make_block_map,
    parse_breaks,
)
from gtopt_daily.main import case_json, main

GRID = "0,6,8,13,18,23"


def _case(tmp_path: Path) -> Path:
    """Two hourly days and one month stage of two blocks (700 h, 20 h)."""
    d = tmp_path / "hourly"
    (d / "Generator").mkdir(parents=True)
    (d / "Line").mkdir()
    (d / "BlockHourMap").mkdir()
    (d / "results").mkdir()
    (d / "results" / "x.txt").write_text("old", encoding="utf-8")
    stage = [1] * 24 + [2] * 24 + [3] * 2
    df = pd.DataFrame(
        {
            "stage": np.array(stage, np.int32),
            "block": np.arange(1, 51, dtype=np.int32),
            "uid": np.int32(7),
            "value": np.arange(50, dtype=float),
        }
    )
    df.to_parquet(d / "Generator" / "pmax.parquet", index=False)
    # in service from 07:00 of day 1: the 06-08 block is mixed
    df.assign(value=(df["block"] > 7).astype(float)).to_parquet(
        d / "Line" / "in_service.parquet", index=False
    )
    pd.DataFrame({"stage": [1, 3], "uid": [1, 1], "value": [5.0, 6.0]}).to_parquet(
        d / "Generator" / "emax.parquet", index=False
    )
    pd.DataFrame(
        {"hour": np.arange(50, dtype=np.int32), "block": np.arange(1, 51)}
    ).to_parquet(d / "BlockHourMap" / "block_hour_map.parquet", index=False)
    (d / "uc.pampl").write_text(
        '# head\nconstraint terminal:\n  reservoir("R").efin >= 3, '
        'for(block in {48});\n\nconstraint ramp_a:\n  generator("g").generation'
        ' - generator("g").generation_prev <= 5, for(stage in 1..2);\n',
        encoding="utf-8",
    )
    case = {
        "options": {"method": "cascade"},
        "simulation": {
            "block_array": [{"uid": k + 1, "duration": 1.0} for k in range(48)]
            + [{"uid": 49, "duration": 700.0}, {"uid": 50, "duration": 20.0}],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 24, "chronological": True},
                {
                    "uid": 2,
                    "first_block": 24,
                    "count_block": 24,
                    "commitment_breaks": [0, 12],
                },
                {"uid": 3, "first_block": 48, "count_block": 2},
            ],
            "phase_array": [
                {"uid": 1, "first_stage": 0, "count_stage": 2},
                {"uid": 2, "first_stage": 2, "count_stage": 1},
            ],
        },
        "system": {
            "name": "d",
            "flow_array": [
                {
                    "uid": 1,
                    "discharge": [
                        [[float(h) for h in range(24)], [1.0] * 24, [3.0, 4.0]]
                    ],
                }
            ],
            "user_constraint_array": [
                {"name": "gas", "expression": "x <= 1, for(block in 7..30)"},
                {"name": "late", "expression": "x <= 1, for(block in {50})"},
                {"name": "ramp_b", "expression": "a.flow - a.flow_prev <= 1"},
                {"name": "plain"},
            ],
        },
    }
    (d / "d.json").write_text(json.dumps(case), encoding="utf-8")
    return d / "d.json"


def test_coarsen_case(tmp_path: Path) -> None:
    """Blocks, tables, inline lists and constraints of the block case."""
    src = _case(tmp_path)
    before = src.read_text(encoding="utf-8")
    out = tmp_path / "blocks"
    rep = coarsen_case(src, out, GRID, week_mode="days")
    data = json.loads((out / "d_blocks.json").read_text(encoding="utf-8"))
    sim, system = data["simulation"], data["system"]

    dur = [b["duration"] for b in sim["block_array"]]
    assert dur == [6, 2, 5, 5, 5, 1] * 2 + [700, 20]
    assert [b["uid"] for b in sim["block_array"]] == list(range(1, 15))
    assert [s["first_block"] for s in sim["stage_array"]] == [0, 6, 12]
    assert [s["count_block"] for s in sim["stage_array"]] == [6, 6, 2]
    assert "commitment_breaks" not in sim["stage_array"][1]
    assert sim["phase_array"] == json.loads(before)["simulation"]["phase_array"]

    pmax = pd.read_parquet(out / "Generator" / "pmax.parquet")
    assert pmax["block"].tolist() == list(range(1, 15))
    assert pmax["value"].tolist()[:6] == [2.5, 6.5, 10.0, 15.0, 20.0, 23.0]
    assert pmax["value"].tolist()[-2:] == [48.0, 49.0]
    # the energy of every stage is kept
    hourly = pd.read_parquet(src.parent / "Generator" / "pmax.parquet")
    assert np.dot(pmax["value"][:12], dur[:12]) == pytest.approx(
        hourly["value"][:48].sum()
    )
    status = pd.read_parquet(out / "Line" / "in_service.parquet")["value"]
    assert set(status) <= {0.0, 1.0}
    assert rep.mixed_status == {"Line/in_service.parquet": 1}
    assert pd.read_parquet(out / "Generator" / "emax.parquet")["value"].tolist() == [
        5.0,
        6.0,
    ]
    bhm = pd.read_parquet(out / "BlockHourMap" / "block_hour_map.parquet")
    assert bhm["block"].tolist()[:8] == [1] * 6 + [2] * 2
    assert bhm["block"].tolist()[-2:] == [13, 14]

    assert system["flow_array"][0]["discharge"][0] == [
        [2.5, 6.5, 10.0, 15.0, 20.0, 23.0],
        [1.0] * 6,
        [3.0, 4.0],
    ]
    uc = {u["name"]: u for u in system["user_constraint_array"]}
    # gas day 06:00 -> 06:00 = blocks 2..7
    assert uc["gas"]["expression"].endswith("block in {2, 3, 4, 5, 6, 7})")
    assert uc["late"]["expression"].endswith("block in {14})")
    assert uc["ramp_b"]["active"] is False
    pampl = (out / "uc.pampl").read_text(encoding="utf-8")
    assert "for(block in {12})" in pampl
    assert "inactive constraint ramp_a" in pampl
    assert rep.ramp_rows_off == ["ramp_b", "ramp_a"]
    assert rep.end_rows_moved == 0  # 23-24 is a block of its own
    assert rep.week_blocks == (48, 12)
    assert not (out / "results").exists()
    assert src.read_text(encoding="utf-8") == before


def test_range_across_a_block(tmp_path: Path) -> None:
    """A gas day starting at 06:00 does not fit a grid without that break."""
    with pytest.raises(ValueError, match="cuts a week block"):
        coarsen_case(_case(tmp_path), tmp_path / "o", "cne5", week_mode="days")


def test_end_row_moves(tmp_path: Path) -> None:
    """An ``efin`` row on the last hour moves to the block that ends there."""
    src = _case(tmp_path)
    data = json.loads(src.read_text(encoding="utf-8"))
    data["system"]["user_constraint_array"] = []
    src.write_text(json.dumps(data), encoding="utf-8")
    rep = coarsen_case(src, tmp_path / "o", "6h", week_mode="days")
    assert rep.end_rows_moved == 1
    assert "for(block in {8})" in (tmp_path / "o" / "uc.pampl").read_text("utf-8")


def test_errors(tmp_path: Path) -> None:
    """Output guards, an already coarse week and unknown blocks."""
    src = _case(tmp_path)
    with pytest.raises(ValueError, match="outside"):
        coarsen_case(src, src.parent / "in")
    out = tmp_path / "o"
    coarsen_case(src, out, GRID, week_mode="days")
    with pytest.raises(FileExistsError):
        coarsen_case(src, out, GRID, week_mode="days")
    coarsen_case(src, out, GRID, week_mode="days", force=True)
    with pytest.raises(ValueError, match="whole days of hourly"):
        coarsen_case(out / "d_blocks.json", tmp_path / "o2")
    data = json.loads(src.read_text(encoding="utf-8"))
    data["system"]["user_constraint_array"][0]["expression"] = "for(block in {99})"
    src.write_text(json.dumps(data), encoding="utf-8")
    with pytest.raises(ValueError, match="unknown blocks"):
        coarsen_case(src, out, GRID, week_mode="days", force=True)


def test_unknown_block_in_table(tmp_path: Path) -> None:
    """A table row on a block that does not exist is an error."""
    src = _case(tmp_path)
    p = src.parent / "Generator" / "pmax.parquet"
    df = pd.read_parquet(p)
    df.loc[0, "block"] = 99
    df.to_parquet(p, index=False)
    with pytest.raises(ValueError, match="unknown block uids"):
        coarsen_case(src, tmp_path / "o", GRID, week_mode="days")


@pytest.mark.parametrize(
    ("spec", "hours"),
    [
        (GRID, [0, 6, 8, 13, 18, 23]),
        ("cne5", [0, 3, 8, 13, 18, 23]),
        ("6h", [0, 6, 12, 18]),
    ],
)
def test_parse_breaks(spec: str, hours: list[int]) -> None:
    """Named grids, periods and explicit hours."""
    assert parse_breaks(spec) == hours


@pytest.mark.parametrize("spec", ["5h", "x", "1,6", "0,8,6", "0,24"])
def test_parse_breaks_errors(spec: str) -> None:
    """Bad specs are rejected."""
    with pytest.raises(ValueError, match="block"):
        parse_breaks(spec)


def test_cli(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    """``gtopt-daily coarsen``; the result is again a valid case directory."""
    src = _case(tmp_path)
    out = tmp_path / "o"
    assert (
        main(
            [
                "coarsen",
                str(src.parent),
                "-o",
                str(out),
                "-n",
                "wk",
                "--week-mode",
                "days",
            ]
            + ["--week-blocks", GRID]
        )
        == 0
    )
    assert json.loads(capsys.readouterr().out)["week_blocks"] == [48, 12]
    assert case_json(out).name == "wk.json"


def _typical(tmp_path: Path) -> Path:
    """The case of :func:`_case` with per-stage data and daily budgets."""
    src = _case(tmp_path)
    data = json.loads(src.read_text(encoding="utf-8"))
    energy = {"constraint_type": "energy", "daily_sum": True}
    gas = '2 * generator("g").generation'
    data["system"]["battery_array"] = [
        {"name": "b", "cycle_close": ["none", "le"], "emax": [1.0, 2.0, 3.0]}
    ]
    data["system"]["fuel_array"] = [{"name": "f", "max_offtake": [5.0, 6.0, 7.0]}]
    data["system"]["user_constraint_array"] = [
        {
            "uid": k + 1,
            "name": f"Gas_MaxOpDay{k}_A",
            "expression": f"{gas} <= {cap}, for(block in {rng})",
            "active_stages": [1, 1, 0],
            **energy,
        }
        for k, (cap, rng) in enumerate([(10, "1..6"), (40, "7..30"), (30, "31..48")])
    ] + [
        {"uid": 8, "name": "day", "expression": f"{gas} >= 20", **energy},
        {"uid": 9, "name": "sch", "expression": f"{gas} <= 1", "rhs": "rhs", **energy},
        {"uid": 10, "name": "wk", "expression": f"{gas} <= 1, for(stage in 1..2)"},
    ]
    src.write_text(json.dumps(data), encoding="utf-8")
    (src.parent / "UserConstraint").mkdir()
    pd.DataFrame(
        {
            "stage": [1] * 24 + [2] * 24,
            "block": range(1, 49),
            "uid": 9,
            "value": [100.0] * 24 + [50.0] * 24,
        }
    ).to_parquet(src.parent / "UserConstraint" / "rhs.parquet", index=False)
    return src


def test_typical_day(tmp_path: Path) -> None:
    """The week as one stage of 12 blocks of 2 h per day."""
    src = _typical(tmp_path)
    out = tmp_path / "o"
    rep = coarsen_case(src, out)
    data = json.loads((out / "d_blocks.json").read_text(encoding="utf-8"))
    sim, system = data["simulation"], data["system"]
    assert [b["duration"] for b in sim["block_array"]] == [4.0] * 12 + [700, 20]
    assert [s["uid"] for s in sim["stage_array"]] == [1, 2]
    assert [s["count_block"] for s in sim["stage_array"]] == [12, 2]
    assert "chronological" not in sim["stage_array"][0]
    assert [(p["first_stage"], p["count_stage"]) for p in sim["phase_array"]] == [
        (0, 1),
        (1, 1),
    ]
    assert rep.week_blocks == (48, 12)

    pmax = pd.read_parquet(out / "Generator" / "pmax.parquet")
    # hours 0, 1 of both days: mean(0, 1, 24, 25)
    assert pmax["value"].iloc[0] == 12.5
    assert pmax["stage"].tolist() == [1] * 12 + [2, 2]
    assert pmax["value"].iloc[:12].sum() * 4 == pytest.approx(sum(range(48)))
    emax = pd.read_parquet(out / "Generator" / "emax.parquet")
    assert emax["stage"].tolist() == [1, 2]
    assert system["battery_array"][0]["cycle_close"] == ["le"]
    assert system["battery_array"][0]["emax"] == [2.0, 3.0]
    assert system["fuel_array"][0]["max_offtake"] == [11.0, 7.0]
    assert system["flow_array"][0]["discharge"][0][0][0] == 0.75

    uc = {u["name"]: u for u in system["user_constraint_array"]}
    lhs = 'sum{b in stage} dur[b] * (2 * generator("g").generation)'
    assert uc["Gas_MaxOpWeek_A"]["expression"] == f"{lhs} <= 80.0"
    assert uc["Gas_MaxOpWeek_A"]["active_stages"] == [1, 0]
    assert uc["day"]["expression"] == f"{lhs} >= 40.0"
    assert uc["sch"]["expression"] == f"{lhs} <= 150.0"
    assert "rhs" not in uc["sch"]
    assert all(uc[n]["scope"] == "stage" for n in rep.weekly_budgets)
    assert uc["wk"]["expression"].endswith("for(stage in {1})")
    assert "for(block in {12})" in (out / "uc.pampl").read_text(encoding="utf-8")


def test_typical_day_keeps_the_daily_fuel_cap(tmp_path: Path) -> None:
    """``max_offtake_day`` is a rate: its mean keeps the total of the week."""
    src = _typical(tmp_path)
    data = json.loads(src.read_text(encoding="utf-8"))
    hourly = [[40.0] * 6 + [240.0] * 18, [240.0] * 6 + [80.0] * 18, [900.0] * 2]
    data["system"]["fuel_array"][0].update(
        max_offtake_day=hourly, max_offtake_day_cost=9.0, offtake_day_start_hour=6
    )
    src.write_text(json.dumps(data), encoding="utf-8")
    coarsen_case(src, tmp_path / "o")
    out = json.loads((tmp_path / "o" / "d_blocks.json").read_text(encoding="utf-8"))
    fuel = out["system"]["fuel_array"][0]
    cap = fuel["max_offtake_day"]
    dur = [b["duration"] for b in out["simulation"]["block_array"]]
    assert [len(row) for row in cap] == [12, 2]
    assert np.dot(cap[0], dur[:12]) == pytest.approx(sum(hourly[0]) + sum(hourly[1]))
    assert cap[1] == [900.0, 900.0]
    assert fuel["max_offtake_day_cost"] == 9.0
    assert fuel["offtake_day_start_hour"] == 6


def test_start_count_rows_off(tmp_path: Path) -> None:
    """Rows that count start-ups are off in the block case, not an error."""
    src = _typical(tmp_path)
    data = json.loads(src.read_text(encoding="utf-8"))
    crew = 'commitment("a").startup + commitment("b").shutdown <= 2'
    data["system"]["user_constraint_array"] += [
        {"uid": 20, "name": "crew", "expression": crew, "daily_sum": True},
        {
            "uid": 21,
            "name": "unused",
            "expression": 'commitment("a").status <= 0',
            "daily_sum": True,
            "active": False,
        },
    ]
    src.write_text(json.dumps(data), encoding="utf-8")
    out = tmp_path / "o"
    rep = coarsen_case(src, out, GRID)
    new = json.loads(case_json(out).read_text(encoding="utf-8"))
    uc = {u["name"]: u for u in new["system"]["user_constraint_array"]}
    assert uc["crew"]["active"] is False
    assert uc["crew"]["expression"] == crew
    assert "daily_sum" not in uc["crew"]
    assert uc["unused"]["active"] is False
    assert rep.start_rows_off == ["crew"]


@pytest.mark.parametrize(
    ("index", "change", "match"),
    [
        (3, {"active_stages": [1, 1, 1]}, "outside the week"),
        (3, {"constraint_type": "raw"}, "unsupported"),
        (3, {"expression": "x <= 1, for(block in 1..6)"}, "part of the week"),
        (1, {"expression": "y <= 1, for(block in 7..30)"}, "differ"),
        (4, {"uid": 99}, "no limit"),
        (5, {"expression": "x <= 1, for(stage in 7..8)"}, "unknown stages"),
    ],
)
def test_typical_day_errors(
    tmp_path: Path, index: int, change: dict[str, object], match: str
) -> None:
    """Daily budgets that have no weekly equivalent are errors."""
    src = _typical(tmp_path)
    data = json.loads(src.read_text(encoding="utf-8"))
    data["system"]["user_constraint_array"][index].update(change)
    src.write_text(json.dumps(data), encoding="utf-8")
    with pytest.raises(ValueError, match=match):
        coarsen_case(src, tmp_path / "o")


def test_week_shape_errors(tmp_path: Path) -> None:
    """Unknown mode; the week must come first."""
    src = _case(tmp_path)
    with pytest.raises(ValueError, match="week mode"):
        coarsen_case(src, tmp_path / "o", week_mode="x")
    data = json.loads(src.read_text(encoding="utf-8"))
    data["simulation"]["phase_array"][0]["first_stage"] = 1
    src.write_text(json.dumps(data), encoding="utf-8")
    with pytest.raises(ValueError, match="first stages"):
        coarsen_case(src, tmp_path / "o")


def test_later_typical_day(tmp_path: Path) -> None:
    """Week 2 (24 hour-of-day blocks of 7 h) is joined on the same hours."""
    src = _case(tmp_path)
    data = json.loads(src.read_text(encoding="utf-8"))
    sim = data["simulation"]
    sim["block_hour_map"] = "BlockHourMap/block_hour_map"
    sim["block_array"] += [{"uid": 51 + k, "duration": 7.0} for k in range(24)]
    sim["stage_array"].append({"uid": 4, "first_block": 50, "count_block": 24})
    sim["phase_array"][1]["count_stage"] = 2
    data["system"].pop("flow_array")
    data["system"].pop("user_constraint_array")
    src.write_text(json.dumps(data), encoding="utf-8")
    hours = [(b, (b - 1) % 24 + 1) for b in range(1, 49)] + [(49, 1), (49, 2), (50, 1)]
    hours += [(51 + k, k + 1) for k in range(24)] * 7
    pd.DataFrame(hours, columns=["block", "hour"]).to_parquet(
        src.parent / "BlockHourMap" / "block_hour_map.parquet", index=False
    )
    rep = coarsen_case(src, tmp_path / "o")
    out = json.loads((tmp_path / "o" / "d_blocks.json").read_text(encoding="utf-8"))
    stages = out["simulation"]["stage_array"]
    assert [s["count_block"] for s in stages] == [12, 2, 12]
    assert [b["duration"] for b in out["simulation"]["block_array"]][-12:] == [14] * 12
    assert rep.total_blocks == (74, 26)


# --- workday_holiday -----------------------------------------------------

WEEK0 = date(2026, 11, 11)  # a Wednesday: Wed Thu Fri Sat Sun Mon Tue
WORKDAYS, HOLIDAYS = [0, 1, 2, 5, 6], [3, 4]


def _week_case(tmp_path: Path, *, dated_map: bool = True) -> Path:
    """Seven hourly days from Wednesday, then a later stage of two blocks."""
    d = tmp_path / "week"
    for sub in ("Generator", "BlockHourMap", "UserConstraint"):
        (d / sub).mkdir(parents=True)
    n = 168

    def wd(s: int) -> bool:
        return s in WORKDAYS

    val = [(100.0 if wd(h // 24) else 50.0) + h % 24 for h in range(n)] + [1.0, 2.0]
    pd.DataFrame(
        {
            "stage": np.array([h // 24 + 1 for h in range(n)] + [8, 8], np.int32),
            "block": np.arange(1, n + 3, dtype=np.int32),
            "uid": np.int32(7),
            "value": val,
        }
    ).to_parquet(d / "Generator" / "pmax.parquet", index=False)
    pd.DataFrame(
        {"stage": range(1, 9), "uid": 1, "value": [float(s) for s in range(1, 9)]}
    ).to_parquet(d / "Generator" / "emax.parquet", index=False)
    hours = pd.DataFrame(
        {"hour": [h % 24 + 1 for h in range(n)], "block": np.arange(1, n + 1)}
    )
    if dated_map:
        days = [WEEK0 + timedelta(days=h // 24) for h in range(n)]
        hours = hours.assign(
            year=[x.year for x in days],
            month=[x.month for x in days],
            day=[x.day for x in days],
        )
    hours.to_parquet(d / "BlockHourMap" / "block_hour_map.parquet", index=False)
    (d / "later.pampl").write_text(
        'constraint late:\n  generator("g").generation <= 4, for(block in {170});\n',
        encoding="utf-8",
    )
    gas = 'generator("g").generation'
    energy = {"constraint_type": "energy", "daily_sum": True}
    ucs = [
        {
            "uid": 10 + k,
            "name": f"Gas_MaxOpDay{k}_A",
            "expression": f"{gas} <= {10 * (k + 1)}, "
            f"for(block in {24 * k + 7}..{min(24 * k + 30, n)})",
            **energy,
        }
        for k in range(7)
    ]
    ucs += [
        {"uid": 1, "name": "day", "expression": f"{gas} >= 20", **energy},
        {"uid": 2, "name": "wk", "expression": f"{gas} <= 1, for(stage in 1..8)"},
    ]
    names = [f"uc_day_{WEEK0 + timedelta(days=s):%Y%m%d}" for s in range(7)]
    case = {
        "options": {},
        "simulation": {
            "block_hour_map": "BlockHourMap/block_hour_map",
            "block_array": [{"uid": k + 1, "duration": 1.0} for k in range(n)]
            + [{"uid": 169, "duration": 700.0}, {"uid": 170, "duration": 20.0}],
            "stage_array": [
                {
                    "uid": s + 1,
                    "name": names[s],
                    "first_block": 24 * s,
                    "count_block": 24,
                    "chronological": True,
                    "commitment_breaks": [0, 8, 18, 23],
                }
                for s in range(7)
            ]
            + [{"uid": 8, "first_block": n, "count_block": 2, "cycle_group": 3}],
            "phase_array": [
                {"uid": 1, "first_stage": 0, "count_stage": 7},
                {"uid": 2, "first_stage": 7, "count_stage": 1},
            ],
        },
        "system": {
            "name": "w",
            "battery_array": [
                {
                    "name": "b",
                    "cycle_close": ["none"] * 6 + ["equal"],
                    "emax": [float(s) for s in range(1, 9)],
                }
            ],
            "fuel_array": [{"name": "f", "max_offtake": [1.0] * 8}],
            "user_constraint_array": ucs,
        },
    }
    path = d / "w.json"
    path.write_text(json.dumps(case), encoding="utf-8")
    return path


@pytest.mark.parametrize("dated_map", [True, False])
def test_workday_holiday(tmp_path: Path, dated_map: bool) -> None:
    """The week as a working-day (12 blocks) and a holiday (9 blocks) day."""
    src = _week_case(tmp_path, dated_map=dated_map)
    out = tmp_path / "o"
    rep = coarsen_case(src, out, week_mode="workday_holiday")
    data = json.loads((out / "w_blocks.json").read_text(encoding="utf-8"))
    sim, system = data["simulation"], data["system"]
    st = sim["stage_array"]
    assert [s["count_block"] for s in st] == [12, 9, 2]
    assert [(p["first_stage"], p["count_stage"]) for p in sim["phase_array"]] == [
        (0, 2),
        (2, 1),
    ]
    wd, hd, later = st
    assert wd["name"] == "workday_uc_day_20261111"
    assert hd["name"] == "holiday_uc_day_20261114"
    assert wd["period_hours"] == hd["period_hours"] == 24.0
    assert "start_hour" not in wd and hd["start_hour"] == 23.0
    assert wd["cycle_group"] == hd["cycle_group"] == 4  # 3 is taken
    assert later["cycle_group"] == 3
    assert (wd["cycle_weight"], hd["cycle_weight"]) == (5.0, 2.0)
    assert not any("chronological" in s or "commitment_breaks" in s for s in st[:2])
    dur = [b["duration"] for b in sim["block_array"]]
    assert dur[:12] == [5.0 * c for c in (2, 1, 4, 1, 2, 3, 3, 2, 1, 3, 1, 1)]
    assert dur[12:21] == [2.0 * c for c in (3, 5, 1, 2, 6, 2, 1, 3, 1)]
    assert dur[21:] == [700.0, 20.0]
    assert rep.week_blocks == (168, 21) and rep.total_blocks == (170, 23)

    pmax = pd.read_parquet(out / "Generator" / "pmax.parquet")
    assert pmax["stage"].tolist() == [1] * 12 + [2] * 9 + [3, 3]
    v = pmax["value"].to_numpy()
    assert v[0] == pytest.approx(100.5) and v[12] == pytest.approx(58.0)
    week = sum((100.0 if h // 24 in WORKDAYS else 50.0) + h % 24 for h in range(168))
    assert float((np.array(dur[:21]) * v[:21]).sum()) == pytest.approx(week)
    assert v[21:].tolist() == [1.0, 2.0]

    # end-of-stage values: the week's last day closes the holiday stage
    emax = pd.read_parquet(out / "Generator" / "emax.parquet")
    assert emax["value"].tolist() == [7.0, 7.0, 8.0]
    bat = system["battery_array"][0]
    assert bat["emax"] == [7.0, 7.0, 8.0]
    assert bat["cycle_close"] == ["equal", "equal"]
    assert system["fuel_array"][0]["max_offtake"] == [5.0, 2.0, 1.0]

    uc = {u["name"]: u for u in system["user_constraint_array"]}
    lhs = 'sum{b in stage} dur[b] * (generator("g").generation)'
    assert uc["Gas_MaxOpWeek_A_workday"]["expression"] == f"{lhs} <= 190.0"
    assert uc["Gas_MaxOpWeek_A_holiday"]["expression"] == f"{lhs} <= 90.0"
    assert uc["Gas_MaxOpWeek_A_workday"]["active_stages"] == [1, 0, 0]
    assert uc["Gas_MaxOpWeek_A_holiday"]["active_stages"] == [0, 1, 0]
    assert uc["day_workday"]["expression"] == f"{lhs} >= 100.0"
    assert uc["day_holiday"]["expression"] == f"{lhs} >= 40.0"
    uids = [u["uid"] for u in system["user_constraint_array"]]
    assert len(set(uids)) == len(uids)
    assert uc["wk"]["expression"].endswith("for(stage in {1, 2, 3})")
    assert "for(block in {23})" in (out / "later.pampl").read_text(encoding="utf-8")
    assert sorted(rep.weekly_budgets) == sorted(
        [
            "Gas_MaxOpWeek_A_workday",
            "Gas_MaxOpWeek_A_holiday",
            "day_workday",
            "day_holiday",
        ]
    )


def test_workday_holiday_rhs_file_and_grids(tmp_path: Path) -> None:
    """Per-day limits from the rhs file; other grids; a weekday holiday."""
    src = _week_case(tmp_path)
    data = json.loads(src.read_text(encoding="utf-8"))
    ucs = data["system"]["user_constraint_array"]
    data["system"]["user_constraint_array"] = [
        u for u in ucs if not u["name"].startswith("Gas")
    ] + [
        {
            "uid": 30,
            "name": "sch",
            "expression": 'generator("g").generation <= 1',
            "rhs": "rhs",
            "constraint_type": "energy",
            "daily_sum": True,
        }
    ]
    src.write_text(json.dumps(data), encoding="utf-8")
    pd.DataFrame(
        {
            "stage": [h // 24 + 1 for h in range(168)],
            "block": range(1, 169),
            "uid": 30,
            "value": [float(h // 24 + 1) for h in range(168)],
        }
    ).to_parquet(src.parent / "UserConstraint" / "rhs.parquet", index=False)
    coarsen_case(
        src,
        tmp_path / "o",
        week_mode="workday_holiday",
        workday_grid="6h",
        holiday_grid="cne",
        holidays=(date(2026, 11, 12),),
    )
    out = json.loads((tmp_path / "o" / "w_blocks.json").read_text(encoding="utf-8"))
    st = out["simulation"]["stage_array"]
    assert [s["count_block"] for s in st] == [4, 4, 2]
    assert (st[0]["cycle_weight"], st[1]["cycle_weight"]) == (4.0, 3.0)
    assert "start_hour" not in st[1]
    uc = {u["name"]: u for u in out["system"]["user_constraint_array"]}
    # working days Wed, Fri, Mon, Tue = 1 + 3 + 6 + 7; holidays 2 + 4 + 5
    assert uc["sch_workday"]["expression"].endswith("<= 17.0")
    assert uc["sch_holiday"]["expression"].endswith("<= 11.0")
    assert "rhs" not in uc["sch_workday"]


def test_workday_holiday_errors(tmp_path: Path) -> None:
    """No dates; a gas row without a block range; a wrapping --week-blocks."""
    src = _week_case(tmp_path, dated_map=False)
    data = json.loads(src.read_text(encoding="utf-8"))
    for s in data["simulation"]["stage_array"]:
        s.pop("name", None)
    src.write_text(json.dumps(data), encoding="utf-8")
    with pytest.raises(ValueError, match="dates of the week"):
        coarsen_case(src, tmp_path / "o", week_mode="workday_holiday")

    src = _week_case(tmp_path / "b")
    data = json.loads(src.read_text(encoding="utf-8"))
    data["system"]["user_constraint_array"][0]["expression"] = (
        'generator("g").generation <= 5, for(stage in 1..2)'
    )
    src.write_text(json.dumps(data), encoding="utf-8")
    with pytest.raises(ValueError, match="needs a for"):
        coarsen_case(src, tmp_path / "o", week_mode="workday_holiday")
    data["system"]["user_constraint_array"][0]["expression"] = (
        'generator("g").generation <= 5, for(block in {169})'
    )
    src.write_text(json.dumps(data), encoding="utf-8")
    with pytest.raises(ValueError, match="outside the week"):
        coarsen_case(src, tmp_path / "o", week_mode="workday_holiday")
    with pytest.raises(ValueError, match="must start at 0"):
        parse_breaks("sscc_cne")


def test_workday_holiday_cli(tmp_path: Path) -> None:
    """``coarsen --week-mode workday_holiday --holiday-grid ...``."""
    src = _week_case(tmp_path)
    out = tmp_path / "o"
    args = ["coarsen", str(src.parent), "-o", str(out), "--week-mode"]
    args += ["workday_holiday", "--workday-grid", "cne5", "--holiday-grid", "cne"]
    assert main(args) == 0
    data = json.loads((out / "w_blocks.json").read_text(encoding="utf-8"))
    assert [s["count_block"] for s in data["simulation"]["stage_array"]] == [6, 4, 2]


def test_workday_holiday_dates_fallback(tmp_path: Path) -> None:
    """A block-hour map without the week rows: the stage names give the dates."""
    src = _week_case(tmp_path)
    bhm = src.parent / "BlockHourMap" / "block_hour_map.parquet"
    df = pd.read_parquet(bhm)
    df[df["block"] > 24].to_parquet(bhm, index=False)
    coarsen_case(src, tmp_path / "o", week_mode="workday_holiday")
    out = json.loads((tmp_path / "o" / "w_blocks.json").read_text(encoding="utf-8"))
    assert [s["count_block"] for s in out["simulation"]["stage_array"]] == [12, 9, 2]


def test_stage_frame_without_end_map() -> None:
    """Without an end-of-stage map the last joined stage is taken."""
    sim = {
        "block_array": [{"uid": k + 1, "duration": 1.0} for k in range(48)],
        "stage_array": [
            {"uid": s + 1, "first_block": 24 * s, "count_block": 24} for s in range(2)
        ],
        "phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 2}],
    }
    bm = make_block_map(sim, [0, 12])
    df = pd.DataFrame({"stage": [1, 2], "uid": [1, 1], "value": [3.0, 4.0]})
    assert coarsen_stage_frame(df, bm, "emax")["value"].tolist() == [4.0]


def _with_demand(src: Path, rest_days: list[int]) -> None:
    """Total demand 1000 MW on working days, 800 MW on *rest_days*."""
    data = json.loads(src.read_text(encoding="utf-8"))
    data["system"]["demand_array"] = [{"uid": 1, "name": "d", "lmax": "lmax"}]
    src.write_text(json.dumps(data), encoding="utf-8")
    (src.parent / "Demand").mkdir()
    val = [(800.0 if h // 24 in rest_days else 1000.0) + h % 24 for h in range(168)]
    pd.DataFrame(
        {
            "stage": [h // 24 + 1 for h in range(168)] + [8, 8],
            "block": range(1, 171),
            "uid": 1,
            "value": val + [900.0, 900.0],
        }
    ).to_parquet(src.parent / "Demand" / "lmax.parquet", index=False)


def test_workday_holiday_demand_types(tmp_path: Path) -> None:
    """Days typed by the hourly demand; periodic_storage written."""
    src = _week_case(tmp_path)
    _with_demand(src, [1, 3, 4])  # Thursday like the weekend
    rep = coarsen_case(src, tmp_path / "o", week_mode="workday_holiday")
    assert rep.day_types["method"] == "demand"
    assert [r["date"] for r in rep.day_types["disagreements"]] == ["2026-11-12"]
    out = json.loads((tmp_path / "o" / "w_blocks.json").read_text(encoding="utf-8"))
    st = out["simulation"]["stage_array"]
    assert (st[0]["cycle_weight"], st[1]["cycle_weight"]) == (4.0, 3.0)
    assert out["options"]["model_options"]["periodic_storage"] is True
    assert "periodic_storage = true" in rep.periodic_storage
    # calendar day types, the user's periodic_storage kept
    data = json.loads(src.read_text(encoding="utf-8"))
    data["options"] = {"model_options": {"periodic_storage": False}}
    src.write_text(json.dumps(data), encoding="utf-8")
    rep = coarsen_case(
        src, tmp_path / "c", week_mode="workday_holiday", day_types="calendar"
    )
    assert rep.day_types["method"] == "calendar"
    out = json.loads((tmp_path / "c" / "w_blocks.json").read_text(encoding="utf-8"))
    assert out["options"]["model_options"]["periodic_storage"] is False
    assert "kept" in rep.periodic_storage
    # typical_day mode: no periodic stage, no option
    rep = coarsen_case(src, tmp_path / "t")
    assert rep.periodic_storage == "" and not rep.day_types


def test_workday_holiday_holiday_flags_cli(tmp_path: Path) -> None:
    """--day-types calendar --no-holidays --holiday: Mon 16 a holiday."""
    src = _week_case(tmp_path)
    out = tmp_path / "o"
    args = ["coarsen", str(src.parent), "-o", str(out), "--week-mode"]
    args += ["workday_holiday", "--day-types", "calendar", "--no-holidays"]
    args += ["--holiday", "2026-11-16"]
    assert main(args) == 0
    data = json.loads((out / "w_blocks.json").read_text(encoding="utf-8"))
    st = data["simulation"]["stage_array"]
    assert (st[0]["cycle_weight"], st[1]["cycle_weight"]) == (4.0, 3.0)


def test_operation_table_lists_follow_the_joined_stages() -> None:
    bm = coarsen.BlockMap(joined=[[0, 1, 2], [3]], last_of=[2, 3])
    tables = [
        {"name": "a", "per_stage": {"cierra_mes": [0, 1, 0, 0], "w": [1, 2, 3, 4]}},
        {"name": "b"},
    ]
    coarsen._coarsen_tables(tables, bm)  # pylint: disable=protected-access
    assert tables[0]["per_stage"] == {"cierra_mes": [1, 0], "w": [3, 4]}
