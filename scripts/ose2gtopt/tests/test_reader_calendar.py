# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Readers, dates, year ranges."""

from __future__ import annotations

from pathlib import Path

import pytest

from ose2gtopt.calendar import (
    Stage,
    build_stages,
    calendar_month,
    hydro_month,
    hydro_year,
    in_year_range,
    parse_date,
    week_inside,
    window_fraction,
)
from ose2gtopt.reader import concat_rows, flag, fold, get, num, read_table, values


def test_fold_num_flag() -> None:
    assert fold(" DemIndAñoIni ") == "demindanoini"
    assert num(" 3.5 ") == 3.5
    assert num("*") is None
    assert num("") is None
    assert num(None) is None
    assert num("abc") is None
    # float() parses these; a non-finite cell is data noise, not a value
    assert num("NaN") is None
    assert num("nan") is None
    assert num("inf") is None
    assert num("-inf") is None
    assert num("Infinity") is None
    assert flag("T") and not flag("F")
    assert flag(None, True) and flag("?", True)
    assert flag("1") and not flag("0")


def test_num_thousands_separators() -> None:
    """Regional number formats parse instead of silently reading None."""
    assert num("1.234,56") == pytest.approx(1234.56)  # CL: point = thousands
    assert num("1,234.56") == pytest.approx(1234.56)  # EN: comma = thousands
    assert num("-1.234,56") == pytest.approx(-1234.56)
    assert num("12,34") == pytest.approx(12.34)  # decimal comma
    assert num("0,75") == pytest.approx(0.75)
    assert num("1,234") == 1234.0  # comma thousands grouping
    assert num("-1,234") == -1234.0
    assert num("1,234,567") == 1234567.0
    assert num("3,5e2") == 350.0
    assert num("1.5") == 1.5  # lone point keeps its plain float meaning


def test_read_table_cp1252_bytes(tmp_path: Path) -> None:
    """Excel-Windows bytes 0x80-0x9F decode as cp1252, not Latin-1."""
    path = tmp_path / "cp1252.csv"
    path.write_bytes(b"Nom,Nota\nx,\x93cita\x94 \x80\n")
    assert read_table(path).rows == [{"nom": "x", "nota": "“cita” €"}]


def test_read_table_encodings_and_headers(tmp_path: Path) -> None:
    latin = tmp_path / "latin.csv"
    latin.write_bytes("A,DemAñoIni,A,,x\n1,2,3\n\n,,\n".encode("latin-1"))
    table = read_table(latin)
    assert table.columns == ["a", "demanoini", "a#1", "_col3", "x"]
    assert table.rows == [
        {"a": "1", "demanoini": "2", "a#1": "3", "_col3": "", "x": ""}
    ]
    assert table.has("DemAñoIni") and not table.has("zz")
    utf = tmp_path / "utf.csv"
    utf.write_text("﻿Nom,Año\nb,2\n", encoding="utf-8")
    assert read_table(utf).rows == [{"nom": "b", "ano": "2"}]
    empty = tmp_path / "empty.csv"
    empty.write_text("", encoding="utf-8")
    assert not read_table(empty).columns
    assert get({"x": " 1 "}, "Y", "X") == "1"
    assert get({}, "Y", default="d") == "d"
    assert values({"a": "1", "b": "*"}, ["a", "b"]) == [1.0, None]
    assert len(concat_rows([table, table])) == 2


@pytest.mark.parametrize(
    "header, expected",
    [
        ("Abr,May,Jun,Jul,Ago,Sep,Oct,Nov,Dic,Ene,Feb,Mar", "abr"),
        (
            "MesAbr,MesMay,MesJun,MesJul,MesAgo,MesSep,MesOct,MesNov,MesDic,MesEne,MesFeb,MesMar",
            "mesabr",
        ),
        (",".join(str(i) for i in range(1, 13)), "1"),
    ],
)
def test_month_columns(tmp_path: Path, header: str, expected: str) -> None:
    path = tmp_path / "m.csv"
    path.write_text(f"Nom,{header}\n", encoding="utf-8")
    cols = read_table(path).month_columns()
    assert cols is not None and cols[0] == expected and len(cols) == 12


def test_week_columns(tmp_path: Path) -> None:
    path = tmp_path / "w.csv"
    path.write_text("Nom," + ",".join(f"Sem{i:02d}" for i in range(1, 49)) + "\n")
    table = read_table(path)
    assert table.week_columns() is not None and table.month_columns() is None
    path.write_text("Nom,Sem01\n")
    assert read_table(path).week_columns() is None


def test_months_and_stages() -> None:
    assert calendar_month(0) == 4 and calendar_month(9) == 1
    assert hydro_month(4) == 0 and hydro_month(3) == 11
    assert hydro_year(2007, 2) == 2006 and hydro_year(2007, 4) == 2007
    stages = build_stages((2006, 10), (2008, 3))
    assert len(stages) == 18
    first, last = stages[0], stages[-1]
    assert (first.hy_label, first.hy_index, first.month_name, first.uid) == (
        2006,
        1,
        "oct",
        1,
    )
    assert (last.year, last.month, last.hy_index) == (2008, 3, 2)
    assert stages[4].hours == 28 * 24  # February 2007


def test_parse_date() -> None:
    spec = parse_date("MesOct-2008")
    assert spec is not None and (spec.hm, spec.week, spec.year) == (6, None, 2008)
    spec = parse_date("SemNov01-*")
    assert spec is not None and (spec.hm, spec.week, spec.year) == (7, 1, None)
    assert (
        parse_date("*") is None and parse_date(None) is None and parse_date(" ") is None
    )
    with pytest.raises(ValueError):
        parse_date("Mes13-2008")
    with pytest.raises(ValueError):
        parse_date("SemNov07-2008")


def _stage(year: int, month: int) -> Stage:
    return next(
        s
        for s in build_stages((2006, 4), (2010, 3))
        if (s.year, s.month) == (year, month)
    )


@pytest.mark.parametrize(
    "ini, fin, year, month, expected",
    [
        ("*", "*", 2007, 5, 1.0),
        ("MesOct-2007", "*", 2007, 9, 0.0),
        ("MesOct-2007", "*", 2007, 10, 1.0),
        ("*", "MesDic-2007", 2008, 1, 0.0),
        ("SemNov01-2007", "SemNov02-2007", 2007, 11, 0.5),
        ("SemOct03-*", "SemNov01-*", 2008, 10, 0.5),
        ("SemOct03-*", "SemNov01-*", 2008, 11, 0.25),
        ("SemNov01-*", "SemEne02-*", 2008, 1, 0.5),  # wraps over the year end
        ("SemNov01-*", "SemEne02-*", 2008, 3, 0.0),
        ("SemOct01-*", "SemOct04-2007", 2007, 10, 1.0),  # month window, years <= 2007
        ("SemOct01-*", "SemOct04-2007", 2008, 10, 0.0),
        ("SemFeb03-2008", "SemMar02-*", 2008, 2, 0.5),
        ("SemFeb03-2008", "SemMar02-*", 2007, 2, 0.0),
        ("SemMar01-*", "*", 2008, 2, 0.0),  # recurring start only
        ("SemMar01-*", "*", 2008, 3, 1.0),
        ("*", "SemMay02-*", 2008, 5, 0.5),  # recurring end only
    ],
)
def test_window_fraction(
    ini: str, fin: str, year: int, month: int, expected: float
) -> None:
    stage = _stage(year, month)
    assert window_fraction(stage, parse_date(ini), parse_date(fin)) == expected


def test_week_inside_open() -> None:
    assert week_inside(None, None, _stage(2007, 1), 1)


def test_in_year_range() -> None:
    stage = _stage(2007, 2)  # hydrological year 2006, index 1
    assert in_year_range(
        {"demindanofrlt": "F", "demindanoini": "2006", "demindanofin": "2006"},
        ("DemInd",),
        stage,
    )
    assert not in_year_range(
        {"demindanofrlt": "F", "demindanoini": "2007", "demindanofin": "*"},
        ("DemInd",),
        stage,
    )
    assert in_year_range(
        {"demindanofrlt": "T", "demindanoini": "1", "demindanofin": "1"},
        ("DemInd",),
        stage,
    )
    assert not in_year_range(
        {"demindanofrlt": "T", "demindanoini": "2", "demindanofin": "*"},
        ("DemInd",),
        stage,
    )
    assert not in_year_range(
        {"demindanofrlt": "T", "demindanoini": "*", "demindanofin": "0"},
        ("DemInd",),
        stage,
    )
    # no flag: small values are indexes, large ones labels
    assert in_year_range({"ianoini": "1", "ianofin": "2"}, ("", "Eta"), stage)
    assert not in_year_range(
        {"secanoini": "2005", "secanofin": "2005"}, ("Sec",), stage
    )
    # no year columns at all: always in range
    assert in_year_range({"x": "1"}, ("Afl",), stage)
