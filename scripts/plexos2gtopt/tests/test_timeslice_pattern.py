# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS timeslice-pattern Data Files (synthetic, CEN-shaped fixtures)."""

from __future__ import annotations

from datetime import date, datetime
from pathlib import Path
from types import SimpleNamespace

import pytest

from plexos2gtopt._bess_reserve import _PairIndex, _UsageFiles, _with_energy_usage
from plexos2gtopt._timeslice_pattern import (
    PatternError,
    TimesliceCalendar,
    calendar_for,
    is_pattern_file,
    pattern_matcher,
    read_pattern_csv,
    timeslice_files,
)
from plexos2gtopt.entities import ReserveProvisionSpec
from plexos2gtopt.gtopt_writer import build_reserve_provision_array
from plexos2gtopt.tests.cov_parsers_kit import DbKit, bundle

START = date(2026, 5, 25)


def _w(path: Path, body: str) -> Path:
    path.write_text(body, encoding="utf-8")
    return path


def _calendar(tmp_path: Path) -> TimesliceCalendar:
    # Opens the day BEFORE the horizon: placed by date, not by row order.
    cal = TimesliceCalendar()
    cal.add_file(
        _w(
            tmp_path / "Res_Timeslice.csv",
            "YEAR,MONTH,DAY,LU_2,TR_2\n2026,5,24,0,-1\n2026,5,25,-1,0\n"
            "2026,5,26,0,1\nx,5,27,0,1\n",
        )
    )
    return cal


def test_long_file_day_types_date_aligned(tmp_path: Path) -> None:
    path = _w(
        tmp_path / "Res_Requirement.csv",
        'NAME,PATTERN,VALUE\nR,"LU_2,H1-12",10\nR,"LU_2,H13-24",20\n'
        'R,"TR_2,H1-24",30\nR,"TR_2,H5",35\nQ,"LU_2,H1-24",1\n',
    )
    out = read_pattern_csv(
        path, start=START, n_hours=48, calendar=_calendar(tmp_path), names={"R"}
    )
    assert set(out) == {"R"}
    assert out["R"][:13] == [10.0] * 12 + [20.0]  # 05-25 = LU_2 (row 2)
    assert out["R"][24:30] == [30.0] * 4 + [35.0, 30.0]  # 05-26 = TR_2


def test_wide_file_year_and_bands(tmp_path: Path) -> None:
    path = _w(
        tmp_path / "w.csv",
        "Year,Pattern,A,B\n2026,H1-12,1,x\n2026,H13-24,2,5\n2025,H1-24,9,9\n"
        "2027,H1-24,7,7\n",
    )
    out = read_pattern_csv(path, start=START, n_hours=24, names={"A"})
    assert out["A"] == [1.0] * 12 + [2.0] * 12  # 2026 rows beat 2025, not 2027
    # a previous-year file still holds (CEN PCP 2026-01-04 ships Year 2025)
    old = _w(tmp_path / "old.csv", "Year,Pattern,A\n2025,H1-24,4\n")
    assert read_pattern_csv(old, start=START, n_hours=2) == {"A": [4.0, 4.0]}
    # B has no 2026 value in hours 1-12 ('x'): the 2025 row (9) holds
    assert read_pattern_csv(path, start=START, n_hours=24)["B"][:13] == [9.0] * 12 + [
        5.0
    ]
    path2 = _w(tmp_path / "w2.csv", "Pattern,A\nH1-12,1\n")
    with pytest.raises(PatternError, match="no pattern row for 12 horizon hour"):
        read_pattern_csv(path2, start=START, n_hours=24)


def test_errors_and_helpers(tmp_path: Path) -> None:
    with pytest.raises(PatternError, match="unresolved timeslice pattern"):
        pattern_matcher("XX_9,H1", None)
    bad = _w(tmp_path / "b.csv", 'NAME,PATTERN,VALUE\nR,"XX_9,H1",1\n')
    with pytest.raises(PatternError, match=r"b\.csv: unresolved"):
        read_pattern_csv(bad, start=START, n_hours=1)
    long_f = _w(tmp_path / "l.csv", "NAME,YEAR,MONTH,DAY,PERIOD,VALUE\n")
    assert not is_pattern_file(long_f)
    with pytest.raises(PatternError, match="no PATTERN column"):
        read_pattern_csv(long_f, start=START, n_hours=1)
    with pytest.raises(PatternError, match="YEAR,MONTH,DAY"):
        TimesliceCalendar().add_file(_w(tmp_path / "t.csv", "A,B\n"))
    # calendar term (W = weekday, 2 = Monday) AND-ed with a named one
    cal = _calendar(tmp_path)
    m = pattern_matcher("LU_2,W2,H3", cal)
    assert m(datetime(2026, 5, 25), 3) and not m(datetime(2026, 5, 25), 4)
    assert not m(datetime(2026, 5, 26), 3)
    # blank pattern / empty pattern terms are skipped
    path = _w(tmp_path / "e.csv", 'Pattern,A\n,7\n"H1-24,",3\n')
    assert read_pattern_csv(path, start=START, n_hours=2) == {"A": [3.0, 3.0]}
    assert not timeslice_files(None)


def test_calendar_for_db_and_default(tmp_path: Path) -> None:
    k = DbKit()
    ts = k.obj("Timeslice", "LU_2")
    df = k.obj("Data File", "TS")
    dcoll = k.coll("System", "Data File", "Data Files")
    k.data(
        k.sys_mid("Data File", df), k.prop(dcoll, "Filename"), 0.0, text="x\\My_TS.csv"
    )
    k.sysprop("Timeslice", ts, "Include", 0.0, tags=[df])
    k.sysprop("Timeslice", ts, "Include", 0.0)  # untagged row: ignored
    assert timeslice_files(k.db) == ["My_TS.csv"]
    b = bundle(tmp_path, {"My_TS.csv": "YEAR,MONTH,DAY,LU_2\n2026,5,25,-1\n"})
    assert calendar_for(b, k.db).sources == ("My_TS.csv",)
    assert not calendar_for(b).sources  # default Res_Timeslice.csv absent
    assert not timeslice_files(DbKit().db)


def _usage_kit(tmp_path: Path, text: str | None) -> tuple[DbKit, object]:
    k = DbKit()
    k.db.horizon_start = datetime(2026, 5, 25)
    rid = k.obj("Reserve", "CPF_RS_BESS")
    con = k.obj("Constraint", "B_CF_LOAD_COMP")
    df = k.obj("Data File", "TX")
    dcoll = k.coll("System", "Data File", "Data Files")
    k.data(k.sys_mid("Data File", df), k.prop(dcoll, "Filename"), 0.0, text=text)
    mid = k.rel("Reserve", rid, "Constraint", con, coll_name="Constraints")
    pid = k.prop(
        k.coll("Reserve", "Constraint", "Constraints"), "Provision Coefficient"
    )
    k.data(mid, pid, 0.3, tags=[df])
    b = bundle(
        tmp_path,
        {
            "ReserveUsageTxCompensation.csv": (
                "Year,Pattern,CPF_RS_BESSB_CF_LOAD_COMP,OTHER\n"
                "2026,H1-12,0.4,1\n2026,H13-24,0.5,1\n"
            ),
            "Long.csv": "NAME,YEAR,MONTH,DAY,PERIOD,VALUE\n"
            "CPF_RS_BESSB_CF_LOAD_COMP,2026,5,25,1,0.2\n",
        },
        n_days=1,
    )
    b.horizon_start = START  # type: ignore[attr-defined]
    return k, b


def test_energy_usage_hourly_from_pattern_file(tmp_path: Path) -> None:
    k, b = _usage_kit(tmp_path, "Data\\ReserveUsageTxCompensation.csv")
    rp = ReserveProvisionSpec(
        generator_name="B_gen", name="provision_B__CPF_RS_BESS", urmax=10.0
    )
    idx = _PairIndex(k.db)
    files = _UsageFiles(k.db, b, 24, "file")  # type: ignore[arg-type]
    out = _with_energy_usage(rp, "B", idx, files)
    assert out.ur_energy_usage == (0.4,) * 12 + (0.5,) * 12
    # static: the t_data placeholder (0.3)
    static = _UsageFiles(k.db, b, 24, "static")  # type: ignore[arg-type]
    assert _with_energy_usage(rp, "B", idx, static).ur_energy_usage == pytest.approx(
        0.3
    )
    # off (the default): nothing is written
    off = _UsageFiles(k.db, b, 24, "off")  # type: ignore[arg-type]
    assert _with_energy_usage(rp, "B", idx, off) is rp
    # the writer averages the hourly coefficient per block
    entry = build_reserve_provision_array(
        (out,), block_layout=tuple((2 * i + 1, 2 * i + 2) for i in range(12))
    )[0]
    assert entry["ur_energy_usage"] == [[0.4] * 6 + [0.5] * 6]
    flat = build_reserve_provision_array((out,))[0]
    assert flat["ur_energy_usage"] == [list(out.ur_energy_usage)]
    with pytest.raises(ValueError, match="bess-energy-usage"):
        _UsageFiles(k.db, b, 24, "bad")  # type: ignore[arg-type]


def test_energy_usage_file_variants(tmp_path: Path) -> None:
    rp = ReserveProvisionSpec(
        generator_name="B_gen", name="provision_B__CPF_RS_BESS", urmax=10.0
    )
    k, b = _usage_kit(tmp_path, "Long.csv")  # dated long file, constant
    out = _with_energy_usage(rp, "B", _PairIndex(k.db), _UsageFiles(k.db, b, 3, "file"))  # type: ignore[arg-type]
    assert out.ur_energy_usage == pytest.approx(0.2)
    k, b = _usage_kit(tmp_path, "Missing.csv")
    with pytest.raises(PatternError, match="not in the bundle"):
        _with_energy_usage(rp, "B", _PairIndex(k.db), _UsageFiles(k.db, b, 3, "file"))  # type: ignore[arg-type]
    k, b = _usage_kit(tmp_path, "ReserveUsageTxCompensation.csv")
    other = ReserveProvisionSpec(
        generator_name="C_gen", name="provision_C__CPF_RS_BESS", urmax=10.0
    )
    idx = _PairIndex(k.db)
    assert _with_energy_usage(other, "C", idx, _UsageFiles(k.db, b, 3, "file")) is other  # type: ignore[arg-type]
    # no horizon start: the static value
    nostart = SimpleNamespace(has=b.has, csv=b.csv)
    out = _with_energy_usage(rp, "B", idx, _UsageFiles(k.db, nostart, 3, "file"))  # type: ignore[arg-type]
    assert out.ur_energy_usage == pytest.approx(0.3)
    # a tagged file without the provision's column is an error
    k.db.text_for_data[next(iter(k.db.text_for_data))] = (
        "ReserveUsageTxCompensation.csv"
    )
    lw = ReserveProvisionSpec(generator_name="B_gen", name="provision_B__CPF_LW_BESS")
    assert _with_energy_usage(lw, "B", idx, _UsageFiles(k.db, b, 3, "file")) is lw  # type: ignore[arg-type]


def test_resolver_pattern_file_needs_start(tmp_path: Path) -> None:
    from plexos2gtopt._rhs_period import (  # pylint: disable=import-outside-toplevel
        RhsPeriodResolver,
    )

    b = bundle(
        tmp_path,
        {"P.csv": 'NAME,PATTERN,VALUE\nR,"H1-24",1\n', "O.csv": "NAME,X\nR,1\n"},
    )
    res = RhsPeriodResolver(DbKit().db, b, set(), None, 24)
    assert not res._pattern_series("O.csv")  # pylint: disable=protected-access
    with pytest.raises(PatternError, match="horizon start"):
        res._pattern_series("P.csv")  # pylint: disable=protected-access
