# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the LP-format reader."""

from __future__ import annotations

import gzip
import math
from pathlib import Path

import pytest

from gtopt_lp_parity import LpFormatError, parse_lp_text, read_lp

from .conftest import PLP_LP


def _lp(rows: str = " c1: x + y >= 1", bounds: str = "", tail: str = "") -> str:
    text = f"Minimize\n obj: x + 2 y\nSubject To\n{rows}\n"
    if bounds:
        text += f"Bounds\n{bounds}\n"
    return text + tail + "End\n"


def test_reads_objective_rows_and_bounds(plp_lp: Path) -> None:
    model = read_lp(plp_lp)
    assert model.name == "LP_3_1"
    assert model.path == str(plp_lp)
    assert not model.maximize
    assert model.obj_name == "obj1"
    assert len(model.rows) == 17
    assert model.nnz == sum(len(row.terms) for row in model.rows)
    assert model.columns["g1_1"].obj == pytest.approx(10.0)
    assert model.columns["g1_1"].nnz == 3
    assert (model.columns["g1_1"].lb, model.columns["g1_1"].ub) == (0.0, 100.0)
    assert (model.columns["g3_1"].lb, model.columns["g3_1"].ub) == (0.0, 0.0)
    assert model.columns["th1_1"].lb == -math.inf
    assert model.columns["th1_1"].ub == math.inf
    assert (model.columns["zz9"].lb, model.columns["zz9"].ub) == (-math.inf, 4.0)
    # not in the Bounds section: the LP default [0, +inf)
    assert (model.columns["qv1_1"].lb, model.columns["qv1_1"].ub) == (0.0, math.inf)
    row = model.rows[1]
    assert (row.name, row.sense, row.rhs) == ("c2", "E", 40.0)
    assert row.terms == [("g2_1", 1.0), ("l1fp1_1", 0.99), ("l1fn1_1", -1.01)]
    assert model.rows[3].terms[-1] == ("qx1@1_1", 1.0)
    assert model.n_indicators == 0


def test_reads_gzip(tmp_path: Path) -> None:
    path = tmp_path / "plp.lp.gz"
    with gzip.open(path, "wt", encoding="utf-8") as stream:
        stream.write(PLP_LP)
    assert len(read_lp(path).rows) == 17


def test_senses_constants_and_unnamed_rows() -> None:
    rows = " x - y + 3 <= 5\n c2: 2 x =< 4\n c3: - - x => -1e1\n c4: x > 0\n c5: y < 2"
    model = parse_lp_text(_lp(rows))
    assert [row.sense for row in model.rows] == ["L", "L", "G", "G", "L"]
    assert model.rows[0].name == "_row1"
    assert model.rows[0].rhs == pytest.approx(2.0)  # constant moved to the RHS
    assert model.rows[2].terms == [("x", 1.0)]
    assert model.rows[2].rhs == pytest.approx(-10.0)


def test_objective_constant_maximize_and_quadratic() -> None:
    text = "Maximize\n 3 x + 4 - 1 + [ x ^ 2 ] / 2\nSubject To\n c1: x <= 1\nEnd\n"
    model = parse_lp_text(text)
    assert model.maximize
    assert model.quadratic
    assert model.obj_name == ""
    assert model.obj_constant == pytest.approx(3.0)
    assert model.columns["x"].obj == pytest.approx(3.0)


@pytest.mark.parametrize(
    ("line", "expected"),
    [
        ("x free", (-math.inf, math.inf)),
        ("x >= 2", (2.0, math.inf)),
        ("x <= 7", (0.0, 7.0)),
        ("x = 3", (3.0, 3.0)),
        ("-1 <= x <= 1", (-1.0, 1.0)),
        ("-inf <= x <= +infinity", (-math.inf, math.inf)),
        ("2 <= x", (2.0, math.inf)),
        ("5 >= x", (0.0, 5.0)),
        ("1.5e1 >= x >= .5", (0.5, 15.0)),
    ],
)
def test_bound_forms(line: str, expected: tuple[float, float]) -> None:
    col = parse_lp_text(_lp(bounds=f" {line}")).columns["x"]
    assert (col.lb, col.ub) == expected
    assert col.in_bounds


def test_integrality_sections() -> None:
    tail = (
        "General\n x + 0\nBinary\n y b\nSemi-continuous\n s\n"
        "SOS\n s1: S1:: x:1 y:2\n s2: S2:: x:1 y:2\n"
        "PWL\n p1: z = x 0.5 (0, 0) (1, 1) 2\n"
    )
    model = parse_lp_text(_lp(bounds=" y <= 5", tail=tail))
    assert model.generals == ["x"]
    assert model.binaries == ["y", "b"]
    assert model.semis == ["s"]
    assert model.sos_sets == 2
    assert model.pwl_terms == 1
    # a binary without explicit bounds is [0, 1]; explicit bounds are kept
    assert (model.columns["b"].lb, model.columns["b"].ub) == (0.0, 1.0)
    assert model.columns["y"].ub == 5.0


def test_indicator_and_lazy_rows() -> None:
    tail = "Lazy Constraints\n l1: x + y <= 9\n"
    model = parse_lp_text(_lp(" c1: b = 1 -> x + y >= 1\n c2: x = 1", tail=tail))
    assert model.rows[0].indicator
    assert "b" in model.columns  # the binary of the indicator is a column
    assert model.columns["b"].nnz == 0
    assert model.rows[0].terms == [("x", 1.0), ("y", 1.0)]
    assert not model.rows[1].indicator
    assert model.n_indicators == 1
    assert model.rows[2].name == "l1"


def test_comments_and_blank_lines_are_ignored() -> None:
    text = "\\ a comment\n\nmin\n obj: x \\ trailing\nst\n c1: x >= 1\n\nend\nignored"
    model = parse_lp_text(text)
    assert list(model.columns) == ["x"]
    assert model.name == ""


@pytest.mark.parametrize(
    ("text", "message"),
    [
        ("", "no objective section"),
        ("Subject To\n c1: x >= 1\nEnd\n", "no objective section"),
        ("hello\nMinimize\n x\nEnd\n", "text before the objective"),
        (_lp(" c1: x + y"), "sense"),
        (_lp(" c1: x\n c2: y >= 1"), "row c1: sense"),
        (_lp(" c1: x >= 1 +"), "after an operator"),
        (_lp(" c1: x + >= 1"), "after an operator"),
        (_lp(" c1: x <= y <= 2"), "ranged row"),
        (_lp(" c1: 1 <= x >= 0"), "ranged row"),
        (_lp(" c1: 1 = x = 1"), "ranged row"),
        (_lp(" c1: 1 <= x <= y"), "ranged row"),
        (_lp(" c1: [ x ^ 2 ] <= 1"), "unsupported operator"),
        (_lp(" c1: x >="), "number expected"),
        (_lp(" c1: 2 3 x >= 1"), "two numbers"),
        (_lp(" c1: 2 * x >= 1"), "unsupported operator"),
        (_lp(" c1: x + é >= 1"), "unexpected text"),
        (_lp(" c1: x >= 1 é"), "unexpected text"),
        ("Minimize\n obj: x >= 1\nEnd\n", "objective: unexpected token"),
        (_lp(bounds=" x y <= 1"), "exactly one variable"),
        (_lp(bounds=" 1 <= 2"), "exactly one variable"),
        (_lp(bounds=" x"), "no bound given"),
        (_lp(bounds=" <= x"), "number expected"),
        (_lp(bounds=" x <="), "number expected"),
        (_lp(bounds=" x inf"), "operator expected after"),
        (_lp(bounds=" x + 1"), "operator expected after"),
        (_lp(bounds=" x <= 1 2"), "malformed right bound"),
        (_lp(bounds=" 1 x <= 2"), "operator expected before"),
        (_lp(bounds=" 1 2 <= x"), "malformed left bound"),
    ],
)
def test_malformed_input(text: str, message: str) -> None:
    with pytest.raises(LpFormatError, match=message):
        parse_lp_text(text)


@pytest.mark.parametrize(
    ("row", "expected"),
    [
        ("-1 <= x + y <= 2", ("R", -1.0, 2.0)),
        ("2 >= x + y >= -1", ("R", -1.0, 2.0)),
        ("1 <= x + y + 3 <= 5", ("R", -2.0, 2.0)),  # the constant moves out
        ("-inf <= x + y <= 4", ("L", 4.0, None)),
        ("1 <= x + y <= 1e30", ("G", 1.0, None)),
        ("2 <= x + y <= 2", ("E", 2.0, None)),
        ("-infinity <= x + y <= +inf", ("R", -math.inf, math.inf)),
    ],
)
def test_ranged_rows(row: str, expected: tuple[str, float, float | None]) -> None:
    model = parse_lp_text(_lp(f" c1: {row}\n c2: x >= 0"))
    first = model.rows[0]
    assert (first.sense, first.rhs, first.rhs_upper) == expected
    assert first.terms == [("x", 1.0), ("y", 1.0)]
    assert model.rows[1].name == "c2"


@pytest.mark.parametrize(
    ("row", "terms", "sense", "rhs"),
    [
        ("x + y >= z", [("x", 1.0), ("y", 1.0), ("z", -1.0)], "G", 0.0),
        ("x <= 3 + y", [("x", 1.0), ("y", -1.0)], "L", 3.0),
        ("x >= 2 y - 1", [("x", 1.0), ("y", -2.0)], "G", -1.0),
        ("x - 4 = - y", [("x", 1.0), ("y", 1.0)], "E", 4.0),
        ("x >= x + 1", [], "G", 1.0),  # cancels: a row without columns
    ],
)
def test_variables_on_the_right_hand_side(
    row: str, terms: list[tuple[str, float]], sense: str, rhs: float
) -> None:
    model = parse_lp_text(_lp(f" c1: {row}"))
    assert model.rows[0].terms == terms
    assert (model.rows[0].sense, model.rows[0].rhs) == (sense, rhs)
    assert model.rows[0].rhs_upper is None


def test_unnamed_row_after_a_right_hand_side() -> None:
    # a statement without a label starts where an operand follows a
    # complete operand: at the next line after a number, anywhere after a name
    model = parse_lp_text(_lp(" x >= 1\n y <= 2\n x >= z\n y <= 3 4 x >= 5"))
    found = [(row.terms, row.sense, row.rhs) for row in model.rows]
    assert found == [
        ([("x", 1.0)], "G", 1.0),
        ([("y", 1.0)], "L", 2.0),
        ([("x", 1.0), ("z", -1.0)], "G", 0.0),
        ([("y", 1.0)], "L", 3.0),
        ([("x", 4.0)], "G", 5.0),
    ]


def test_duplicate_terms_merge_and_zero_coefficients_drop() -> None:
    model = parse_lp_text(_lp(" c1: x + x + 0 y - z + z >= 1"))
    assert model.rows[0].terms == [("x", 2.0)]
    assert model.nnz == 1
    assert model.columns["x"].nnz == 1
    # the columns exist, without a matrix nonzero
    assert (model.columns["y"].nnz, model.columns["z"].nnz) == (0, 0)


@pytest.mark.parametrize(
    ("line", "expected"),
    [
        ("0 <= x <= 1e+30", (0.0, math.inf)),
        ("0 <= x <= 1e20", (0.0, math.inf)),
        ("-1e20 <= x <= 5", (-math.inf, 5.0)),
        ("x >= -1e30", (-math.inf, math.inf)),
        ("0 <= x <= 9.9e19", (0.0, 9.9e19)),
    ],
)
def test_solver_infinity_in_bounds(line: str, expected: tuple[float, float]) -> None:
    col = parse_lp_text(_lp(bounds=f" {line}")).columns["x"]
    assert (col.lb, col.ub) == expected
