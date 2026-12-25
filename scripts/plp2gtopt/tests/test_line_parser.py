#!/usr/bin/env python3
# -*- coding: utf-8 -*-

"""Unit tests for LineParser class.

Tests include:
- Parsing valid line files
- Line data structure validation
- Bus-based line queries
- Voltage extraction from names
- Operational status parsing
- Error handling cases
"""

from pathlib import Path
import pytest

from ..base_parser import fortran_logical
from ..line_parser import LineParser
from ..manli_parser import ManliParser
from .conftest import get_example_file


@pytest.fixture
def sample_line_parser() -> LineParser:
    """Fixture providing initialized LineParser with sample data."""
    test_file = get_example_file("plpcnfli.dat")
    parser = LineParser(test_file)
    parser.parse()
    return parser


@pytest.fixture
def empty_file(tmp_path: Path) -> Path:
    """Fixture providing path to empty test file."""
    empty_path = tmp_path / "empty.dat"
    empty_path.touch()
    return empty_path


def test_parser_initialization():
    """Test LineParser initialization."""
    test_path = "test.dat"
    parser = LineParser(test_path)
    assert parser.file_path == Path(test_path)
    assert not parser.lines  # Use public method instead of accessing _data
    assert parser.num_lines == 0


def test_parse_sample_file(sample_line_parser):  # pylint: disable=redefined-outer-name
    """Test parsing of the sample line file."""
    parser = sample_line_parser

    # Verify basic structure
    assert parser.num_lines == 10
    lines = parser.lines
    assert len(lines) == 10
    assert all(isinstance(line, dict) for line in lines)


def test_line_data_structure(
    sample_line_parser,
):  # pylint: disable=redefined-outer-name
    """Test line data structure validation."""
    line = sample_line_parser.get_line_by_name("Andes220->Oeste220")
    assert line is not None

    required_fields = {
        "number": int,
        "name": str,
        "operational": int,
        "bus_a": int,
        "bus_b": int,
        "voltage": float,
        "r": float,
        "x": float,
        "tmax_ab": float,
        "tmax_ba": float,
        "mod_perdidas": bool,
        "num_sections": int,
    }

    for field, field_type in required_fields.items():
        assert field in line
        assert isinstance(line[field], field_type), f"Field {field} has wrong type"


def test_parse_empty_file(empty_file):  # pylint: disable=redefined-outer-name
    """Test handling of empty input file."""
    parser = LineParser(empty_file)
    with pytest.raises(ValueError, match="File is empty"):
        parser.parse()


def test_parse_nonexistent_file():
    """Test handling of non-existent input file."""
    parser = LineParser("nonexistent.dat")
    with pytest.raises(FileNotFoundError):
        parser.parse()


def test_operational_status(sample_line_parser):  # pylint: disable=redefined-outer-name
    """Test operational status parsing."""
    lines = sample_line_parser.lines
    for line in lines:
        assert "operational" in line
        assert isinstance(line["operational"], int)


@pytest.mark.parametrize(
    ("token", "expected"),
    [
        ("T", True),
        ("t", True),
        (".T.", True),
        (".true.", True),
        ("True", True),
        ("F", False),
        (".F.", False),
        ("f", False),
        (".false.", False),
    ],
)
def test_lin_dc_fortran_logical(tmp_path: Path, token: str, expected: bool) -> None:
    """LinDC / Operativa / Mod.Perd. follow Fortran LOGICAL list input.

    ``leecnfli.f`` reads them with ``READ(line, *)``: ``.T.`` and ``t``
    are true there, so a ``LinDC = .T.`` branch is an HVDC line in PLP
    (``genpdlin.f`` / ``genpdang.f``: zero KVL coefficients).
    """
    path = tmp_path / "plpcnfli.dat"
    path.write_text(
        "# header\n"
        f"    1   {token}   'M'   1000.d0\n"
        "# Caracteristicas\n"
        "# Nombre FMaxAB FMaxBA BarraA BarraB V R X ModPerd NTramos Operativa LinDC\n"
        f"'A->B'  100.0  90.0  1  2  220.0  1.0  10.0  {token}  3  {token}  {token}\n",
        encoding="utf-8",
    )
    parser = LineParser(path)
    parser.parse()
    assert len(parser.lines) == 1
    line = parser.lines[0]
    assert line["hvdc"] is expected
    assert line["operational"] == int(expected)
    assert line["mod_perdidas"] is expected
    assert parser.loss_modeling_enabled is expected


@pytest.mark.parametrize(
    ("token", "expected"),
    [
        ("T", True),
        ("t", True),
        (".T.", True),
        (".TRUE.", True),
        ("'T'", True),
        ("T\r", True),
        ("F", False),
        (".f.", False),
        ("'F'", False),
        ("", False),
    ],
)
def test_fortran_logical(token: str, expected: bool) -> None:
    """The shared reader of every PLP LOGICAL field (plpcnfli, plpmanli,
    plpcnfce Hid_Indep / EmbCFUE)."""
    assert fortran_logical(token) is expected


def test_manli_operativa_fortran_logical(tmp_path: Path) -> None:
    """plpmanli.dat Operativa: ``.T.`` / ``t`` are in service."""
    path = tmp_path / "plpmanli.dat"
    path.write_text(
        "# header\n 1\n'A->B'\n 3\n"
        " 001  50.0  50.0  .T.\n 002  0.0  0.0  .F.\n 003  60.0  60.0  t\n",
        encoding="utf-8",
    )
    parser = ManliParser(path)
    parser.parse()
    assert parser.manlis[0]["operational"].tolist() == [1, 0, 1]
