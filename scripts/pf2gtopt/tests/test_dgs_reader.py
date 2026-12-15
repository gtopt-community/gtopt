# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""DGS reader: csv parsing, encodings, versions, vectors, deleted rows."""

from __future__ import annotations

import lzma
from pathlib import Path

import pytest

from pf2gtopt.dgs_reader import (
    DgsFile,
    decode_bytes,
    parse_dgs_text,
    parse_header_cell,
    read_dgs,
    to_float,
)
from pf2gtopt.tests.dgs_builder import DgsBuilder, synthetic_case, write_synthetic


def test_shipped_fixture_matches_builder(synthetic_path: Path, tmp_path: Path) -> None:
    fresh = write_synthetic(tmp_path / "s.dgs")
    assert fresh.read_bytes() == synthetic_path.read_bytes()


def test_header_cells() -> None:
    assert parse_header_cell("loc_name(a:40)").name == "loc_name"
    assert parse_header_cell("loc_name(a:40)").kind == "a"
    col = parse_header_cell("R_c1:0:0(r)")
    assert (col.name, col.kind) == ("R_c1:0:0", "r")
    col = parse_header_cell("sUpLimPar")
    assert col.name == "sUpLimPar"


@pytest.mark.parametrize(
    ("text", "expected"),
    [
        ("1.5", 1.5),
        ("0,8", 0.8),
        ("", None),
        (None, None),
        ("abc", None),
        ("nan", None),
        (" -2 ", -2.0),
        ("1e3", 1000.0),
    ],
)
def test_to_float(text: str | None, expected: float | None) -> None:
    assert to_float(text) == expected


def test_to_float_default() -> None:
    assert to_float("", 3.0) == 3.0


def test_synthetic_parse(synthetic_dgs: DgsFile) -> None:
    dgs = synthetic_dgs
    assert dgs.version == "7.0"
    assert dgs.encoding == "cp1252"
    assert dgs.deleted_rows == 1
    assert dgs.get("999") is None
    assert dgs.banner["PowerFactory"] == "V24.0.2.0"
    assert dgs.banner["Project"] == "pf2gtopt synthetic test system"
    sub = dgs.get("11")
    assert sub is not None and sub.name == "S1; Norte"  # quoted ';'
    net = dgs.get("10")
    assert net is not None and net.name == "Grid Ñuble"
    assert dgs.class_of("101") == "ElmTerm"
    assert dgs.class_of("nope") is None
    assert dgs.get(None) is None
    # Matrix rows are data, not objects: duplicate first column is fine.
    assert dgs.duplicate_ids == 0
    assert len(dgs.objects("Matrix")) == 2
    assert dgs.objects("NoSuchClass") == []
    assert dgs.counts()["ElmTerm"] == 12
    assert sum(1 for _ in dgs.iter_objects()) == sum(dgs.counts().values())


def test_object_accessors(synthetic_dgs: DgsFile) -> None:
    dgs = synthetic_dgs
    tow = dgs.get("321")
    assert tow is not None
    assert tow.vector("plines") == ["403", "404"]
    typ = dgs.get("311")
    assert typ is not None
    assert typ.matrix_entry("X_c1", 1, 1) == pytest.approx(0.44)
    assert typ.matrix_entry("X_c1", 0, 1) is None
    lne = dgs.get("302")
    assert lne is not None and lne.real("sline") == pytest.approx(0.8)
    term = dgs.get("109")
    assert term is not None and term.out_of_service
    assert term.integer("missing", 7) == 7
    assert term.ref("cpZone") is None
    assert term.opt_real("vmin") is None
    assert not term.has("vmin")
    assert term.text("missing", "x") == "x"
    rep = dgs.get("101")
    assert rep is not None
    assert dgs.ancestor(rep, "ElmNet") is dgs.get("10")
    assert dgs.ancestor(rep, "ElmZone") is None
    assert dgs.ancestor(rep, "ElmNet", max_depth=1) is None


def test_vector_without_sizerow() -> None:
    text = "$$ElmX;ID(a:40);v:0(r);v:1(r)\n  1;3;4\n"
    obj = parse_dgs_text(text).objects("ElmX")[0]
    assert obj.vector("v") == ["3", "4"]
    assert obj.vector("w") == []


def test_duplicate_ids_and_short_rows(caplog: pytest.LogCaptureFixture) -> None:
    text = (
        "garbage before any section\n"
        "$$ElmX;ID(a:40);a(r);b(r)\n  1;3\n  1;5;6\n\n"
        "$$ElmX;ID(a:40);a(r);b(r)\n  2;7;8\n"
    )
    dgs = parse_dgs_text(text)
    assert dgs.duplicate_ids == 1
    assert [o.oid for o in dgs.objects("ElmX")] == ["1", "1", "2"]
    first = dgs.get("1")
    assert first is not None and first.text("b") == ""
    assert "duplicate" in caplog.text


def test_no_general_section() -> None:
    builder = DgsBuilder(version=None)
    builder.add("ElmX", ["ID(a:40)", "loc_name(a:40)"], [1, "x"])
    dgs = parse_dgs_text(builder.render())
    assert dgs.version is None


def test_decode_bytes() -> None:
    assert decode_bytes("ñ".encode())[1] == "utf-8-sig"
    assert decode_bytes("﻿a".encode())[0] == "a"
    assert decode_bytes("ñ€".encode("cp1252"))[1] == "cp1252"
    assert decode_bytes(b"\x81\x8d")[1] == "latin-1"


def test_read_compressed(tmp_path: Path) -> None:
    path = tmp_path / "case.dgs.xz"
    path.write_bytes(lzma.compress(synthetic_case().render().encode()))
    dgs = read_dgs(path)
    assert dgs.encoding == "utf-8-sig"
    assert dgs.counts()["ElmLne"] == 13


def test_read_not_dgs(tmp_path: Path) -> None:
    path = tmp_path / "x.dgs"
    path.write_text("hello;world\n")
    with pytest.raises(ValueError, match="no DGS class sections"):
        read_dgs(path)
