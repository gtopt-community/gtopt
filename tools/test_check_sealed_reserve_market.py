# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The sealed reserve-market check compares values, not the number of rows:
an output lists the cells at 0 (dense, the default) or leaves them out."""

from __future__ import annotations

import sys
from pathlib import Path

_TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(_TOOLS))

# pylint: disable=wrong-import-position,protected-access
import check_sealed_reserve_market as sealed

HEAD = "scenario,stage,block,uid,value\n"
GOLDEN = HEAD + "1,1,1,1,50\n1,1,2,1,40\n"


def _compare(tmp_path: Path, text: str) -> list[str]:
    out, golden = tmp_path / "out", tmp_path / "golden"
    for directory, content in ((out, text), (golden, GOLDEN)):
        (directory / "Generator").mkdir(parents=True)
        (directory / "Generator" / "generation_sol_s0_p0.csv").write_text(content)
    return sealed._compare_public(out, golden, plaintext=True)


def test_rows_at_zero_are_no_difference(tmp_path: Path) -> None:
    dense = HEAD + "1,1,1,1,50\n1,1,1,2,0\n1,1,2,1,40\n1,1,2,2,0.0\n"
    assert not _compare(tmp_path, dense)


def test_another_value_is_a_difference(tmp_path: Path) -> None:
    assert _compare(tmp_path, HEAD + "1,1,1,1,50\n1,1,2,1,39\n")


def test_a_row_of_the_golden_at_zero_is_a_difference(tmp_path: Path) -> None:
    assert _compare(tmp_path, HEAD + "1,1,1,1,50\n1,1,2,1,0\n")


def test_an_extra_row_with_a_value_is_a_difference(tmp_path: Path) -> None:
    assert _compare(tmp_path, GOLDEN + "1,1,2,2,5\n")
