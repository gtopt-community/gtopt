# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--phase0-stages week``: the PCP week as ONE stage of hourly blocks.

Owner decision 2026-12-20: phase 0 is one monolithic UC MIP whose stages
are not cyclic, so the day partition only adds stage boundaries.  Every
place that assumed "one phase-0 stage = 24 h" must follow the layout.
"""

from __future__ import annotations

import json
from datetime import date, datetime
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from gtopt_daily.base import find_case_json
from gtopt_daily.builder import BuildOptions, build_case, set_phase0_cycle_close
from gtopt_daily.calendar import (
    KIND_UC_DAY,
    KIND_UC_WEEK,
    LayoutOptions,
    build_layout,
)
from gtopt_daily.coarsen import coarsen_case
from gtopt_daily.fuels import add_gas_tanks, stage_offtake
from gtopt_daily.main import build_parser
from gtopt_daily.pcp_base import (
    Grid,
    PcpBaseReport,
    hourly,
    make_grid,
    rewrite_pampl,
)
from gtopt_daily.pcp_overlay import _phase0_keys, _replace_rows
from gtopt_daily.pmin_check import _fixed_off, reconcile_pmin
from gtopt_daily.uc_grid import (
    apply_uc_cells,
    cell_labels,
    cell_runs,
    mixed_fixed_cells,
    parse_uc_grid,
)
from gtopt_daily.tests.synth import write_base, write_pcp

ORIGIN = datetime(2026, 10, 1)
DAY = date(2026, 2, 10)
WEEK = LayoutOptions(phase0_stages="week")
DAYS = LayoutOptions(phase0_stages="day")
GRID = "1h:3d,sscc_cne:rest"


def _positions(n_days: int) -> list[int]:
    return [0 if h % 24 < 8 else (1 if h % 24 < 18 else 2) for h in range(24 * n_days)]


# ── layout ────────────────────────────────────────────────────────────────


def test_layout_week_is_one_stage_and_rest_unchanged() -> None:
    pos = _positions(200)
    day = build_layout(date(2026, 11, 3), ORIGIN, pos, DAYS)
    week = build_layout(date(2026, 11, 3), ORIGIN, pos, WEEK)
    # the default (owner decision 2026-12-20) is the one-stage week
    assert build_layout(date(2026, 11, 3), ORIGIN, pos).stages == week.stages
    st0 = week.stages[0]
    assert week.phases[0] == (0, 1)
    assert st0.kind == KIND_UC_WEEK and st0.label == "uc_week_20261103"
    assert st0.chronological and len(st0.blocks) == 168
    assert all(len(b) == 1 for b in st0.blocks)
    assert [b for s in day.stages[:7] for b in s.blocks] == list(st0.blocks)
    assert {s.kind for s in day.stages[:7]} == {KIND_UC_DAY}
    assert st0.start == day.stages[0].start and st0.end == day.stages[6].end
    # every later stage is the same
    assert week.stages[1:] == day.stages[7:]
    assert list(week.phases[1:]) == [(f - 6, c) for f, c in day.phases[1:]]
    assert WEEK.phase0_stage_hours() == 168
    assert LayoutOptions().phase0_stage_hours() == 168
    assert DAYS.phase0_stage_hours() == 24
    assert LayoutOptions(phase0_days=3, phase0_stages="week").phase0_stage_hours() == 72


def test_layout_rejects_unknown_phase0_stages() -> None:
    with pytest.raises(ValueError, match="phase0_stages"):
        LayoutOptions(phase0_stages="month").validate()


def test_grid_of_week_layout() -> None:
    lay = build_layout(date(2026, 11, 3), ORIGIN, _positions(200), WEEK)
    grid = make_grid(lay, 168)
    assert grid.n0_stages == 1
    assert int(grid.phase0.sum()) == 168
    assert not grid.phase0[168:].any()
    day = make_grid(build_layout(date(2026, 11, 3), ORIGIN, _positions(200), DAYS), 168)
    assert day.n0_stages == 7 and int(day.phase0.sum()) == 168
    # the default keeps the old rule (one stage per day)
    old = Grid(np.array([1, 2]), np.array([1, 2]), [np.array([0])] * 2, 48, 3)
    assert old.n0_stages == 2


# ── UC grid: Block.commitment_cell, midnight merge ────────────────────────


def test_cell_labels_split_matches_day_cells_and_merge_saves_one_per_day() -> None:
    grid = parse_uc_grid(GRID, 7)
    split = cell_labels(grid, False)
    merge = cell_labels(grid, True)
    assert len(split) == len(merge) == 168
    # day layout: 24, 24, 24, then sscc_cne cut at 00 = 10 per day
    assert len(set(split)) == 3 * 24 + 4 * 10 == 112
    # merged 23-02 across the 3 midnights between the sscc_cne days
    assert len(set(merge)) == 109
    runs = cell_runs(merge)
    assert (95, 3) in runs  # day 4 23:00 .. day 5 02:00
    assert (72, 2) in runs  # day 4 00-02: the hourly day 3 ends at 24
    assert runs[-1] == (167, 1)  # last 23-24 piece, end of the week
    assert sum(n for _, n in runs) == 168


def test_cell_labels_break_at_midnight_and_grid_change() -> None:
    # cne has a break at 0: nothing to merge
    cne = parse_uc_grid("cne:rest", 3)
    assert cell_labels(cne, True) == cell_labels(cne, False)
    assert len(set(cell_labels(cne, True))) == 12
    # a change of grid at midnight always starts a cell
    mixed = parse_uc_grid("sscc_cne:1d,sscc_cne12:1d", 2)
    lab = cell_labels(mixed, True)
    assert lab[24] != lab[23]
    # the same wrapping grid on both days: 23 and 00 share the cell
    same = parse_uc_grid("sscc_cne:rest", 2)
    lab = cell_labels(same, True)
    assert lab[23] == lab[24] == lab[25] != lab[26]


def test_apply_uc_cells_and_mixed_cells_across_midnight(tmp_path: Path) -> None:
    grid = parse_uc_grid("sscc_cne:rest", 2)
    labels = cell_labels(grid, True)
    blocks: list[dict[str, Any]] = [{"uid": i + 1} for i in range(50)]
    assert apply_uc_cells(blocks, labels) == 48
    assert blocks[0]["commitment_cell"] == 1
    assert blocks[23]["commitment_cell"] == blocks[25]["commitment_cell"]
    assert "commitment_cell" not in blocks[48]
    # a fixed status that switches at midnight lies inside the merged cell
    vals = [1.0] * 24 + [0.0] * 24
    path = tmp_path / "fixed_status.parquet"
    pq.write_table(
        pa.table(
            {
                "uid": pa.array([7] * 48, pa.int32()),
                "block": pa.array(range(1, 49), pa.int32()),
                "value": vals,
            }
        ),
        path,
    )
    merged = mixed_fixed_cells(path, grid, 48, True)
    assert merged == [
        {"uid": 7, "day": 1, "cell_hours": [23, 26], "values": [1.0, 0.0, 0.0]}
    ]
    assert not mixed_fixed_cells(path, grid, 48, False)


# ── per-stage data: cycle close, user constraints, fuels, tanks ───────────


def test_cycle_close_week_one_stage() -> None:
    system: dict[str, Any] = {"battery_array": [{"name": "B", "eini": 3.0}]}
    assert set_phase0_cycle_close(system, 1, "week") == 1
    bat = system["battery_array"][0]
    assert bat["cycle_close"] == ["equal"] and "eini" not in bat


def test_rewrite_pampl_one_week_stage() -> None:
    rhs = ", ".join(["5"] * 168)
    text = (
        'constraint A:\n  generator("G").generation <= 3;\n'
        f'constraint B rhs [{rhs}]:\n  generator("G").generation <= 5;\n'
    )
    moved: list[dict[str, Any]] = []
    out, _ = rewrite_pampl(text, {}, set(), 1, moved=moved, n_hours=168)
    assert "for(stage in 1..1)" in out
    assert [m["name"] for m in moved] == ["B"]
    assert len(moved[0]["rhs"][0]) == 168
    # default: 24 h per stage
    out, _ = rewrite_pampl(text, {}, set(), 7, moved=[])
    assert "for(stage in 1..7)" in out


def test_stage_offtake_week_budget_matches_sum_of_days() -> None:
    def fuels() -> dict[str, list[dict[str, Any]]]:
        return {
            "fuel_array": [{"uid": 1, "name": "gas", "max_offtake": 700.0}],
            "generator_array": [
                {"name": "A", "fuel": "gas", "heat_rate": 0.5, "pmax": 100.0}
            ],
        }

    day, week = fuels(), fuels()
    stage_offtake(day, {}, [24.0] * 7 + [720.0], 7, hourly)
    stage_offtake(week, {}, [168.0, 720.0], 1, hourly)
    d = np.asarray(day["fuel_array"][0]["max_offtake"], dtype=float)
    w = np.asarray(week["fuel_array"][0]["max_offtake"], dtype=float)
    # day: the weekly PCP budget cut pro rata (100 per day, no shift between
    # days); week: the weekly budget itself, same total
    assert d[:7] == pytest.approx([100.0] * 7)
    assert w[0] == pytest.approx(700.0) == pytest.approx(float(d[:7].sum()))
    assert w[1] == pytest.approx(d[7])


def test_gas_tanks_one_week_stage() -> None:
    emax = [50.0] * 168
    tank = {
        "junction_array": [{"name": "gastank_g"}],
        "reservoir_array": [
            {"name": "gastank_g", "junction": "gastank_g", "emax": [emax]}
        ],
        "flow_array": [
            {"name": "cargo", "junction": "gastank_g", "discharge": [[[1.0] * 168]]}
        ],
    }
    base: dict[str, Any] = {}
    add_gas_tanks(base, tank, [168, 3], 1, 1)
    res = base["reservoir_array"][0]
    assert [len(r) for r in res["emax"]] == [168, 3]
    assert base["flow_array"][0]["active"] == [1, 0]
    assert base["flow_array"][1]["active"] == [0, 1]


def test_member_schedules_one_row_for_the_week() -> None:
    # pylint: disable=import-outside-toplevel,protected-access
    from gtopt_daily.pcp_base import _member_schedules

    grid = Grid(
        stage=np.array([1] * 168 + [2]),
        block=np.arange(1, 170),
        hours=[np.array([h]) for h in range(168)] + [np.arange(168, 192)],
        n0=168,
        n_stages=2,
        n0_stages=1,
    )
    pmin = [float(h % 24) for h in range(168)]
    e = {"name": "c", "members": [{"name": "m", "pmin": [pmin]}]}
    _member_schedules("Commitment", e, grid, PcpBaseReport())
    got = e["members"][0]["pmin"]
    assert [len(r) for r in got] == [168, 1]
    assert got[0] == pmin and got[1] == [0.0]


def test_overlay_keys_follow_stage_hours(tmp_path: Path) -> None:
    keys = _phase0_keys(48, 48)
    assert set(keys["stage"]) == {1}
    assert _phase0_keys(48)["stage"].tolist()[-1] == 2
    path = tmp_path / "x.parquet"
    df = pd.DataFrame(
        {
            "stage": np.array([1] * 48 + [2], dtype=np.int32),
            "block": np.arange(1, 50, dtype=np.int32),
            "uid": np.ones(49, dtype=np.int32),
            "value": np.zeros(49),
        }
    )
    pq.write_table(pa.Table.from_pandas(df, preserve_index=False), path)
    new = keys.assign(uid=1, value=1.0)
    assert _replace_rows(path, new, 48, 48) == 48
    out = pq.read_table(path).to_pandas()
    assert out["value"].tolist() == [1.0] * 48 + [0.0]


def test_pmin_check_phase0_stages_from_keys(tmp_path: Path) -> None:
    keys = [(1, b) for b in range(1, 49)] + [(2, 49)]
    system: dict[str, Any] = {
        "generator_array": [{"uid": 1, "name": "G", "pmax": 10.0}],
        "commitment_array": [{"uid": 1, "generator": 1, "fixed_status": 0.0}],
    }
    off = _fixed_off(system, tmp_path, 48, {b: s for s, b in keys})
    assert set(off["stage"]) == {1} and len(off) == 48
    rep = reconcile_pmin(system, tmp_path, 48, keys)
    assert isinstance(rep, dict)


# ── whole builds: day vs week on the synthetic case ──────────────────────


def _build(tmp_path: Path, dirname: str, **kw: Any) -> tuple[dict, dict, Path]:
    base = tmp_path / "base"
    pcp = tmp_path / "pcp"
    if not base.exists():
        write_base(base)
        write_pcp(pcp, DAY)
        f = pcp / "pcp.json"
        data = json.loads(f.read_text(encoding="utf-8"))
        data["system"]["fuel_array"][0]["max_offtake"] = 7000.0
        f.write_text(json.dumps(data), encoding="utf-8")
    out = tmp_path / dirname
    rep = build_case(base, out, DAY, pcp, BuildOptions(**kw))
    case = json.loads((out / f"{rep['case_json']}").read_text(encoding="utf-8"))
    return rep, case, out


def _phase0_energy(out: Path, n_stages: int) -> float:
    df = pq.read_table(out / "Demand" / "lmax.parquet").to_pandas()
    return float(df[df["stage"] <= n_stages]["value"].sum())


@pytest.mark.parametrize("base", ["plp", "pcp"])
def test_build_day_vs_week(tmp_path: Path, base: str) -> None:
    # day explicitly, week by default
    rd, cd, od = _build(tmp_path, "day", base=base, uc_grid=GRID, name="d", layout=DAYS)
    rw, cw, ow = _build(tmp_path, "week", base=base, uc_grid=GRID, name="w")
    sd, sw = cd["simulation"], cw["simulation"]
    assert rd["layout"][0]["stages"] == 7 and rw["layout"][0]["stages"] == 1
    assert rw["layout"][0]["kind"] == "uc_week" and rw["layout"][0]["blocks"] == 168
    assert sw["phase_array"][0]["count_stage"] == 1
    assert sw["stage_array"][0]["count_block"] == 168
    assert sw["stage_array"][0]["chronological"] is True
    # same blocks and durations, 6 fewer stages, later stages identical
    assert sd["block_array"] == [
        {k: v for k, v in b.items() if k != "commitment_cell"}
        for b in sw["block_array"]
    ]
    assert len(sd["stage_array"]) == len(sw["stage_array"]) + 6
    strip = ("uid", "first_block")
    assert [
        {k: v for k, v in s.items() if k not in strip} for s in sd["stage_array"][7:]
    ] == [{k: v for k, v in s.items() if k not in strip} for s in sw["stage_array"][1:]]
    # demand energy of phase 0 unchanged
    assert _phase0_energy(od, 7) == pytest.approx(_phase0_energy(ow, 1))
    # UC grid: stage breaks per day vs block cells merged across midnight
    ug_d, ug_w = rd["uc_grid"], rw["uc_grid"]
    assert ug_d["layout"] == "stage_commitment_breaks"
    assert ug_w["layout"] == "block_commitment_cell"
    assert ug_d["cells_total"] == ug_w["cells_total_split_at_midnight"] == 112
    assert ug_w["cells_total"] == 109
    assert all("commitment_breaks" not in s for s in sw["stage_array"])
    cells = [b.get("commitment_cell") for b in sw["block_array"][:168]]
    assert None not in cells and len(set(cells)) == 109
    assert "commitment_cell" not in sw["block_array"][168]
    # battery / cycle close and fuel budgets
    assert rw["battery_cycle_close"]["stages"] == 1
    if base == "plp":
        fd = {f["name"]: f for f in cd["system"].get("fuel_array", [])}
        fw = {f["name"]: f for f in cw["system"].get("fuel_array", [])}
        assert fd == fw  # the PLP base takes no PCP fuel budget
    else:
        coal_d = next(f for f in cd["system"]["fuel_array"] if f["name"] == "coal")
        coal_w = next(f for f in cw["system"]["fuel_array"] if f["name"] == "coal")
        assert sum(coal_d["max_offtake"][:7]) == pytest.approx(7000.0)
        assert coal_w["max_offtake"][0] == pytest.approx(7000.0)
        assert coal_d["max_offtake"][7:] == pytest.approx(coal_w["max_offtake"][1:])
        ucs = cw["system"].get("user_constraint_array", [])
        for u in ucs:
            assert len(u["active_stages"]) == len(sw["stage_array"])


def test_build_week_split_and_bad_midnight(tmp_path: Path) -> None:
    wk = LayoutOptions(phase0_stages="week")
    rep, _, _ = _build(tmp_path, "s", uc_grid=GRID, layout=wk, uc_grid_midnight="split")
    assert rep["uc_grid"]["cells_total"] == 112
    assert rep["uc_grid"]["midnight"] == "split"
    with pytest.raises(ValueError, match="midnight"):
        _build(tmp_path, "x", uc_grid=GRID, layout=wk, uc_grid_midnight="x")


def test_build_week_commitment_breaks_conflict(tmp_path: Path) -> None:
    write_base(tmp_path / "base")
    write_pcp(tmp_path / "pcp", DAY)
    f = find_case_json(tmp_path / "base")
    data = json.loads(f.read_text(encoding="utf-8"))
    data.setdefault("options", {}).setdefault("model_options", {})[
        "commitment_breaks"
    ] = [0.0, 12.0]
    f.write_text(json.dumps(data), encoding="utf-8")
    with pytest.raises(ValueError, match="commitment_cell"):
        build_case(
            tmp_path / "base",
            tmp_path / "o",
            DAY,
            tmp_path / "pcp",
            BuildOptions(base="pcp", uc_grid=GRID, layout=WEEK),
        )


def test_build_week_mixed_fixed_status_unit_per_block(tmp_path: Path) -> None:
    """A fixed status that changes inside a cell: 1 h commitment_period."""
    write_base(tmp_path / "base")
    write_pcp(tmp_path / "pcp", DAY)
    f = tmp_path / "pcp" / "pcp.json"
    data = json.loads(f.read_text(encoding="utf-8"))
    fs = [1.0] * 100 + [0.0] * 68
    data["system"]["commitment_array"][0]["fixed_status"] = [fs]
    data["system"]["commitment_array"][0]["commitment_grid"] = "block"
    f.write_text(json.dumps(data), encoding="utf-8")
    rep = build_case(
        tmp_path / "base",
        tmp_path / "o",
        DAY,
        tmp_path / "pcp",
        BuildOptions(uc_grid=GRID, layout=WEEK, name="w"),
    )
    assert rep["uc_grid"]["units_kept_per_block"] == ["uc_G_TH"]
    case = json.loads((tmp_path / "o" / "w.json").read_text(encoding="utf-8"))
    c = case["system"]["commitment_array"][0]
    assert c["commitment_period"] == 1.0 and "commitment_grid" not in c


def test_coarsen_week_build(tmp_path: Path) -> None:
    _, _, out = _build(tmp_path, "w", layout=WEEK, name="w")
    rep = coarsen_case(out / "w.json", tmp_path / "c", "2h")
    assert rep.week_blocks == (168, 12)
    data = json.loads((tmp_path / "c" / "w_blocks.json").read_text("utf-8"))
    st0 = data["simulation"]["stage_array"][0]
    assert st0["count_block"] == 12 and "chronological" not in st0
    assert st0["name"].startswith("typical_")
    assert data["simulation"]["block_array"][0]["duration"] == 14.0
    with pytest.raises(ValueError, match="one stage per day"):
        coarsen_case(out / "w.json", tmp_path / "c2", "2h", week_mode="days")


def test_cli_phase0_stages() -> None:
    args = build_parser().parse_args(
        [
            "build",
            "--date",
            "2026-02-10",
            "--plp-case",
            "x",
            "-o",
            "y",
            "--phase0-stages",
            "day",
            "--uc-grid-midnight",
            "split",
        ]
    )
    assert args.phase0_stages == "day" and args.uc_grid_midnight == "split"
    dflt = build_parser().parse_args(
        ["build", "--date", "2026-02-10", "--plp-case", "x", "-o", "y"]
    )
    assert dflt.phase0_stages == "week" and dflt.uc_grid_midnight == "merge"
