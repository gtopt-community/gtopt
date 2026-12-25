# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--layout months``: phases, one clock grid, hourly shapes, PLP energy."""

from __future__ import annotations

import json
import subprocess
from collections.abc import Sequence
from datetime import date, datetime, timedelta
from pathlib import Path
from typing import Any

import numpy as np
import openpyxl
import pandas as pd
import pyarrow.parquet as pq
import pytest

from gtopt_daily import month_shapes as ms
from gtopt_daily import pet_cuts as pc
from gtopt_daily.base import load_base
from gtopt_daily.builder import BuildOptions, build_case
from gtopt_daily.calendar import MODE_MONTHS, Layout, LayoutOptions, build_layout
from gtopt_daily.coarsen import coarsen_case
from gtopt_daily.main import main
from gtopt_daily.tests.synth import write_base, write_pcp
from gtopt_shared.gtopt_binary import find_gtopt_binary

ORIGIN = datetime(2026, 1, 1)
#: PLP bands of the CEN runs (hours ending 1-3, 4-6, 7-11, 12-20, 21-24)
BANDS = [0] * 3 + [1] * 3 + [2] * 5 + [3] * 9 + [4] * 4
DAY = date(2026, 1, 20)

#: One filler week and one bridge of any length (the layout before the
#: weekly first month and the elastic week).
OLD_WEEKS: dict = {"month_weeks": 2, "elastic_days": None, "split_weeks": False}
OLD_ARGS = ["--month-weeks", "2", "--elastic-days", "none", "--no-split-weeks"]


def _layout(day: date, **kw: Any) -> Layout:
    position = [BANDS[h % 24] for h in range(24 * 181)]
    opt = LayoutOptions(
        mode=MODE_MONTHS, **OLD_WEEKS, **{"month_blocks": "sscc_cne", **kw}
    )
    return build_layout(day, ORIGIN, position, opt)


def _spans(lay: Layout) -> list[tuple[str, int, int, int]]:
    return [
        (st.kind, st.phase, (st.end - st.start).days, len(st.blocks))
        for st in lay.stages
    ]


def _starts(lay: Layout) -> list[list[int]]:
    """Clock hour where every block of the stages after the week starts."""
    return [[b[0] % 24 for b in st.blocks] for st in lay.stages if st.phase > 0]


# ── calendar ─────────────────────────────────────────────────────────────


def test_phases_week_filler_bridge_months() -> None:
    lay = _layout(date(2026, 1, 5), month_grid="2h")
    assert _spans(lay) == [
        ("uc_week", 0, 7, 168),
        ("week", 1, 7, 12),
        ("bridge", 2, 13, 12),
        ("month", 3, 28, 12),
        ("month", 4, 31, 12),
        ("month", 5, 30, 12),
        ("month", 6, 31, 12),
        ("month", 7, 30, 12),
    ]
    assert lay.phases == [(k, 1) for k in range(8)]
    hours = sorted(h for st in lay.stages for b in st.blocks for h in b)
    assert hours == list(range(4 * 24, 24 * 181))
    assert [len(b) for b in lay.stages[2].blocks] == [26] * 12


@pytest.mark.parametrize(
    ("day", "bridge"),
    [
        (date(2026, 1, 18), 0),  # the filler ends exactly at the month end
        (date(2026, 1, 17), 1),
        (date(2026, 1, 15), 3),
        (date(2026, 1, 20), 26),  # the filler crosses into February
        (date(2026, 1, 28), 18),  # the PCP week crosses it
    ],
)
def test_bridge_length(day: date, bridge: int) -> None:
    lay = _layout(day)
    kinds = [st.kind for st in lay.stages]
    got = [(st.end - st.start).days for st in lay.stages if st.kind == "bridge"]
    assert got == ([bridge] if bridge else [])
    first = kinds.index("month")
    assert first == (3 if bridge else 2)
    assert all(st.start.day == 1 for st in lay.stages[first:])
    assert [st.phase for st in lay.stages] == list(range(len(lay.stages)))


SSCC12 = [0, 2, 3, 7, 8, 10, 13, 16, 18, 19, 22, 23]
SSCC9 = [23, 2, 7, 8, 10, 16, 18, 19, 22]


@pytest.mark.parametrize(
    ("kw", "main", "tail", "n_main"),
    [
        # filler, bridge, Mar, Apr on 12 blocks; May, Jun on the original 9
        ({"month_tail_after": 4}, SSCC12, SSCC9, 4),
        ({}, SSCC12, SSCC9, 6),  # default: month 23 of the base, not reached
        (
            {"month_grid": "2h", "month_tail_grid": "0,8,18", "month_tail_after": 3},
            list(range(0, 24, 2)),
            [0, 8, 18],
            3,
        ),
        (
            {"month_grid": "cne", "month_tail_grid": None, "month_tail_after": 0},
            [0, 8, 18, 23],
            [],
            6,
        ),
    ],
)
def test_one_grid_up_to_the_switch_the_tail_after(
    kw: dict[str, Any], main: list[int], tail: list[int], n_main: int
) -> None:
    lay = _layout(DAY, **kw)
    n = len(lay.stages) - 1
    assert _starts(lay) == [main] * n_main + [tail] * (n - n_main)
    for st in lay.stages[1:]:
        assert st.breaks is not None
        cells = np.diff([*st.breaks, st.breaks[0]]) % 24
        days = (st.end - st.start).days
        assert [len(b) for b in st.blocks] == [days * c for c in cells]


def test_no_months_before_the_tail_is_the_tail_everywhere() -> None:
    # weeks and bridge stay on the main grid from one month on
    assert _starts(_layout(DAY, month_tail_after=1))[:3] == [SSCC12, SSCC12, SSCC9]
    lay = _layout(DAY, month_tail_after=0)
    assert _starts(lay) == [SSCC9] * (len(lay.stages) - 1)


def test_wrapping_tail_stage_holds_the_days_of_its_month() -> None:
    st = _layout(DAY, month_tail_after=4).stages[-1]
    assert (st.start_hour, st.period_hours) == (23.0, None)
    first = st.blocks[0]
    base = int((st.start - ORIGIN).total_seconds() // 3600)
    # block 23-02: hours 23, 0, 1 of each day of June, none of May or July
    assert first[:3] == (base + 23, base, base + 1)
    assert sorted(h for b in st.blocks for h in b) == list(range(base, base + 720))


def test_bad_options_and_short_horizon() -> None:
    for kw in (
        {"month_blocks": "x"},
        {"month_grid": "0,30"},
        {"month_tail_after": -1},
    ):
        with pytest.raises(ValueError, match="month|day blocks"):
            LayoutOptions(mode=MODE_MONTHS, **OLD_WEEKS, **kw).validate()  # type: ignore[arg-type]
    with pytest.raises(ValueError, match="no room for the weeks"):
        _layout(DAY, horizon_months=1)


# ── shapes ───────────────────────────────────────────────────────────────


def test_solar_shape_follows_the_sun_on_the_local_clock() -> None:
    june, january = (
        ms.solar_shape([date(y, m, d) for d in range(1, 31)])
        for y, m in ((2026, 6), (2027, 1))
    )
    for shape in (june, january):
        assert shape.sum() == pytest.approx(1.0)
        assert (shape[[0, 1, 2, 3, 4, 5, 22, 23]] == 0).all()
    # winter day 07-18 h, summer day (DST) 06-21 h, solar noon 12 / 13-14 h
    assert june[6] == 0 and june[18] == 0 and june[8] > 0.03
    assert january[6] > 0 and january[19] > 0.02 and january[20] > 0
    centre = [float((s * (np.arange(24) + 0.5)).sum()) for s in (june, january)]
    assert centre[0] == pytest.approx(12.7, abs=0.2)
    assert centre[1] == pytest.approx(13.8, abs=0.2)


def test_dst_change_day_has_a_shape() -> None:
    # 2026-04-05: 25 local hours; 2026-09-06: 23
    for d in (date(2026, 4, 5), date(2026, 9, 6)):
        assert sum(ms.solar_day_shape(d)) == pytest.approx(1.0)


def test_fill_to_energy_clips_and_redistributes() -> None:
    shape = np.zeros(24)
    shape[8:18] = [1, 2, 3, 4, 5, 5, 4, 3, 2, 1]
    prof, clipped = ms.fill_to_energy(shape, 60.0, 8.0)
    assert prof.sum() == pytest.approx(60.0, rel=1e-12)
    assert prof.max() == pytest.approx(8.0) and clipped > 0
    assert (prof[shape == 0] == 0).all()
    prof, clipped = ms.fill_to_energy(shape, 60.0, None)
    assert clipped == 0 and prof.max() == pytest.approx(10.0)
    # more energy than the capacity holds in daylight: capped, sum short
    prof, _ = ms.fill_to_energy(shape, 100.0, 8.0)
    assert prof.sum() == pytest.approx(80.0) and prof.max() <= 8.0


@pytest.mark.parametrize(
    "level",
    [
        [9.3, 13.1, 11.2, 24.1, 3.9],
        [1.2, 1.8, 0.7, 67.6, 5.4],  # a day-wind site: the bounds bind
        [0.0, 0.0, 0.0, 100.0, 0.0],
        [5.0, 5.0, 5.0, 5.0, 5.0],
        [0.0, 0.0, 0.0, 0.0, 0.0],
        [100.0, 100.0, 2.0, 1.0, 100.0],
        [50.0, 99.0, 1.0, 0.0, 100.0],  # pinned hours cannot meet the means
    ],
)
def test_smooth_bands_keeps_band_means_and_bounds(level: list[float]) -> None:
    steps = np.array(level)[BANDS]
    prof = ms.smooth_bands(steps, BANDS, 100.0)
    assert prof.min() >= 0.0 and prof.max() <= 100.0 * (1 + 1e-9)
    for k, v in enumerate(level):
        assert prof[np.array(BANDS) == k].mean() == pytest.approx(v, abs=1e-9)
    if level[0] == 9.3:
        # no step left at the band edges
        jump = np.abs(np.diff(prof)).max()
        assert jump < 0.5 * np.abs(np.diff(steps)).max()


def test_shape_in_bands_restores_the_peak_and_the_band_energy() -> None:
    steps = np.array([60.0, 55.0, 80.0, 100.0, 95.0])[BANDS]
    shape = 80 + 20 * np.sin((np.arange(24) - 9) / 24 * 2 * np.pi)
    shape[19] = 130.0
    prof, diff = ms.shape_in_bands(steps, BANDS, shape)
    assert diff > 0
    assert prof[19] > 1.2 * steps[19]
    for k in range(5):
        sel = np.array(BANDS) == k
        assert prof[sel].mean() == pytest.approx(steps[sel].mean(), rel=1e-12)


# ── workbook ─────────────────────────────────────────────────────────────


def _hourly(kind: int) -> np.ndarray:
    base = 60 + 40 * np.exp(-(((np.arange(24) - 19) / 3.0) ** 2))
    return base * (1.0 - 0.1 * kind)


def write_workbook(path: Path, nodes: Sequence[str] = ("b1",)) -> None:
    """A PLP workbook with one week row per 2026 half and flat months."""
    wb = openpyxl.Workbook()
    cons = wb.active
    assert cons is not None
    cons.title = "Consumo"
    for _ in range(4):
        cons.append(["x"])
    cons.append(
        [None, "Ene", 1, datetime(2026, 1, 1), datetime(2026, 1, 31), 31]
        + [30.0, 10.0, 0.0, None, datetime(2026, 1, 1)]
    )
    cons.append(
        [None, "Feb", 1, datetime(2026, 2, 1), datetime(2026, 4, 30), 89]
        + [90.0, 30.0, 0.0, None, None]
    )
    for cat in ("R", "L", "LD"):
        ws = wb.create_sheet(f"Demanda-{cat}")
        top: list[Any] = [None, None]
        head: list[Any] = ["C", "HORA"]
        for m in ms._MONTHS_ES:  # pylint: disable=protected-access
            top += [m, None, None, None]
            head += ["DO", "LU", "SA", "TR"]
        for row in ([None], [None], [None], [None], top, head):
            ws.append(row if any(row) else ["x"])
        for node in nodes:
            for h in range(24):
                vals = [float(_hourly(k)[h]) for k in range(4)] * 12
                ws.append([node if h == 0 else None, h + 1, *vals])
    wb.save(path)


def test_workbook_typical_day(tmp_path: Path) -> None:
    path = tmp_path / "IPLP20260101_mensual.xlsx"
    write_workbook(path)
    assert ms.find_demand_workbook(tmp_path) == path
    assert ms.find_demand_workbook(None) is None
    wb = ms.read_demand_workbook(path)
    assert wb.holidays == {date(2026, 1, 1)}
    assert [wb.day_type(date(2026, 1, d)) for d in (1, 4, 5, 10, 6)] == [0, 0, 1, 2, 3]
    month = wb.typical_day([date(2026, 1, d) for d in range(1, 32)])
    # the week row's GWh over its days, hour by hour
    assert month["b1"].sum() * 31 == pytest.approx(40_000.0)
    assert int(np.argmax(month["b1"])) == 19
    assert not wb.typical_day([date(2030, 1, 1)])
    (tmp_path / "IPLP2.xlsx").write_bytes(path.read_bytes())
    assert ms.find_demand_workbook(tmp_path) is None  # ambiguous: not used
    bad = tmp_path / "bad.xlsx"
    openpyxl.Workbook().save(bad)
    with pytest.raises(ValueError, match="not a PLP demand workbook"):
        ms.read_demand_workbook(bad)


# ── the built case ───────────────────────────────────────────────────────


def _base(directory: Path) -> Path:
    """The synthetic base plus a solar and a wind unit and stage costs."""
    path = write_base(directory)
    case = json.loads(path.read_text())
    case["system"]["generator_array"] += [
        {
            "uid": uid,
            "name": name,
            "bus": 1,
            "gcost": 0.0,
            "capacity": cap,
            "pmax": "pmax",
            "type": kind,
        }
        for uid, name, cap, kind in (
            (4, "SUN_FV", 55.0, "solar"),
            (5, "WIND_EO", 40.0, "wind"),
        )
    ]
    case["system"]["generator_array"][0]["gcost"] = "gcost"
    path.write_text(json.dumps(case))
    pmax = directory / "Generator" / "pmax.parquet"
    df = pq.read_table(pmax).to_pandas()
    level = {4: [2.0, 40.0, 4.0], 5: [5.0, 25.0, 12.0]}
    for uid, lev in level.items():
        new = df[df["uid"] == 1].copy()
        new["uid"] = uid
        new["value"] = [lev[(b - 1) % 3] for b in new["block"]]
        df = pd.concat([df, new])
    df.to_parquet(pmax, index=False)
    pd.DataFrame(
        {"stage": [1, 2, 3, 4], "uid": [1] * 4, "value": [50.0, 64.0, 60.0, 60.0]}
    ).to_parquet(directory / "Generator" / "gcost.parquet", index=False)
    return path


@pytest.fixture(name="dirs")
def _dirs(tmp_path: Path) -> tuple[Path, Path]:
    _base(tmp_path / "base")
    write_pcp(tmp_path / "pcp", DAY)
    return tmp_path / "base", tmp_path / "pcp"


def _opts(**kw: Any) -> BuildOptions:
    lay = {"month_blocks": "sscc_cne", "month_grid": "2h", "month_tail_grid": None}
    lay |= kw.pop("layout", {})
    layout = LayoutOptions(mode=MODE_MONTHS, **OLD_WEEKS, **lay)
    return BuildOptions(layout=layout, force=True, **kw)


def _sim(out: Path) -> dict[str, Any]:
    name = json.loads((out / "daily_build_report.json").read_text())["case_json"]
    sim: dict[str, Any] = json.loads((out / name).read_text())["simulation"]
    return sim


def _energy(out: Path, rel: str, uid: int) -> dict[int, float]:
    """MWh of every stage of one unit."""
    dur = {b["uid"]: b["duration"] for b in _sim(out)["block_array"]}
    df = pq.read_table(out / rel).to_pandas()
    df = df[df["uid"] == uid]
    return (df["value"] * df["block"].map(dur)).groupby(df["stage"]).sum().to_dict()


@pytest.mark.parametrize("grid", ["2h", "0,7,9,17,19,22"])
def test_energy_is_plp_and_solar_dark_at_night(
    dirs: tuple[Path, Path], tmp_path: Path, grid: str
) -> None:
    base, pcp = dirs
    out = tmp_path / "out"
    lay = {"month_grid": grid}
    rep = build_case(base, out, DAY, pcp, _opts(layout=lay))
    flat = tmp_path / "flat"
    build_case(base, flat, DAY, pcp, _opts(layout=lay, month_shapes="plp"))
    for rel, uid in (
        ("Generator/pmax.parquet", 4),
        ("Generator/pmax.parquet", 5),
        ("Demand/lmax.parquet", 1),
    ):
        got, want = _energy(out, rel, uid), _energy(flat, rel, uid)
        assert set(got) == set(want) and len(want) == 5
        for stage, mwh in want.items():
            assert got[stage] == pytest.approx(mwh, rel=1e-9), (rel, uid, stage)
    shapes = rep["month_shapes"]
    assert shapes["demand_shape"] == "PCP week"
    assert shapes["solar"]["max_relative_energy_error"] < 1e-9
    assert not shapes["solar"]["energy_above_capacity_lost_mwh"]

    sim = _sim(out)
    starts = [0, *range(2, 24, 2)] if grid == "2h" else [0, 7, 9, 17, 19, 22]
    df = pq.read_table(out / "Generator" / "pmax.parquet").to_pandas()
    sun = df[df["uid"] == 4].set_index("block")["value"]
    old = pq.read_table(flat / "Generator" / "pmax.parquet").to_pandas()
    old = old[old["uid"] == 4].set_index("block")["value"]
    assert sun.max() <= 55.0 + 1e-9
    for st in sim["stage_array"][1:]:
        first = st["first_block"] + 1
        assert st["count_block"] == len(starts)
        # from 0 h: night (0-7 h ends with a trace of dawn in summer)
        assert sun[first] < (1e-12 if grid == "2h" else 0.05)
        assert old[first] == 2.0
        assert sun[first + len(starts) - 1] == 0.0  # 22 h
        noon = first + starts.index(12 if grid == "2h" else 9)
        assert sun[noon] > old[noon]


def test_stage_values_flags_and_discount(
    dirs: tuple[Path, Path], tmp_path: Path
) -> None:
    base, pcp = dirs
    out = tmp_path / "out"
    rep = build_case(base, out, DAY, pcp, _opts())
    sim = _sim(out)
    # filler 27 Jan - 2 Feb: 5 days of January at 50 and 2 of February at 64
    cost = pq.read_table(out / "Generator" / "gcost.parquet").to_pandas()
    by_stage = cost[cost["uid"] == 1].set_index("stage")["value"]
    assert by_stage[2] == pytest.approx((5 * 50.0 + 2 * 64.0) / 7)
    assert by_stage[3] == pytest.approx(64.0)
    # storage bounds stay the ones of the last hour (end of the stage)
    emax = pq.read_table(out / "Reservoir" / "emax.parquet").to_pandas()
    assert emax.set_index("stage")["value"].to_dict()[4] == 950.0
    assert len(sim["phase_array"]) == len(sim["stage_array"]) == 5
    assert all(ph["count_stage"] == 1 for ph in sim["phase_array"][1:])
    # the known week has one aperture, the later phases the hydrologies
    assert [ph["apertures"] for ph in sim["phase_array"][1:]] == [[1]] + [[1, 2]] * 3
    assert rep["inflow_condition"]["known_stages"] == [2]
    # non-periodic stages: gtopt scales the batteries' day by 24 / hours
    keys = {"period_hours", "cycle_group", "chronological", "periodic"}
    assert all(not keys & set(st) for st in sim["stage_array"][1:])
    assert rep["month_grid"] == "2h"
    rows = rep["layout"][1:]
    assert {tuple(r["block_start_hours"]) for r in rows} == {tuple(range(0, 24, 2))}
    assert [r["hours"] for r in rows] == [168, 26 * 24, 31 * 24, 30 * 24]


def _clock_starts(out: Path) -> list[list[int]]:
    """First clock hour of every block, stage by stage (block-hour map)."""
    name = next(p for p in out.glob("*.json") if "report" not in p.name)
    sim = json.loads(name.read_text())["simulation"]
    bhm = pq.read_table(out / "BlockHourMap" / "block_hour_map.parquet").to_pandas()
    first = (bhm.groupby("block")["hour"].min() - 1).to_dict()
    return [
        [first[st["first_block"] + k + 1] for k in range(st["count_block"])]
        for st in sim["stage_array"]
    ]


@pytest.mark.parametrize("grid", ["2h", "0,7,9,17,19,22"])
def test_coarsened_case_has_one_grid_everywhere(
    dirs: tuple[Path, Path], tmp_path: Path, grid: str
) -> None:
    base, pcp = dirs
    out, co = tmp_path / "out", tmp_path / "co"
    build_case(base, out, DAY, pcp, _opts(layout={"month_grid": grid}))
    case = next(p for p in out.glob("daily_2*.json"))
    coarsen_case(case, co)
    starts = _clock_starts(co)
    want = list(range(0, 24, 2)) if grid == "2h" else [0, 7, 9, 17, 19, 22]
    assert starts == [want] * 5
    with pytest.raises(ValueError, match="in the next phases"):
        coarsen_case(case, tmp_path / "bad", "cne")


def test_hourly_case_coarsens_every_phase_at_once(
    dirs: tuple[Path, Path], tmp_path: Path
) -> None:
    base, pcp = dirs
    out, co = tmp_path / "out", tmp_path / "co"
    build_case(base, out, DAY, pcp, _opts(layout={"month_grid": "1h"}))
    coarsen_case(next(p for p in out.glob("daily_2*.json")), co, "0,8,18")
    assert _clock_starts(co) == [[0, 8, 18]] * 5


def test_default_grids_shapes_and_energy_on_uneven_blocks(
    dirs: tuple[Path, Path], tmp_path: Path
) -> None:
    base, pcp = dirs
    grids = {"month_grid": "sscc_cne12", "month_tail_grid": "sscc_cne"}
    lay = {**grids, "month_tail_after": 3}
    out, co, flat = tmp_path / "out", tmp_path / "co", tmp_path / "flat"
    rep = build_case(base, out, DAY, pcp, _opts(layout=lay))
    coarsen_case(next(p for p in out.glob("daily_2*.json")), co)
    build_case(base, flat, DAY, pcp, _opts(layout=lay, month_shapes="plp"))
    assert rep["month_tail"]["from"] == "2026-04-01"
    # the synthetic base is monthly from its start
    assert rep["month_tail"]["base_monthly_from"] == "2026-01-01"
    assert "the base itself goes monthly in 2026-01" in rep["month_tail"]["note"]
    sim = _sim(out)
    name = next(p for p in co.glob("daily_2*.json"))
    stages = json.loads(name.read_text())["simulation"]["stage_array"]
    assert [st["count_block"] for st in stages] == [12, 12, 12, 12, 9]
    assert [st.get("start_hour") for st in stages] == [None] * 4 + [23.0]
    assert "period_hours" not in stages[-1]
    # hours of every block of the 9-block stage, from the block-hour map
    bhm = pq.read_table(co / "BlockHourMap" / "block_hour_map.parquet").to_pandas()
    last = bhm[bhm["block"] > sum(st["count_block"] for st in stages[:-1])]
    hours = last.groupby("block")["hour"].agg(lambda x: sorted(set(x - 1))).tolist()
    assert hours[0] == [0, 1, 23] and hours[1] == [2, 3, 4, 5, 6]
    dur = {b["uid"]: b["duration"] for b in sim["block_array"]}
    tail = [dur[b] for b in sorted(dur)[-9:]]
    assert tail == [30.0 * n for n in (3, 5, 1, 2, 6, 2, 1, 3, 1)]
    for rel, uid in (
        ("Generator/pmax.parquet", 4),
        ("Generator/pmax.parquet", 5),
        ("Demand/lmax.parquet", 1),
        ("Flow/discharge.parquet", 1),
    ):
        want = _energy(flat, rel, uid)
        for stage, mwh in _energy(out, rel, uid).items():
            assert mwh == pytest.approx(want[stage], rel=1e-9), (rel, uid, stage)
    df = pq.read_table(co / "Generator" / "pmax.parquet").to_pandas()
    sun = df[(df["uid"] == 4) & (df["stage"] == 5)].sort_values("block")
    mw = sun["value"].tolist()
    assert mw[0] == 0.0 and mw[-1] == 0.0  # 23-02 and 22-23
    assert max(mw) == mw[4]  # 10-16


def test_demand_from_the_workbook(dirs: tuple[Path, Path], tmp_path: Path) -> None:
    base, _ = dirs
    plp = tmp_path / "plp"
    plp.mkdir()
    write_workbook(plp / "IPLP20260101_mensual.xlsx")
    (base / "plp2gtopt_state.json").write_text(
        json.dumps({"args": {"input_dir": str(plp)}})
    )
    rep = build_case(base, tmp_path / "out", DAY, None, _opts())
    assert "workbook" in rep["month_shapes"]["demand_shape"]
    assert rep["month_shapes"]["demand"]["units_by_source"] == {"workbook": 1}
    row = rep["month_shapes"]["demand"]["stages"]["month_20260301"]
    assert int(np.argmax(row["mw"])) == 19 and max(row["mw"]) > max(row["plp_mw"])


def test_without_profiles_the_bands_are_smoothed(
    dirs: tuple[Path, Path], tmp_path: Path
) -> None:
    rep = build_case(dirs[0], tmp_path / "out", DAY, None, _opts())
    assert rep["month_shapes"]["demand_shape"] == "smoothed PLP bands"
    assert rep["month_shapes"]["demand"]["units_by_source"] == {"smooth": 1}


def test_energy_beyond_the_capacity_is_reported(
    dirs: tuple[Path, Path], tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    base, _ = dirs
    pmax = base / "Generator" / "pmax.parquet"
    df = pq.read_table(pmax).to_pandas()
    df.loc[df["uid"] == 4, "value"] = 55.0  # full power day and night
    df.to_parquet(pmax, index=False)
    rep = build_case(base, tmp_path / "out", DAY, None, _opts())
    solar = rep["month_shapes"]["solar"]
    assert solar["energy_above_capacity_lost_mwh"]["SUN_FV"] > 0
    assert solar["max_relative_energy_error"] < 1e-9
    assert "SUN_FV" in caplog.text


def test_missing_rows_and_mixed_bands_keep_the_plp_values(tmp_path: Path) -> None:
    base_dir = tmp_path / "base"
    _base(base_dir)
    pmax = base_dir / "Generator" / "pmax.parquet"
    df = pq.read_table(pmax).to_pandas()
    df[~((df["uid"] == 4) & (df["block"] % 3 == 1))].to_parquet(pmax, index=False)
    out = tmp_path / "out"
    rep = build_case(base_dir, out, DAY, None, _opts())
    assert rep["month_shapes"]["solar"]["unit_stages_on_plp_bands"] == 4
    # a clock hour in two bands: wind and demand stay as PLP has them
    base = load_base(base_dir)
    base.hour_position[24 * 40] = 2
    lay = build_layout(
        DAY,
        base.origin,
        base.hour_position.tolist(),
        LayoutOptions(mode=MODE_MONTHS, **OLD_WEEKS),
    )
    got = ms.apply_month_shapes(base, lay, out)
    assert got["wind"]["unit_stages_on_plp_bands"] == 1


def test_scenario_schedules_keep_each_energy(tmp_path: Path) -> None:
    base_dir = tmp_path / "base"
    _base(base_dir)
    pmax = base_dir / "Generator" / "pmax.parquet"
    df = pq.read_table(pmax).to_pandas()
    wet = df.assign(scenario=1)
    dry = df.assign(scenario=2, value=df["value"] * 0.5)
    pd.concat([wet, dry]).to_parquet(pmax, index=False)
    out = tmp_path / "out"
    build_case(base_dir, out, DAY, None, _opts())
    got = pq.read_table(out / "Generator" / "pmax.parquet").to_pandas()
    got = got[(got["uid"] == 5) & (got["stage"] == 4)]
    s1, s2 = (got[got["scenario"] == s]["value"].to_numpy() for s in (1, 2))
    # March, flat: 5 / 25 / 12 MW over 8 / 10 / 6 h
    assert s1.sum() * 2 == pytest.approx(8 * 5.0 + 10 * 25.0 + 6 * 12.0)
    assert s2.sum() == pytest.approx(0.5 * s1.sum())


def test_pcp_day_shape_skips_what_is_not_hourly() -> None:
    dem = [
        {"lmax": 5.0},
        {"lmax": [[1.0] * 23]},
        {"lmax": [[2.0] * 24, [4.0] * 24]},
        {"lmax": [1.0] * 24},
    ]
    pcp = {"system": {"demand_array": dem}}
    shape = ms.pcp_day_shape(pcp)
    assert {k: v.tolist() for k, v in shape.items()} == {None: [3.0] * 24}
    # Friday 23 and Saturday 24 January 2026
    shape = ms.pcp_day_shape(pcp, date(2026, 1, 23))
    assert (shape["workday"][0], shape["holiday"][0]) == (2.0, 4.0)
    # one working day only
    assert "holiday" not in ms.pcp_day_shape(
        {"system": {"demand_array": [{"lmax": [1.0] * 24}]}}, date(2026, 1, 23)
    )
    assert not ms.pcp_day_shape(None)


def test_cli_and_bad_shape_mode(dirs: tuple[Path, Path], tmp_path: Path) -> None:
    base, pcp = dirs
    out = tmp_path / "out"
    argv = ["build", "--date", DAY.isoformat(), "--plp-case", str(base)]
    argv += ["--pcp-case", str(pcp), "--base", "pcp", "--no-commitments"]
    argv += [
        "-o",
        str(out),
        "--layout",
        "months",
        *OLD_ARGS,
        "--month-blocks",
        "sscc_cne",
    ]
    argv += ["--month-grid", "0,8,18"]
    argv += ["--month-tail-after", "3", "--month-tail-grid"]
    assert main([*argv, "0,12"]) == 0
    assert [s["count_block"] for s in _sim(out)["stage_array"]] == [168, 3, 3, 3, 2]
    assert main([*argv, "none", "--force"]) == 0
    assert [s["count_block"] for s in _sim(out)["stage_array"]] == [168, 3, 3, 3, 3]
    with pytest.raises(ValueError, match="month shapes"):
        build_case(base, out, DAY, pcp, _opts(month_shapes="x"))


def test_default_layout_ignores_the_month_options(
    dirs: tuple[Path, Path], tmp_path: Path
) -> None:
    base, pcp = dirs
    a, b = tmp_path / "a", tmp_path / "b"
    rep = build_case(base, a, DAY, pcp, BuildOptions(name="x"))
    assert "month_grid" not in rep and "month_shapes" not in rep
    lay = LayoutOptions(month_grid="cne", month_tail_grid="0,12", month_tail_after=1)
    build_case(base, b, DAY, pcp, BuildOptions(name="x", layout=lay))
    files = [p.relative_to(a) for p in a.rglob("*") if p.is_file()]
    assert files and all((a / f).read_bytes() == (b / f).read_bytes() for f in files)


@pytest.mark.integration
def test_coarsened_months_solve(dirs: tuple[Path, Path], tmp_path: Path) -> None:
    gtopt = find_gtopt_binary()
    if gtopt is None:
        pytest.skip("no gtopt binary")
    base, pcp = dirs
    out, co = tmp_path / "out", tmp_path / "co"
    build_case(base, out, DAY, pcp, _opts(method="sddp", lp_iterations=3))
    coarsen_case(next(p for p in out.glob("daily_2*.json")), co)
    case = next(p for p in co.glob("daily_2*.json"))
    res = subprocess.run(
        [gtopt, case.name, "--solver", "highs"],
        cwd=co,
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, res.stdout[-2000:] + res.stderr[-2000:]


def test_filler_week_dates_cross_the_month() -> None:
    st = _layout(DAY).stages[1]
    assert (st.start, st.end) == (datetime(2026, 1, 27), datetime(2026, 2, 3))
    assert st.end - st.start == timedelta(days=7)


# ── block sources: PLP blocks, PET cuts, 9 blocks everywhere ─────────────


def _co(out: Path, co: Path) -> dict[str, Any]:
    coarsen_case(next(p for p in out.glob("daily_2*.json")), co)
    text = next(p for p in co.glob("daily_2*.json")).read_text()
    case: dict[str, Any] = json.loads(text)
    return case


def _cuts(march: tuple[int, ...] = (0, 1, 7, 8, 9, 17, 18, 19)) -> pc.Cuts:
    cuts: pc.Cuts = {(2026, m): (0, 2, 6, 8, 9, 12, 20, 23) for m in range(1, 13)}
    return cuts | {(2026, 2): (0, 2, 7, 9, 12, 18, 20, 23), (2026, 3): march}


def test_pet_cuts_change_with_the_month(
    dirs: tuple[Path, Path], tmp_path: Path
) -> None:
    base, pcp = dirs
    table = tmp_path / "cuts.csv"
    pc.write_cuts(_cuts(), table)
    out, co, flat = tmp_path / "out", tmp_path / "co", tmp_path / "flat"
    argv = ["build", "--date", DAY.isoformat(), "--plp-case", str(base)]
    argv += [
        "--pcp-case",
        str(pcp),
        "--layout",
        "months",
        *OLD_ARGS,
        "--month-blocks",
        "pet",
    ]
    argv += ["--pet-cuts", str(table)]
    assert main([*argv, "-o", str(out)]) == 0
    assert main([*argv, "-o", str(flat), "--month-shapes", "plp"]) == 0
    case = _co(out, co)
    cuts = _cuts()
    jan, feb, mar = (list(cuts[(2026, m)]) for m in (1, 2, 3))
    # the filler (27 Jan - 2 Feb) has 5 days of January and 2 of February
    assert _clock_starts(co) == [jan, jan, feb, mar, jan]
    stages = case["simulation"]["stage_array"]
    assert not any("start_hour" in st or "period_hours" in st for st in stages)
    dur = {b["uid"]: b["duration"] for b in case["simulation"]["block_array"]}
    first = stages[3]["first_block"]
    got = [dur[first + k + 1] for k in range(8)]
    assert got == [31.0 * n for n in (1, 6, 1, 1, 8, 1, 1, 5)]
    for rel, uid in (("Generator/pmax.parquet", 4), ("Demand/lmax.parquet", 1)):
        want = _energy(flat, rel, uid)
        for stage, mwh in _energy(out, rel, uid).items():
            assert mwh == pytest.approx(want[stage], rel=1e-9), (rel, stage)
    rep = json.loads((out / "daily_build_report.json").read_text())
    assert rep["month_blocks"]["source"] == "pet" and "month_grid" not in rep
    with pytest.raises(ValueError, match="in the next phases"):
        coarsen_case(next(p for p in out.glob("daily_2*.json")), tmp_path / "x", "2h")


def test_packaged_pet_table_and_nearest_year() -> None:
    cuts = pc.read_cuts()
    modes, profiles = pc.read_modes(), pc.read_profiles()
    assert cuts == pc.derive_cuts(modes, profiles)
    assert {k for _, _, k in modes} == set(pc.DAY_KINDS)
    for (_, month), c in cuts.items():
        assert len(set(c)) == 12 and c[0] == 0
        p = pc.periods(profiles[month], 4)
        end = p.peak_end % 24
        assert {p.sunrise, p.sunset, end} <= set(c)
        assert sum(p.sunrise <= h < p.sunset for h in c) == 4
        assert sum(p.sunset <= h < p.peak_end for h in c) == 4
        # ramps and plateau apart
        full = pc.daylight(profiles[month]["solar"], pc.PLATEAU_SHARE)
        assert {h for h in full if p.sunrise < h < p.sunset} <= set(c)
    assert cuts[(2027, 6)] == (0, 1, 6, 8, 9, 10, 15, 18, 19, 21, 22, 23)
    late = [m for m in range(1, 13) if pc.periods(profiles[m], 4).extended]
    assert late == [1, 2, 3, 10, 11, 12]
    # 2026 starts in April; after 2031 the last year stands
    assert pc.cuts_of(cuts, datetime(2026, 2, 1)) == "0,2,6,7,8,9,11,17,20,21,22,23"
    assert pc.nearest_month(cuts, 2040, 6) == (2031, 6)
    assert pc.nearest_month([(2026, 5), (2028, 5)], 2027, 5) == (2026, 5)
    with pytest.raises(ValueError, match="calendar month 7"):
        pc.nearest_month([(2026, 5)], 2026, 7)
    # the default blocks of the layout, without a file
    assert LayoutOptions().month_blocks == "pet"
    lay = _layout(DAY, month_blocks="pet")
    assert {len(st.blocks) for st in lay.stages[1:]} == {12}
    lay = _layout(DAY, month_blocks="pet", pet_blocks=(4, 2, 2))
    assert {len(st.blocks) for st in lay.stages[1:]} == {8}


def _map_rows(first: date, n_days: int, work: list[int], free: list[int]) -> str:
    rows = ["A\u00f1o,Mes,D\u00eda,Hora,Bloque"]
    for k in range(n_days):
        d = first + timedelta(days=k)
        blocks = free if d.weekday() >= 5 else work
        rows += [f"{d.year},{d.month},{d.day},{h + 1},{blocks[h]}" for h in range(24)]
    return "\n".join(rows) + "\n\n"


def _report(path: Path, n_months: int = 12) -> None:
    hours = np.arange(24)
    sun = np.interp(hours, [6, 7, 10, 15, 18, 19], [0, 20, 100, 100, 20, 0])
    mw = {
        "solar": sun,
        "wind": np.full(24, 10.0),
        "demand": 100.0 + 40.0 * ((hours >= 19) & (hours < 22)),
    }
    stages = [f"month_2026{m:02d}01" for m in range(1, n_months + 1)]
    shapes = {
        k: {"stages": {n: {"mw": v.tolist()} for n in [*stages, "week_20260101"]}}
        for k, v in mw.items()
    }
    path.write_text(json.dumps({"month_shapes": shapes}))


def test_derive_pet_tables(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    # January as the PET's June; other blocks at the weekend
    work = [7] + [8] * 5 + [7] * 2 + [3] + [2] * 9 + [1] + [5] * 4 + [6]
    path, report = tmp_path / "indhor.csv", tmp_path / "rep.json"
    path.write_text(_map_rows(date(2026, 1, 1), 365, work, [9] * 24), "latin-1")
    got = pc.read_hour_map(path)
    assert len(got) == 365 * 24 and got[datetime(2026, 1, 1, 0)] == 7
    modes = pc.month_modes(got)
    assert modes[(2026, 1, "all")] == work == modes[(2026, 1, "workday")]
    assert modes[(2026, 1, "holiday")] == [9] * 24
    _report(report)
    argv = ["--hour-map", str(path), "--profiles", str(report)]
    assert pc.main([*argv, "-o", str(tmp_path / "t")]) == 0
    cuts = pc.read_cuts(tmp_path / "t" / pc.CUTS_FILE)
    # sun 7-19 h, plateau 10-16 h, evening peak 19-22 h moved to 23 h
    assert pc.periods(pc.read_report_profiles(report)[1], 4) == pc.Periods(
        7, 19, 23, True
    )
    c = cuts[(2026, 1)]
    assert [h for h in c if h >= 7] == [7, 10, 16, 18, 19, 20, 21, 22, 23]
    assert len(c) == 12 and c[0] == 0
    assert "month  1: sun 7-19 h, peak to 23 h (extended)" in capsys.readouterr().out
    assert pc.read_modes(tmp_path / "t" / pc.HOURS_FILE) == modes
    prof = pc.read_profiles(tmp_path / "t" / pc.PROFILES_FILE)
    assert prof[3]["demand"][20] == 140.0
    argv += ["--blocks", "4,2,2", "--last-year", "2025"]
    assert pc.main([*argv, "-o", str(tmp_path / "u")]) == 0
    assert len((tmp_path / "u" / pc.CUTS_FILE).read_text().splitlines()) == 1
    _report(report, 11)
    with pytest.raises(ValueError, match="12 months"):
        pc.read_report_profiles(report)


def test_fit_cells_joins_and_splits_at_least_loss() -> None:
    load = np.repeat(np.arange(12) * 100.0, 2)
    load[4:6] = load[2:4] + 1.0  # 2-4 h and 4-6 h nearly equal
    x = load[None, :]
    cuts = range(0, 24, 2)
    assert 4 not in pc.fit_cells(cuts, (0, 24), 11, set(), x)
    assert 4 in pc.fit_cells(cuts, (0, 24), 11, {4}, x)
    step = np.where(np.arange(24) >= 9, 50.0, 0.0)[None, :]
    assert pc.fit_cells([], (0, 24), 2, set(), step) == [0, 9]
    with pytest.raises(ValueError, match="4 blocks do not fit hours 21-24"):
        pc.fit_cells([], (21, 24), 4, set(), step)


def test_mode_ties_and_partial_months() -> None:
    # a tie of the mode stays with the previous hour, else the lowest block
    day = {datetime(2026, 1, d, h): 5 for d in (1, 2) for h in range(24)}
    day |= {datetime(2026, 1, 2, 0): 3, datetime(2026, 1, 2, 1): 4}
    assert pc.month_modes(day)[(2026, 1, "all")][:2] == [3, 4]
    assert not pc.month_modes({datetime(2026, 1, 1, 0): 1})


def test_bad_pet_files(tmp_path: Path) -> None:
    path = tmp_path / "x.csv"
    path.write_text("a,b,c,d,e\n2026,1,x,1,1\n")
    with pytest.raises(ValueError, match=":2: not an hour map row"):
        pc.read_hour_map(path)
    path.write_text("a,b,c,d,e\n")
    with pytest.raises(ValueError, match="empty hour map"):
        pc.read_hour_map(path)
    path.write_text("year,month\n2026,1\n")
    with pytest.raises(ValueError, match="not a cut table"):
        pc.read_cuts(path)
    pc.write_cuts({(2026, 1): (1, 2, 3)}, path)
    with pytest.raises(ValueError, match="not increasing from 0"):
        pc.read_cuts(path)
    pc.write_cuts({(2026, 1): (0, 2, 3)}, path)
    with pytest.raises(ValueError, match="12 calendar months"):
        pc.read_cuts(path)
    for text, match in (("4,4", "SOLAR,PEAK,NIGHT"), ("4,0,4", ">= 1")):
        with pytest.raises(ValueError, match=match):
            pc.parse_counts(text)
    with pytest.raises(SystemExit):
        main(["build", "--pet-blocks", "4,x,4"])
    with pytest.raises(ValueError, match="7 peak blocks do not fit"):
        pc.packaged_cuts((4, 7, 4))


def test_plp_blocks_keep_the_plp_values(
    dirs: tuple[Path, Path], tmp_path: Path
) -> None:
    base, pcp = dirs
    out, co = tmp_path / "out", tmp_path / "co"
    rep = build_case(base, out, DAY, pcp, _opts(layout={"month_blocks": "plp"}))
    assert "month_shapes" not in rep
    _co(out, co)
    assert _clock_starts(co) == [[0, 8, 18]] * 5
    df = pq.read_table(co / "Generator" / "pmax.parquet").to_pandas()
    assert df[(df["uid"] == 4) & (df["stage"] == 4)]["value"].tolist() == [2, 40, 4]


def test_nine_blocks_everywhere_wrap_midnight(
    dirs: tuple[Path, Path], tmp_path: Path
) -> None:
    base, pcp = dirs
    out, co = tmp_path / "out", tmp_path / "co"
    lay = {"month_grid": "sscc_cne12", "month_tail_grid": "sscc_cne"}
    rep = build_case(base, out, DAY, pcp, _opts(layout={**lay, "month_tail_after": 0}))
    assert rep["month_grid"] == "sscc_cne"
    assert "in every stage" in rep["month_tail"]["note"]
    case_json = next(p for p in out.glob("daily_2*.json"))
    case = json.loads(case_json.read_text())
    case["system"]["user_constraint_array"] = [
        {
            "uid": 1,
            "name": "end",
            "expression": "reservoir('rsv').efin >= 1, for(block in {168})",
        }
    ]
    case_json.write_text(json.dumps(case))
    new = _co(out, co)
    stages = new["simulation"]["stage_array"]
    assert [(s["count_block"], s["start_hour"]) for s in stages] == [(9, 23.0)] * 5
    # the week's last hour lies in block 1 (23-02): the end is block 9
    text = new["system"]["user_constraint_array"][0]["expression"]
    assert "block in {9}" in text
    load = pq.read_table(co / "Demand" / "lmax.parquet").to_pandas()
    hourly = pq.read_table(out / "Demand" / "lmax.parquet").to_pandas()
    dur = {b["uid"]: b["duration"] for b in new["simulation"]["block_array"]}
    week = load[load["stage"] == 1]
    assert (week["value"] * week["block"].map(dur)).sum() == pytest.approx(
        hourly[hourly["stage"] == 1]["value"].sum()
    )
    with pytest.raises(ValueError, match="one stage per phase"):
        coarsen_case(case_json, tmp_path / "x", week_mode="days")


def test_week_groups_must_cover_the_week(
    dirs: tuple[Path, Path], tmp_path: Path
) -> None:
    out = tmp_path / "out"
    build_case(dirs[0], out, DAY, dirs[1], _opts())
    path = out / "daily_build_report.json"
    rep = json.loads(path.read_text())
    rep["month_blocks"]["week_groups"].pop()
    path.write_text(json.dumps(rep))
    with pytest.raises(ValueError, match="do not cover its week"):
        coarsen_case(next(p for p in out.glob("daily_2*.json")), tmp_path / "x")


# ── working day + holiday ────────────────────────────────────────────────

TWO_DAYS = {
    "month_blocks": "pet",
    "month_days": "workday_holiday",
    "phase0_stages": "day",
}


def test_two_typical_days_then_one() -> None:
    lay = _layout(DAY, **TWO_DAYS, day_type_months=1)
    rows = [
        (st.phase, st.kind, st.day_type, len(st.blocks), st.cycle_weight)
        for st in lay.stages[7:]
    ]
    assert rows == [
        (1, "week", "workday", 8, 5.0),
        (1, "week", "holiday", 5, 2.0),
        (2, "bridge", "workday", 8, 19.0),
        (2, "bridge", "holiday", 5, 7.0),  # 3-28 Feb
        (3, "month", "workday", 8, 22.0),
        (3, "month", "holiday", 5, 9.0),
        (4, "month", None, 12, None),
        (5, "month", None, 12, None),
        (6, "month", None, 12, None),
    ]
    two = lay.stages[7:13]
    assert [st.cycle_group for st in two] == [1, 1, 2, 2, 3, 3]
    assert {st.period_hours for st in two} == {24.0}
    assert lay.stages[13].period_hours is None
    # both stages of a span end with the span
    assert (
        two[4].last_hour == two[5].last_hour == max(h for b in two[4].blocks for h in b)
    )
    hours = sorted(h for st in lay.stages for b in st.blocks for h in b)
    assert hours == list(range(19 * 24, 24 * 181))
    # Good Friday, 3 April 2026, is a holiday of its month
    april = _layout(DAY, **TWO_DAYS).stages[-6:-4]
    assert [st.start.month for st in april] == [4, 4]
    assert [st.cycle_weight for st in april] == [21.0, 9.0]


def test_a_span_of_one_day_type_has_one_stage() -> None:
    # the bridge is Saturday 31 January 2026
    lay = _layout(date(2026, 1, 17), **TWO_DAYS)
    bridge = [st for st in lay.stages if st.kind == "bridge"]
    assert [(st.day_type, st.cycle_weight) for st in bridge] == [("holiday", 1.0)]


def test_two_day_options_are_checked() -> None:
    for kw, match in (
        ({"month_days": "x"}, "month_days must be"),
        ({"month_days": "workday_holiday"}, "phase0_stages day"),
        ({"day_type_months": -1}, "day_type_months"),
    ):
        with pytest.raises(ValueError, match=match):
            LayoutOptions(mode=MODE_MONTHS, **OLD_WEEKS, **kw).validate()  # type: ignore[arg-type]
    for text in ("8", "0,5", "8,25"):
        with pytest.raises(SystemExit):
            main(["build", "--day-type-blocks", text])


def _pair_case(
    dirs: tuple[Path, Path], tmp_path: Path, workbook: bool
) -> tuple[Path, Path, dict[str, Any]]:
    base, pcp = dirs
    if workbook:
        plp = tmp_path / "plp"
        plp.mkdir()
        write_workbook(plp / "IPLP20260101_mensual.xlsx")
        (base / "plp2gtopt_state.json").write_text(
            json.dumps({"args": {"input_dir": str(plp)}})
        )
    out, flat = tmp_path / "out", tmp_path / "flat"
    argv = ["build", "--date", DAY.isoformat(), "--plp-case", str(base)]
    argv += [
        "--pcp-case",
        str(pcp),
        "--layout",
        "months",
        *OLD_ARGS,
        "--phase0-stages",
        "day",
    ]
    argv += ["--month-days", "workday_holiday", "--day-type-months", "1"]
    argv += ["--day-type-blocks", "6,4"]
    assert main([*argv, "-o", str(out)]) == 0
    assert main([*argv, "-o", str(flat), "--month-shapes", "plp"]) == 0
    return out, flat, json.loads((out / "daily_build_report.json").read_text())


@pytest.mark.parametrize("workbook", [True, False])
def test_two_days_keep_the_plp_energy_of_the_span(
    dirs: tuple[Path, Path], tmp_path: Path, workbook: bool
) -> None:
    out, flat, rep = _pair_case(dirs, tmp_path, workbook)
    sim = _sim(out)
    for rel, uid in (
        ("Generator/pmax.parquet", 4),
        ("Generator/pmax.parquet", 5),
        ("Demand/lmax.parquet", 1),
    ):
        got, want = _energy(out, rel, uid), _energy(flat, rel, uid)
        for ph in sim["phase_array"][1:]:
            first = ph["first_stage"] + 1
            uids = range(first, first + ph["count_stage"])
            assert sum(got[u] for u in uids) == pytest.approx(
                sum(want[u] for u in uids), rel=1e-9
            ), (rel, uid, ph["name"])
    assert rep["month_shapes"]["demand"]["max_relative_energy_error"] < 1e-9
    source = "workbook" if workbook else "pcp_week"
    assert rep["month_shapes"]["demand"]["units_by_source"] == {source: 1}
    march = {
        k: sum(v["mw"])
        for k, v in rep["month_shapes"]["demand"]["stages"].items()
        if "20260301" in k
    }
    work, free = march["month_workday_20260301"], march["month_holiday_20260301"]
    if workbook:
        assert work != pytest.approx(free, rel=1e-3)
    row = next(r for r in rep["layout"] if r["start"].startswith("2026-03"))
    assert row["hours"] == 31 * 24
    assert [len(b) for b in row["block_start_hours"]] == [6, 4]


def test_two_days_coarsen_the_week_alike(
    dirs: tuple[Path, Path], tmp_path: Path
) -> None:
    out, _, rep = _pair_case(dirs, tmp_path, False)
    co = tmp_path / "co"
    case = _co(out, co)
    sim = case["simulation"]
    assert [ph["count_stage"] for ph in sim["phase_array"]] == [2, 2, 2, 2, 1]
    stages = sim["stage_array"]
    assert [st["count_block"] for st in stages] == [6, 4] * 4 + [12]
    groups = [st.get("cycle_group") for st in stages]
    assert groups[0] == groups[1] and len(set(groups[:8])) == 4
    assert case["options"]["model_options"]["periodic_storage"] is True
    grids = rep["month_blocks"]["week_day_grids"]
    starts = _clock_starts(co)
    assert [",".join(map(str, s)) for s in starts[:2]] == list(grids)
    src = next(p for p in out.glob("daily_2*.json"))
    with pytest.raises(ValueError, match="two typical days"):
        coarsen_case(src, tmp_path / "x", week_mode="days")


@pytest.mark.integration
def test_two_days_solve(dirs: tuple[Path, Path], tmp_path: Path) -> None:
    gtopt = find_gtopt_binary()
    if gtopt is None:
        pytest.skip("no gtopt binary")
    out, _, _ = _pair_case(dirs, tmp_path, False)
    co = tmp_path / "co"
    _co(out, co)
    case = next(p for p in co.glob("daily_2*.json"))
    data = json.loads(case.read_text())
    data["options"]["method"] = "sddp"
    data["options"].pop("cascade_options", None)
    data["options"].setdefault("sddp_options", {})["max_iterations"] = 2
    case.write_text(json.dumps(data))
    res = subprocess.run(
        [gtopt, case.name, "--solver", "highs"],
        cwd=co,
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, res.stdout[-2000:] + res.stderr[-2000:]
