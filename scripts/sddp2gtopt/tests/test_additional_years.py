"""Buffer years of PSR SDDP block studies (``NUMERO DE ANOS ADICIONAL``).

PSR extends the horizon by the additional years of ``sddp.dat`` so that the
stored water keeps a value at the end of the study.  ``sddp2gtopt`` repeats
the last study year's data for them (``--additional-years auto|N``) and
names the buffer stages ``<label>-buffer``; the inflow series run on into
the next historical years, as PSR's forward series do.
"""

from __future__ import annotations

import shutil
from pathlib import Path

import pytest

from sddp2gtopt.sddp_case import (
    _WEEKLY,
    BUFFER_SUFFIX,
    SddpHydro,
    SddpLine,
    SddpSumLimit,
    SddpThermal,
    StageInfo,
    _append_buffer_years,
    _resolve_additional_years,
    load_sddp_block_case,
)
from sddp2gtopt.sddp_case_writer import build_sddp_planning
from sddp2gtopt.sddp_dat_parsers import SddpControl, parse_sddp_control

CASE = Path(__file__).parent / "data" / "sddp_block_case"


def _monthly_stages(first_year: int, first_month: int, n: int) -> list[StageInfo]:
    out = []
    y, m = first_year, first_month
    for _ in range(n):
        out.append(StageInfo(y, m, [float(10 * m), 1.0]))
        m += 1
        if m > 12:
            m, y = 1, y + 1
    return out


def _thermal(n: int) -> SddpThermal:
    return SddpThermal(
        code=1,
        name="T1",
        bus=1,
        pmax=[[float(s), float(s)] for s in range(n)],
        pmin=[[0.0, 0.0] for _ in range(n)],
        gcost=[100.0 + s for s in range(n)],
    )


def _hydro(n: int) -> SddpHydro:
    return SddpHydro(
        code=7,
        name="H7",
        station=7,
        downstream=None,
        spill_to=None,
        active=[True] * n,
        pot=[5.0] * n,
        pmax=[[5.0, 5.0] for _ in range(n)],
        fp=[0.5 + s for s in range(n)],
        qmax=[0.0] * n,
        irrigation=[float(s) for s in range(n)],
    )


def test_control_reads_additional_years(tmp_path: Path) -> None:
    src = (CASE / "sddp.dat").read_text(encoding="latin-1")
    assert parse_sddp_control(CASE / "sddp.dat").additional_years == 0
    (tmp_path / "sddp.dat").write_text(
        src + "NUMERO DE ANOS ADICIONAL     2 0 0\n", encoding="latin-1"
    )
    assert parse_sddp_control(tmp_path / "sddp.dat").additional_years == 2


def test_resolve_additional_years() -> None:
    ctl = SddpControl(additional_years=1)
    assert _resolve_additional_years("auto", ctl) == 1
    assert _resolve_additional_years("0", ctl) == 0
    assert _resolve_additional_years(3, ctl) == 3
    for bad in ("-1", -2, "x", None):
        with pytest.raises(ValueError, match="additional_years"):
            _resolve_additional_years(bad, ctl)  # type: ignore[arg-type]


def test_monthly_buffer_repeats_the_last_year() -> None:
    n = 14  # 2030-11 .. 2031-12
    stages = _monthly_stages(2030, 11, n)
    th, hy = _thermal(n), _hydro(n)
    line = SddpLine(
        1, "L", 1, 2, 220.0, 0.0, 1.0, [True] * n, [50.0 + s for s in range(n)]
    )
    csum = SddpSumLimit(
        1,
        "C",
        [(1.0, k) for k in range(n)],  # not per stage, same length
        [-9999.0] * n,
        [float(s) for s in range(n)],
    )
    demands = {1: [[float(s), 2.0 * s] for s in range(n)]}
    profiles = {"w": [[[0.1 * s, 0.2] for s in range(n)]]}
    notes: list[str] = []
    added = _append_buffer_years(
        1,
        stages,
        {"thermals": [th], "hydros": [hy], "lines": [line], "sum_limits": [csum]},
        demands,
        profiles,
        notes,
    )
    assert added == 12
    assert len(stages) == n + 12
    # The buffer is 2032-01 .. 2032-12, a copy of 2031-01 .. 2031-12
    # (stages 2..13, 0-based).
    src = list(range(2, 14))
    buf = stages[n:]
    assert [(s.year, s.month) for s in buf] == [(2032, m) for m in range(1, 13)]
    assert all(s.buffer for s in buf) and not any(s.buffer for s in stages[:n])
    assert buf[0].label == "2032-01" + BUFFER_SUFFIX
    assert [s.durations for s in buf] == [stages[i].durations for i in src]
    assert th.gcost[n:] == [100.0 + i for i in src]
    assert th.pmax[n:] == [[float(i)] * 2 for i in src]
    assert hy.fp[n:] == [0.5 + i for i in src]
    assert hy.irrigation[n:] == [float(i) for i in src]
    assert csum.terms == [(1.0, k) for k in range(n)]  # not a per-stage list
    assert line.tmax[n:] == [50.0 + i for i in src] and len(line.active) == n + 12
    assert csum.ub[n:] == [float(i) for i in src]
    assert demands[1][n:] == [[float(i), 2.0 * i] for i in src]
    assert profiles["w"][0][n:] == [[0.1 * i, 0.2] for i in src]
    # Deep copies: editing a buffer stage leaves the study year intact.
    th.pmax[n][0] = -1.0
    demands[1][n][0] = -1.0
    assert th.pmax[2][0] == 2.0 and demands[1][2][0] == 2.0
    assert any("buffer: 1 additional year" in s and "stages 15-26" in s for s in notes)
    assert "the inflow series continue" in notes[-1]


def test_two_buffer_years_and_none() -> None:
    stages = _monthly_stages(2030, 1, 12)
    th = _thermal(12)
    assert _append_buffer_years(0, stages, {"thermals": [th]}, {}, {}, []) == 0
    assert len(stages) == 12 and len(th.gcost) == 12
    assert _append_buffer_years(2, stages, {"thermals": [th]}, {}, {}, []) == 24
    assert [s.year for s in stages[12:]] == [2031] * 12 + [2032] * 12
    assert th.gcost[24:] == th.gcost[:12]


def test_weekly_buffer_uses_52_weeks() -> None:
    token = _WEEKLY.set(True)
    try:
        stages = [StageInfo(2017, w, [168.0], start=(2017, 1, 1)) for w in range(1, 53)]
        stages += [StageInfo(2018, w, [168.0], start=(2018, 1, 1)) for w in range(1, 4)]
        assert _append_buffer_years(1, stages, {}, {}, {}, []) == 52
    finally:
        _WEEKLY.reset(token)
    buf = stages[55:]
    # Copy of 2017-w04 .. 2018-w03, one year later.
    assert (buf[0].year, buf[0].month) == (2018, 4)
    assert (buf[-1].year, buf[-1].month) == (2019, 3)
    assert buf[0].start == (2018, 1, 22)
    assert buf[-1].label == "2019-w03" + BUFFER_SUFFIX


def test_short_horizon_repeats_whole_horizon() -> None:
    stages = _monthly_stages(2030, 3, 2)
    assert _append_buffer_years(1, stages, {}, {}, {}, []) == 2
    assert [(s.year, s.month) for s in stages[2:]] == [(2031, 3), (2031, 4)]


def _with_additional(tmp_path: Path, years: int) -> Path:
    dst = tmp_path / "case"
    shutil.copytree(CASE, dst)
    ctl = dst / "sddp.dat"
    ctl.write_text(
        ctl.read_text(encoding="latin-1")
        + f"NUMERO DE ANOS ADICIONAL     {years} 0 0\n",
        encoding="latin-1",
    )
    return dst


def test_load_auto_follows_sddp_dat_and_override(tmp_path: Path) -> None:
    case_dir = _with_additional(tmp_path, 1)
    auto = load_sddp_block_case(case_dir)
    assert auto.buffer_stages == 2 and len(auto.stages) == 4
    assert any(n.startswith("buffer:") for n in auto.skipped)
    none = load_sddp_block_case(case_dir, additional_years=0)
    assert none.buffer_stages == 0 and len(none.stages) == 2
    # Two buffer years: the 3 series (2001-2003) of the 2000-2004 record
    # replay 2001..2005 at most; the psr replay does not wrap the record.
    with pytest.raises(ValueError, match="outside the record 2000-2004"):
        load_sddp_block_case(case_dir, additional_years="2")
    two = load_sddp_block_case(case_dir, additional_years="2", num_scenarios=2)
    assert two.buffer_stages == 4 and len(two.stages) == 6
    # Per-stage data of every element follows the stage count.
    for t in two.thermals:
        assert len(t.gcost) == 6 and t.gcost[2:4] == t.gcost[0:2]
    for code, per_scn in two.inflows.items():
        assert all(len(row) == 6 for row in per_scn), code
    for grid in two.demands.values():
        assert len(grid) == 6 and grid[4:6] == grid[0:2]


def test_writer_names_the_buffer_stages(tmp_path: Path) -> None:
    case = load_sddp_block_case(_with_additional(tmp_path, 1))
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    sim = planning["simulation"]
    names = [s["name"] for s in sim["stage_array"]]
    assert names == ["2030-03", "2030-04", "2031-03-buffer", "2031-04-buffer"]
    assert len(sim["block_array"]) == 4 * case.num_blocks
    assert len(sim["phase_array"]) == 4


def test_historical_num_scenarios_may_exceed_series() -> None:
    # The fixture has NUMERO DE SERIES 3; an explicit historical replay
    # takes the requested number of consecutive historical years.
    five = load_sddp_block_case(CASE, inflow_mode="historical", num_scenarios=5)
    assert len(five.scenarios) == 5 and len(five.hydro_years) == 5
    capped = load_sddp_block_case(CASE, num_scenarios=5)
    assert len(capped.scenarios) == 3


def _assert_series_continue(cont, base) -> None:  # type: ignore[no-untyped-def]
    """Buffer year of series i = study year of series i + 1; study stages
    unchanged."""
    assert cont.inflows.keys() == base.inflows.keys() and cont.inflows
    differ = False
    for code, per_scn in cont.inflows.items():
        assert all(len(row) == 4 for row in per_scn), code
        assert [r[:2] for r in per_scn] == base.inflows[code], code
        for i in range(len(per_scn) - 1):
            assert per_scn[i][2:4] == per_scn[i + 1][0:2], (code, i)
        differ = differ or any(r[2:4] != r[0:2] for r in per_scn)
    assert differ  # the fixture record is not constant across years
    assert any(n.startswith("buffer inflows: the forward series") for n in cont.skipped)
    buf_note = next(n for n in cont.skipped if n.startswith("buffer:"))
    assert "the inflow series continue" in buf_note


def test_historical_buffer_continues_the_replay(tmp_path: Path) -> None:
    # Historical replay: scenario i replays year y0 + i, so the buffer year
    # of scenario i must be the study year of scenario i + 1 (same months,
    # next historical year), not a copy of its own last study year.
    case_dir = _with_additional(tmp_path, 1)
    cont = load_sddp_block_case(case_dir, inflow_mode="historical", num_scenarios=4)
    base = load_sddp_block_case(
        case_dir, inflow_mode="historical", num_scenarios=4, additional_years=0
    )
    assert cont.buffer_stages == 2 and cont.hydro_years == base.hydro_years
    _assert_series_continue(cont, base)


def test_historical_buffer_wraps_the_record(tmp_path: Path) -> None:
    # Starting at the last usable year, the buffer year wraps to the first
    # year of the record, exactly as a study year past the record does.
    case_dir = _with_additional(tmp_path, 1)
    probe = load_sddp_block_case(case_dir, inflow_mode="historical", num_scenarios=50)
    years = probe.hydro_years
    first, last = min(years), max(years)
    one_last = load_sddp_block_case(
        case_dir, inflow_mode="historical", num_scenarios=1, hydro_first_year=last
    )
    one_first = load_sddp_block_case(
        case_dir, inflow_mode="historical", num_scenarios=1, hydro_first_year=first
    )
    for code, per_scn in one_last.inflows.items():
        assert per_scn[0][2:4] == one_first.inflows[code][0][0:2], code


def test_psr_replay_continues_the_series(tmp_path: Path) -> None:
    # PSR forward series s replays the historical years y0 + s - 1, y0 + s,
    # ... consecutively, the additional years included.
    case_dir = _with_additional(tmp_path, 1)
    cont = load_sddp_block_case(case_dir)
    base = load_sddp_block_case(case_dir, additional_years=0)
    assert cont.hydro_years == base.hydro_years == [2001, 2002, 2003]
    _assert_series_continue(cont, base)


def test_psr_replay_past_the_record_is_an_error(tmp_path: Path) -> None:
    # Series 3 starts in 2003: its second buffer year needs 2005, past the
    # 2000-2004 record.  No silent repeat, no zero inflows.
    case_dir = _with_additional(tmp_path, 2)
    with pytest.raises(ValueError, match=r"series 3 \(historical year 2003\)"):
        load_sddp_block_case(case_dir)


def test_cli_has_no_buffer_inflows_option() -> None:
    from sddp2gtopt.main import make_parser  # pylint: disable=import-outside-toplevel

    with pytest.raises(SystemExit):
        make_parser().parse_args(["-i", str(CASE), "--buffer-inflows", "repeat"])
