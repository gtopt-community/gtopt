# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Weekly first month, elastic week and the PCP -> PLP inflow junction."""

from __future__ import annotations

from datetime import date, datetime, timedelta
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

from gtopt_daily.builder import _known_stages
from gtopt_daily.calendar import MODE_MONTHS, LayoutOptions, build_layout
from gtopt_daily.inflow_condition import (
    ConditionOptions,
    condition_inflows,
    daily_persistence,
    make_rules,
)
from gtopt_daily.main import build_parser

ORIGIN = datetime(2026, 5, 1)
N_HOURS = 24 * 500


def _spans(day: date, **kw) -> list[tuple[str, int]]:
    opt = LayoutOptions(mode=MODE_MONTHS, **kw)
    lay = build_layout(day, ORIGIN, [h % 5 for h in range(N_HOURS)], opt)
    out = [(s.kind, (s.end - s.start).days) for s in lay.stages]
    ends = [s.end for s in lay.stages]
    assert all(a.end == b.start for a, b in zip(lay.stages, lay.stages[1:]))
    # no stage crosses a month: the irrigation agreements change on the 1st
    assert all(
        (s.end - timedelta(days=1)).month == s.start.month
        for s in lay.stages
        if s.phase > 0
    )
    assert ends[-1].day == 1
    return out


# ── weeks and the elastic week ────────────────────────────────────────────


def test_first_month_in_weeks_then_an_elastic_one() -> None:
    got = _spans(date(2026, 5, 25))
    assert got[:5] == [
        ("uc_week", 7),
        ("week", 7),
        ("week", 7),
        ("week", 7),
        ("bridge", 9),
    ]
    assert got[5] == ("month", 31)  # July


@pytest.mark.parametrize("offset", range(62))
def test_every_start_day_reaches_a_month_boundary(offset: int) -> None:
    day = date(2026, 5, 1) + timedelta(days=offset)
    got = _spans(day)
    pcp_end = day + timedelta(days=7)
    first_month = next(i for i, (k, _) in enumerate(got) if k == "month")
    assert (pcp_end + timedelta(days=sum(d for _, d in got[1:first_month]))).day == 1
    assert max(d for _, d in got[1:first_month]) <= 10


def test_a_week_that_crosses_a_month_is_two_stages_of_one_phase() -> None:
    lay = build_layout(
        date(2026, 6, 10),
        ORIGIN,
        [h % 5 for h in range(N_HOURS)],
        LayoutOptions(mode=MODE_MONTHS),
    )
    phase = [s for s in lay.stages if s.phase == 2]  # 24 June - 1 July
    assert [(s.start.month, s.start.day, s.hours) for s in phase] == [(6, 24, 168)]
    lay = build_layout(
        date(2026, 6, 12),
        ORIGIN,
        [h % 5 for h in range(N_HOURS)],
        LayoutOptions(mode=MODE_MONTHS),
    )
    phase = [s for s in lay.stages if s.phase == 2]  # 26 June - 3 July
    assert [(s.start.month, s.start.day, s.hours) for s in phase] == [
        (6, 26, 120),
        (7, 1, 48),
    ]
    assert _known_stages(lay, 1) == [2]
    assert _known_stages(lay, 2) == [2, 3, 4]


def test_old_layout_one_week_and_a_long_bridge() -> None:
    got = _spans(date(2026, 5, 25), month_weeks=2, elastic_days=None)
    assert got[1:4] == [("week", 7), ("bridge", 23), ("month", 31)]


def test_first_month_as_one_phase() -> None:
    opt = LayoutOptions(mode=MODE_MONTHS, first_month_phase="one", weekly_months=1)
    lay = build_layout(date(2026, 5, 25), ORIGIN, [h % 5 for h in range(N_HOURS)], opt)
    assert [n for _, n in lay.phases[:4]] == [1, 4, 4, 1]
    june = lay.stages[1:5]
    assert [s.phase for s in june] == [1] * 4
    assert (june[0].start.day, june[-1].end) == (1, datetime(2026, 7, 1))
    # only the first of the four stages is known: the phase keeps its apertures
    assert _known_stages(lay, 1) == [2]
    assert not _known_stages(lay, 0)


def test_a_phase_with_an_unknown_stage_keeps_its_apertures(tmp_path: Path) -> None:
    sim, df = _case(tmp_path)
    two = sim["phase_array"]
    two[1]["count_stage"] = 2
    del two[2]
    _run(tmp_path, sim, df)
    assert len(two[1]["apertures"]) == 4


def test_weeks_inside_the_phase_of_a_month() -> None:
    opt = LayoutOptions(mode=MODE_MONTHS, weekly_months=2)
    lay = build_layout(date(2026, 5, 25), ORIGIN, [h % 5 for h in range(N_HOURS)], opt)
    plain = LayoutOptions(mode=MODE_MONTHS)
    ref = build_layout(
        date(2026, 5, 25), ORIGIN, [h % 5 for h in range(N_HOURS)], plain
    )
    assert len(lay.phases) == len(ref.phases)
    assert [n for _, n in lay.phases[:8]] == [1, 1, 1, 1, 1, 4, 4, 1]
    first, count = lay.phases[5]
    july = lay.stages[first : first + count]
    assert [s.start.day for s in july] == [1, 8, 16, 24]
    assert (july[0].start.month, july[-1].end) == (7, datetime(2026, 8, 1))
    assert all(len(s.blocks) == 12 for s in july)
    assert sum(s.hours for s in july) == 31 * 24


@pytest.mark.parametrize(
    "kw",
    [
        {"weekly_months": -1},
        {"first_month_phase": "x"},
        {"first_month_phase": "one", "month_days": "workday_holiday"},
        {"weekly_months": 1, "month_days": "workday_holiday", "phase0_stages": "day"},
        {"month_weeks": 1},
        {"elastic_days": (4, 9)},
        {"elastic_days": (0, 10)},
    ],
)
def test_bad_week_options(kw: dict) -> None:
    with pytest.raises(ValueError):
        LayoutOptions(mode=MODE_MONTHS, **kw).validate()


def test_cli(capsys: pytest.CaptureFixture[str]) -> None:
    base = ["build", "--date", "2026-05-25", "--plp-case", "p", "-o", "o"]
    a = build_parser().parse_args(base)
    assert (a.month_weeks, a.elastic_days) == (4, (4, 10))
    assert (a.known_inflow_weeks, a.inflow_condition) == (1, "ar1")
    a = build_parser().parse_args([*base, "--elastic-days", "none"])
    assert a.elastic_days is None
    with pytest.raises(SystemExit):
        build_parser().parse_args([*base, "--elastic-days", "x"])
    assert "MIN,MAX" in capsys.readouterr().err


# ── persistence and rules ─────────────────────────────────────────────────


def test_persistence_of_a_simulated_ar1() -> None:
    rng = np.random.default_rng(7)
    rho, n = 0.8, 4000
    z = [rng.standard_normal(n)]
    for _ in range(8):
        z.append(rho * z[-1] + np.sqrt(1 - rho**2) * rng.standard_normal(n))
    q = np.exp(3.0 + 0.4 * np.array(z))
    assert daily_persistence(q, [7.0] * 9) ** 7 == pytest.approx(rho, abs=0.03)
    # dry (all zero) and constant rows carry no information
    assert daily_persistence(np.zeros((3, 5)), [7.0] * 3) == 0.0
    assert daily_persistence(np.ones((3, 5)), [7.0] * 3) == 0.0
    # an anti-persistent river is not conditioned
    assert daily_persistence(np.exp([[1.0, -1.0], [-1.0, 1.0]]), [7.0, 7.0]) == 0.0


def test_rules_clamp_the_level_and_fade() -> None:
    q = np.array([10.0, 20.0, 40.0, 80.0])
    stages = {3: q, 4: q, 5: q}
    rules = make_rules(1.0, stages, {3: 3.5, 4: 10.5, 5: 400.0}, 0.95)
    x = np.log(q)
    assert rules[3].z0 == pytest.approx((x[0] - x.mean()) / x.std())  # driest year
    assert rules[3].weight > rules[4].weight
    assert 5 not in rules
    assert not make_rules(1.0, {3: np.zeros(4), 4: np.ones(4)}, {3: 1, 4: 2}, 0.9)


# ── the files ─────────────────────────────────────────────────────────────


def _case(tmp_path: Path) -> tuple[dict, pd.DataFrame]:
    """PCP week, 3 weeks and a month; 4 hydrologies; 2 blocks per stage."""
    n, days = 5, [7.0, 7.0, 7.0, 7.0, 30.0]
    sim = {
        "block_array": [
            {"uid": 2 * s + b + 1, "duration": days[s] * (8 if b == 0 else 16)}
            for s in range(n)
            for b in range(2)
        ],
        "stage_array": [
            {"uid": s + 1, "first_block": 2 * s, "count_block": 2} for s in range(n)
        ],
        "phase_array": [
            {
                "uid": s + 1,
                "first_stage": s,
                "count_stage": 1,
                "apertures": [] if s == 0 else [53, 51, 52, 54],
                "aperture_probabilities": [0.25] * 4,
            }
            for s in range(n)
        ],
    }
    hist = {51: 20.0, 52: 40.0, 53: 80.0, 54: 160.0}
    rows = [
        (h, s + 1, 2 * s + b + 1, u, (12.0 if s == 0 else q * (1 + s)) * (1 + b))
        for u in (7, 8)
        for h, q in hist.items()
        for s in range(n)
        for b in range(2)
    ]
    df = pd.DataFrame(rows, columns=["scenario", "stage", "block", "uid", "value"])
    (tmp_path / "Flow").mkdir()
    df.to_parquet(tmp_path / "Flow" / "discharge.parquet", index=False)
    ap = tmp_path / "apertures" / "Flow"
    ap.mkdir(parents=True)
    a = df[df["uid"] == 7].drop(columns="uid")
    a = a.assign(uid=a["scenario"] + 100)[["stage", "block", "uid", "value"]]
    a.to_parquet(ap / "RIVER.parquet", index=False)
    return sim, df


def _run(tmp_path: Path, sim: dict, df: pd.DataFrame, **kw) -> dict:
    hours = {
        (s["uid"], b["uid"]): b["duration"]
        for s in sim["stage_array"]
        for b in sim["block_array"][s["first_block"] : s["first_block"] + 2]
    }
    options = ConditionOptions(**kw)
    return condition_inflows(
        tmp_path,
        sim,
        {7: "RIVER"},
        df,
        hours,
        {s: 7.0 for s in range(1, 6)},
        2,
        options,
        [s + 2 for s in range(options.known_weeks)],
    ).to_json()


def test_known_week_then_hydrologies_that_open_up(tmp_path: Path) -> None:
    sim, df = _case(tmp_path)
    rep = _run(tmp_path, sim, df)
    assert rep["known_stages"] == [2]
    q = pd.read_parquet(tmp_path / "Flow" / "discharge.parquet")
    river = q[q["uid"] == 7]
    level = 12.0 * (8 * 1 + 16 * 2) / 24
    assert river[river["stage"] == 2]["value"].to_numpy() == pytest.approx(level)
    # the hydrologies keep their order and shape and move towards the dry level
    old = df[(df["uid"] == 7) & (df["block"] % 2 == 1)].set_index(["stage", "scenario"])
    new = river[river["block"] % 2 == 1].set_index(["stage", "scenario"])
    for s in (3, 4, 5):
        v = new.loc[s]["value"]
        assert v.is_monotonic_increasing
        assert (v <= old.loc[s]["value"] * (1 + 1e-9)).all()
    spread = [np.log(new.loc[s]["value"]).std() for s in (3, 4, 5)]
    assert spread[0] < spread[1] < spread[2]
    two = river.pivot_table(
        index="scenario", columns=["stage", "block"], values="value"
    )
    assert (two[(3, 6)] / two[(3, 5)]).to_numpy() == pytest.approx(2.0)
    # the PCP week and the other flow stay
    pd.testing.assert_frame_equal(
        q[(q["uid"] == 8) | (q["stage"] == 1)].reset_index(drop=True),
        df[(df["uid"] == 8) | (df["stage"] == 1)].reset_index(drop=True),
        check_dtype=False,
    )
    # the apertures see the same water as the scenarios
    a = pd.read_parquet(tmp_path / "apertures" / "Flow" / "RIVER.parquet")
    both = a.assign(scenario=a["uid"] - 100).merge(
        river, on=["scenario", "stage", "block"], suffixes=("_a", "")
    )
    assert both["value_a"].to_numpy() == pytest.approx(both["value"].to_numpy())
    assert sim["phase_array"][1]["apertures"] == [53]
    assert "aperture_probabilities" not in sim["phase_array"][1]
    assert len(sim["phase_array"][2]["apertures"]) == 4
    row = rep["flows"][0]
    assert row["weekly_persistence"] == pytest.approx(0.99)
    assert set(row["weights"]) == {"3", "4", "5"}


def test_none_keeps_plp_and_known_weeks_alone(tmp_path: Path) -> None:
    sim, df = _case(tmp_path)
    rep = _run(tmp_path, sim, df, known_weeks=0, mode="none")
    assert rep == {"known_stages": [], "flows": []}
    rep = _run(tmp_path, sim, df, known_weeks=2, mode="none")
    q = pd.read_parquet(tmp_path / "Flow" / "discharge.parquet")
    river = q[q["uid"] == 7]
    assert river[river["stage"].isin([2, 3])]["value"].nunique() == 1
    assert river[river["stage"] == 4]["value"].nunique() > 4
    assert "weights" not in rep["flows"][0]


@pytest.mark.parametrize("kw", [{"known_weeks": -1}, {"mode": "x"}])
def test_bad_condition_options(kw: dict) -> None:
    with pytest.raises(ValueError):
        ConditionOptions(**kw).validate()
