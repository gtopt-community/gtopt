"""Inflow history from another PSR case (``--inflow-history-from``).

The XM weekly base carries one forecast inflow series; the UPME monthly
base of the same system has 1937-2015.  Stations are matched by PSR code,
and a monthly history is split into PSR weeks with the study's own weekly
shape scaled to each historical month.
"""

from __future__ import annotations

import shutil
from pathlib import Path

import pytest

from sddp2gtopt.sddp_case import (
    _WEEKLY,
    _history_years,
    _inflow_history,
    _monthly_to_weekly,
    _weekly_shape,
    _weeks_by_month,
    load_sddp_block_case,
)

CASE = Path(__file__).parent / "data" / "sddp_block_case"


def _write_hinflw(
    path: Path, codes: list[int], rows: dict[tuple[int, int], list[float]]
) -> None:
    lines = [f"{1:2d}/{min(y for y, _ in rows):4d}" + "".join(f"{c:7d}" for c in codes)]
    for (y, m), vals in sorted(rows.items()):
        lines.append(f"{m:2d}/{y:4d}" + "".join(f"{v:7.2f}" for v in vals))
    path.write_text("\n".join(lines) + "\n", encoding="latin-1")


def _other_case(
    tmp_path: Path, codes: list[int], years: range, chidro: str | None = None
) -> Path:
    other = tmp_path / "upme"
    other.mkdir()
    rows = {
        (y, m): [float(c - 700) * 10 + m + 0.01 * (y - years[0]) for c in codes]
        for y in years
        for m in range(1, 13)
    }
    _write_hinflw(other / "hinflw.dat", codes, rows)
    if chidro is not None:
        (other / "chidrott.dat").write_text(chidro, encoding="latin-1")
    return other


def test_weeks_by_month_cover_the_year() -> None:
    by = _weeks_by_month(2017)
    assert sorted(by) == list(range(1, 13))
    assert sum(len(w) for w in by.values()) == 52
    assert by[1][0] == 1 and by[12][-1] == 52
    assert all(len(w) in (4, 5) for w in by.values())


def test_weekly_shape_ignores_missing_and_zero() -> None:
    shape = _weekly_shape(
        {(2014, 1): 0.0, (2015, 1): 4.0, (2016, 1): 2.0, (2016, 2): -99.0}
    )
    assert shape[1] == pytest.approx(3.0)
    assert shape[2] == 0.0 and len(shape) == 52


def test_monthly_to_weekly_keeps_the_monthly_mean() -> None:
    weeks = _weeks_by_month(2001)
    shape = {w: float(w % 3 + 1) for w in range(1, 53)}
    monthly = {(2001, m): 10.0 * m for m in range(1, 13)}
    monthly[(2001, 5)] = -99.0  # missing month
    out = _monthly_to_weekly(monthly, shape)
    for m, ws in weeks.items():
        vals = [out[(2001, w)] for w in ws]
        if m == 5:
            assert vals == [-1.0] * len(ws)
            continue
        assert sum(vals) / len(vals) == pytest.approx(10.0 * m)
        # The within-month pattern follows the shape.
        assert vals[0] / vals[1] == pytest.approx(shape[ws[0]] / shape[ws[1]])
    flat = _monthly_to_weekly({(2001, 2): 7.0}, {})
    assert {flat[(2001, w)] for w in weeks[2]} == {7.0}


_CHIDRO_OTHER = (
    "!NUM ...Nombre... .PV. .VAA .TAA\n"
    "9101 Embalse       701 9102 9102\n"
    "9102 Otra planta   702\n"
)


def test_inflow_history_maps_by_code_and_warns(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    other = _other_case(tmp_path, [701, 702], range(1990, 1993), _CHIDRO_OTHER)
    own = {
        703: {(2014, w): float(w) for w in range(1, 53)},
        701: {(2014, w): 1.0 for w in range(1, 53)},
    }
    notes: list[str] = []
    token = _WEEKLY.set(True)
    try:
        hist = _inflow_history(CASE, "tt", other, own, {701, 702, 703}, notes)
    finally:
        _WEEKLY.reset(token)
    # 701: flat own shape -> each week = the historical month.
    jan = _weeks_by_month(1991)[1]
    assert {round(hist[701][(1991, w)], 6) for w in jan} == {round(11.01, 6)}
    # 703 is not in the history: its own mean weekly shape every year.
    assert hist[703][(1990, 7)] == 7.0 and hist[703][(1992, 7)] == 7.0
    joined = " ".join(notes)
    assert "2/3 stations mapped by PSR code" in joined
    assert "701=EMBALSE" in joined and "NOT mapped: [703]" in joined
    # 702 is "Pasada" here but "Otra planta" in the history case.
    assert any("station 702 is PASADA here but OTRA PLANTA" in n for n in notes)
    assert "station 703" in caplog.text


def test_history_years_and_missing_file(tmp_path: Path) -> None:
    other = _other_case(tmp_path, [701], range(1980, 1990))
    assert _history_years(other) == 10
    with pytest.raises(FileNotFoundError, match="hinflw"):
        _history_years(tmp_path)


def test_load_replays_the_other_history(tmp_path: Path) -> None:
    other = _other_case(tmp_path, [701, 702, 703], range(1990, 2000))
    case = load_sddp_block_case(CASE, inflow_history_from=other)
    # ANO COND. INIC. HIDRO 2001 -> the 10 years 1990-1999 (all of them).
    assert len(case.scenarios) == 10 and case.hydro_years == list(range(1990, 2000))
    # Monthly study: stage 1 (2030-03) of scenario 1 = history (1990, 3).
    assert case.inflows[701][0][0] == pytest.approx(13.0)
    assert case.inflows[702][9][1] == pytest.approx(24.09)
    three = load_sddp_block_case(CASE, inflow_history_from=other, num_scenarios=3)
    assert three.hydro_years == [1997, 1998, 1999]
    assert any(
        "inflow history from upme/hinflw.dat (1990-1999)" in n for n in three.skipped
    )


def test_load_without_hinflw_in_study(tmp_path: Path) -> None:
    study = tmp_path / "study"
    shutil.copytree(CASE, study)
    (study / "hinflw.dat").unlink()
    other = _other_case(tmp_path, [701, 702, 703], range(1995, 2000))
    case = load_sddp_block_case(study, inflow_history_from=other)
    # 703 belongs to 9103, never built: not modelled.
    assert len(case.scenarios) == 5 and set(case.inflows) == {701, 702}
