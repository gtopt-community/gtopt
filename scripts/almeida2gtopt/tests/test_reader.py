# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of :mod:`almeida2gtopt.reader`."""

from __future__ import annotations

import logging
from pathlib import Path

import pytest

from almeida2gtopt.reader import (
    AlmeidaFormatError,
    Plant,
    ascii_name,
    parse_period,
    parse_plant_names,
    read_inflows,
    read_system,
    read_text,
)

from .conftest import SYSTEM_HM3H, SYSTEM_M3S, SYSTEM_TWO_TABLE, inflow_text


def _write(tmp_path: Path, name: str, text: str) -> Path:
    path = tmp_path / name
    path.write_bytes(text.encode("latin-1"))
    return path


def test_read_system_m3s(toy_dir: Path) -> None:
    sysm = read_system(toy_dir / "TOY2.txt")
    assert sysm.name == "TOY2"
    assert sysm.qmax_unit == "m3s"
    assert [p.name for p in sysm.plants] == ["Upper_Dam", "Sao_Lower"]
    up, low = sysm.plants
    assert up.downstream == 2
    assert low.downstream is None  # ito = nh + 1 -> leaves the system
    assert up.qmax == pytest.approx(100.0)
    assert up.has_storage and not low.has_storage
    assert sysm.pd == pytest.approx(80.0)
    assert sysm.c1 == pytest.approx(0.748)
    assert len(sysm.factors) == 12
    assert sysm.upstream(2) == [1]
    assert sysm.plant(2) is low
    with pytest.raises(KeyError):
        sysm.plant(9)
    assert not sysm.notes


def test_plant_head_and_factor() -> None:
    p = Plant(1, "p", 0, 10, 10, 100.0, 1.0, 90.0, 0.5, 0.01, 0, 10, None, 5)
    assert p.head(10, 4) == pytest.approx(100 + 10 - 90 - 2)
    assert p.production_factor(10, 4) == pytest.approx(0.18)
    assert p.production_factor(0, 100) == 0.0  # negative head clamps to 0


def test_read_system_hm3h_and_nh_mismatch(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    path = _write(tmp_path, "TOYH.txt", SYSTEM_HM3H)
    with caplog.at_level(logging.WARNING):
        sysm = read_system(path)
    assert sysm.qmax_unit == "hm3h"
    assert sysm.plants[0].qmax == pytest.approx(100.0)
    assert sysm.plants[1].qmax == pytest.approx(150.0)
    assert sysm.declared_nh == 7
    assert any("nh=7" in n for n in sysm.notes)
    assert "nh=7" in caplog.text


def test_read_system_explicit_unit(tmp_path: Path) -> None:
    path = _write(tmp_path, "TOYH.txt", SYSTEM_HM3H)
    sysm = read_system(path, qmax_unit="m3s", name="forced")
    assert sysm.name == "forced"
    assert sysm.plants[0].qmax == pytest.approx(0.36)
    with pytest.raises(ValueError, match="qmax_unit"):
        read_system(path, qmax_unit="l/s")


def test_read_system_two_tables(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    path = _write(tmp_path, "TOYB.txt", SYSTEM_TWO_TABLE)
    with caplog.at_level(logging.WARNING):
        sysm = read_system(path)
    assert "decimal point missing" in caplog.text
    up, low = sysm.plants
    assert up.cq1 == pytest.approx(0.01)
    assert up.v0 == up.vmax  # not in the file
    assert up.qmin == 0.0
    assert low.cq1 == pytest.approx(0.02)
    assert [p.name for p in sysm.plants] == ["Upper_Dam", "Lower_1"]
    assert any("two-table" in n for n in sysm.notes)
    assert sysm.qmax_unit == "hm3h"


def test_negative_slope_and_head_notes(tmp_path: Path) -> None:
    text = SYSTEM_M3S.replace("500.0  0.02  480.0", "460.0  -0.001  480.0")
    sysm = read_system(_write(tmp_path, "NEG.txt", text))
    joined = " ".join(sysm.notes)
    assert "negative" in joined
    assert "net head at vol_min" in joined


@pytest.mark.parametrize(
    ("text", "message"),
    [
        (SYSTEM_M3S.replace("c_1=0.748;", ""), "c_1"),
        (SYSTEM_M3S.replace("factors=[", "fac=["), "factors"),
        (
            SYSTEM_M3S.replace(
                "factors=[0.88 0.83 0.82 0.84 0.91 0.90 0.88 0.88 0.92 1 0.96 0.90]",
                "factors=[]",
            ),
            "empty",
        ),
        (
            SYSTEM_M3S.replace("1  100  1100  1100", "1  100  1100").replace(
                "2  200   200   200", "2  200   200"
            ),
            "plant row",
        ),
        (SYSTEM_M3S.replace("2  200   200   200  400.0", "3  200   200   200  400.0"), "positions"),
        (SYSTEM_M3S.replace("0  150  2 3  50", "0  150  2 1  50"), "loop"),
    ],
)  # fmt: skip
def test_read_system_errors(tmp_path: Path, text: str, message: str) -> None:
    with pytest.raises(AlmeidaFormatError, match=message):
        read_system(_write(tmp_path, "BAD.txt", text))


def test_read_system_no_table(tmp_path: Path) -> None:
    text = "\n".join(
        line for line in SYSTEM_M3S.splitlines() if not line[:2].strip().isdigit()
    )
    with pytest.raises(AlmeidaFormatError, match="no plant table"):
        read_system(_write(tmp_path, "EMPTY.txt", text))


def test_two_table_missing_head_row(tmp_path: Path) -> None:
    text = SYSTEM_TWO_TABLE.replace("    2  400.0   0.00      370.0   2.0e-02 ];", "];")
    with pytest.raises(AlmeidaFormatError, match="no cv0"):
        read_system(_write(tmp_path, "B.txt", text))


def test_duplicate_and_missing_names(tmp_path: Path) -> None:
    text = SYSTEM_M3S.replace("(1) Upper Dam, (2) São Lower", "(1) Twin, (2) Twin")
    assert [p.name for p in read_system(_write(tmp_path, "D.txt", text)).plants] == [
        "Twin",
        "Twin_2",
    ]
    text = SYSTEM_M3S.replace("% hydro plants: (1) Upper Dam, (2) São Lower", "")
    assert [p.name for p in read_system(_write(tmp_path, "N.txt", text)).plants] == [
        "H1",
        "H2",
    ]


def test_parse_plant_names_styles() -> None:
    assert parse_plant_names("(1) A b, (2) C") == {1: "A b", 2: "C"}
    assert parse_plant_names("Nova Ponte (1), Miranda (2)") == {
        1: "Nova Ponte",
        2: "Miranda",
    }
    assert parse_plant_names("1.Furnas. 2. M Moraes. 21 Capivara.") == {
        1: "Furnas",
        2: "M Moraes",
        21: "Capivara",
    }
    assert not parse_plant_names("nothing here")


def test_ascii_name() -> None:
    assert ascii_name("Água Vermelha") == "Agua_Vermelha"
    assert ascii_name(" G.B. Munhoz ") == "G_B_Munhoz"


def test_read_text_encodings(tmp_path: Path) -> None:
    (tmp_path / "u.txt").write_text("São", encoding="utf-8")
    (tmp_path / "l.txt").write_bytes("São".encode("latin-1"))
    assert read_text(tmp_path / "u.txt") == "São"
    assert read_text(tmp_path / "l.txt") == "São"


@pytest.mark.parametrize(
    ("text", "expected"),
    [
        ("Period: from May/04 to April/23", (5, 2004)),
        ("period: from Dec./2008 to Feb./2024", (12, 2008)),
        ("from May/2004 to February-2024", (5, 2004)),
        ("de Fev-2010", (None, None)),
        ("from Fev-2010", (2, 2010)),
    ],
)
def test_parse_period(text: str, expected: tuple[int | None, int | None]) -> None:
    assert parse_period(text) == expected


def test_read_inflows(toy_dir: Path, caplog: pytest.LogCaptureFixture) -> None:
    with caplog.at_level(logging.WARNING):
        hist = read_inflows(toy_dir / "inflows_TOY2.txt")
    assert hist.num_plants == 2
    assert len(hist.rows) == 24  # the short last row is dropped
    assert hist.first_month == 5 and hist.first_year == 2004
    assert hist.names == ("Upper_Dam", "Lower")
    assert hist.column(0)[0] == pytest.approx(40.0)
    assert hist.notes and "dropped" in caplog.text


def test_read_inflows_errors_and_unnamed(tmp_path: Path) -> None:
    (tmp_path / "e.txt").write_text("% nothing\n", encoding="utf-8")
    with pytest.raises(AlmeidaFormatError):
        read_inflows(tmp_path / "e.txt")
    (tmp_path / "n.txt").write_text("1 2\n3 4\n", encoding="utf-8")
    hist = read_inflows(tmp_path / "n.txt")
    assert hist.first_month is None
    assert not hist.names
    assert not hist.notes
    (tmp_path / "x.txt").write_text(inflow_text(1, short_tail=False), encoding="utf-8")
    assert len(read_inflows(tmp_path / "x.txt").rows) == 12


def test_read_inflows_malformed_middle_row_raises(tmp_path: Path) -> None:
    """A short row in the middle would shift every later month."""
    (tmp_path / "m.txt").write_text("1 2\n3\n5 6\n7 8\n", encoding="utf-8")
    with pytest.raises(AlmeidaFormatError, match="inflow row 2 has 1 columns"):
        read_inflows(tmp_path / "m.txt")
    # the same short row as the last one is a truncated tail: dropped
    (tmp_path / "t.txt").write_text("1 2\n5 6\n7 8\n3\n", encoding="utf-8")
    hist = read_inflows(tmp_path / "t.txt")
    assert hist.rows == ((1.0, 2.0), (5.0, 6.0), (7.0, 8.0))
    assert hist.notes


@pytest.mark.parametrize("token", ["nan", "inf", "-Infinity", "NaN"])
def test_non_finite_numbers_rejected(tmp_path: Path, token: str) -> None:
    """[regresión] ``nan`` / ``inf`` parsed as floats and reached the LP
    (a NaN inflow, plant bound or load factor)."""
    (tmp_path / "i.txt").write_text(f"1 2\n3 {token}\n5 6\n", encoding="utf-8")
    with pytest.raises(AlmeidaFormatError, match=r"i\.txt:2: non-finite"):
        read_inflows(tmp_path / "i.txt")
    plant = SYSTEM_M3S.replace("450.0  0.02", f"{token}  0.02").replace(
        "500.0  0.02", f"{token}  0.02"
    )
    assert token in plant
    with pytest.raises(AlmeidaFormatError, match="non-finite"):
        read_system(_write(tmp_path, "P.txt", plant))
    factors = SYSTEM_M3S.replace("[0.88 0.83", f"[{token} 0.83")
    with pytest.raises(AlmeidaFormatError, match="factors: non-finite"):
        read_system(_write(tmp_path, "F.txt", factors))
