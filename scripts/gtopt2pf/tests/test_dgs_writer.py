# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the DGS text writer (format, quoting, versions)."""

import math

import pytest

from gtopt2pf.dgs_writer import (
    Column,
    DgsDocument,
    format_cell,
    format_real,
    normalize_version,
)
from gtopt2pf.tests.dgs_parse import parse


def test_normalize_version():
    assert normalize_version(7) == "7.0"
    assert normalize_version("6") == "6.0"
    assert normalize_version(5.0) == "5.0"
    assert normalize_version(" 7.0 ") == "7.0"
    with pytest.raises(ValueError, match="unsupported DGS version"):
        normalize_version("4")


def test_column_header_and_kind():
    assert Column("uknom").header == "uknom(r)"
    assert Column("loc_name", "a", 80).header == "loc_name(a:80)"
    assert Column("cPhInfo", "a").header == "cPhInfo(a)"
    assert Column("fold_id", "p").header == "fold_id(p)"
    assert Column("ngnum", "i").header == "ngnum(i)"
    with pytest.raises(ValueError, match="unknown DGS type"):
        Column("x", "z")


def test_format_real_and_cells():
    assert format_real(0.0) == "0"
    assert format_real(-0.0) == "0"
    assert format_real(230) == "230"
    assert format_real(1 / 3) == "0.333333333333"
    assert format_real(1.5e-9) == "1.5e-09"
    with pytest.raises(ValueError, match="non-finite"):
        format_real(math.nan)
    with pytest.raises(ValueError, match="non-finite"):
        format_real(math.inf)
    assert format_cell(None, "r") == ""
    assert format_cell(True, "i") == "1"
    assert format_cell(2.9, "i") == "2"
    assert format_cell(12, "p") == "12"
    assert format_cell("B 1", "a") == "B 1"


def _doc(version="7.0"):
    doc = DgsDocument(version=version, banner=['name "x"; y'])
    doc.table(
        "ElmTerm",
        [Column("loc_name", "a", 80), Column("fold_id", "p"), Column("uknom")],
    )
    doc.table("ElmNet", [Column("loc_name", "a", 80), Column("frnom")])
    doc.table("ElmLod", [Column("loc_name", "a", 80)])  # stays empty
    doc.add("ElmNet", 1, loc_name="Grid", frnom=50)
    doc.add("ElmTerm", 2, loc_name="S1; Norte", fold_id=1, uknom=220)
    doc.add("ElmTerm", 3, loc_name='say "hi"', fold_id=1, uknom=None)
    return doc


def test_layout_v7():
    text = _doc().to_text()
    lines = text.split("\r\n")
    assert lines[0] == "*" * 80
    assert "* name 'x', y" in lines  # banner cannot break the comment
    assert "$$General;FID(a:40);Descr(a:40);Val(a:255)" in lines
    assert "  1;Version;7.0" in lines
    heads = [ln for ln in lines if ln.startswith("$$")]
    # General first, then alphabetical; empty classes are not written.
    assert heads[0].startswith("$$General")
    assert [h.split(";")[0] for h in heads[1:]] == ["$$ElmNet", "$$ElmTerm"]
    assert heads[2] == "$$ElmTerm;FID(a:40);OP(a:1);loc_name(a:80);fold_id(p);uknom(r)"
    assert '  2;C;"S1; Norte";1;220' in lines
    assert '  3;C;"say ""hi""";1;' in lines
    parsed = parse(text)
    assert parsed.version == "7.0"
    terms = parsed.by_name("ElmTerm")
    assert terms["S1; Norte"]["uknom"] == "220"
    assert terms['say "hi"']["uknom"] == ""


def test_layout_v5():
    text = _doc("5.0").to_text()
    assert "$$General;ID(a:40);Descr(a:40);Val(a:40)" in text
    assert "$$ElmNet;ID(a:40);loc_name(a:80);frnom(r)" in text
    assert "  1;Grid;50" in text
    assert parse(text).by_name("ElmNet")["Grid"]["ID"] == "1"


def test_counts_and_errors():
    doc = _doc()
    assert doc.counts() == {"ElmNet": 1, "ElmTerm": 2}
    with pytest.raises(KeyError, match="undeclared"):
        doc.add("ElmNet", 9, bogus=1)
    with pytest.raises(KeyError, match="not declared"):
        doc.add("ElmSym", 9, loc_name="G")
    with pytest.raises(ValueError, match="General"):
        doc.table("General", [])
    # Re-declaring a class returns the existing table.
    assert doc.table("ElmNet", []) is doc.tables["ElmNet"]
    with pytest.raises(ValueError, match="unsupported"):
        DgsDocument(version="8.0")


def test_save_bom_crlf(tmp_path):
    out = _doc().save(tmp_path / "sub" / "x.dgs")
    raw = out.read_bytes()
    assert raw.startswith(b"\xef\xbb\xbf")
    assert b"\r\n" in raw
    assert b"\n\n" not in raw.replace(b"\r\n", b"")
    plain = _doc().save(tmp_path / "y.dgs", encoding="cp1252").read_bytes()
    assert not plain.startswith(b"\xef\xbb\xbf")
