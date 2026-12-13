# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
""": the reserve checkers read result streams in every
output layout (``output_partition = per_scene`` / ``per_phase``, CSV and
Parquet), every scene and phase, never a prefix-matched or first shard."""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

_TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(_TOOLS))

# pylint: disable=wrong-import-position
import check_pcp_reserve_day1 as pcp
import check_reserve_market_ieee118 as rm
from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream

_FORMATS = ("csv", "parquet")


def _two_phases(out: Path, stem: str, layout: str, fmt: str) -> None:
    """Scene 1, phase 1 = blocks 1-2, phase 2 = blocks 3-4; uids 1, 2."""
    cells = {
        (1, phase): long_table(
            [
                (1, phase, block, uid, float(100 * uid + block))
                for block in (2 * phase - 1, 2 * phase)
                for uid in (1, 2)
            ]
        )
        for phase in (1, 2)
    }
    write_stream(out, stem, cells, layout=layout, fmt=fmt)


@pytest.mark.parametrize("fmt", _FORMATS)
@pytest.mark.parametrize("layout", LAYOUTS)
def test_reserve_market_long_values_every_phase(
    tmp_path: Path, layout: str, fmt: str
) -> None:
    _two_phases(tmp_path, "ReserveMarket/award_sol", layout, fmt)
    # A longer field with the same prefix must not be picked up.
    write_stream(
        tmp_path,
        "ReserveMarket/award_sol_extra",
        {(1, 1): long_table([(1, 1, 1, 9, -1.0)])},
        layout=layout,
        fmt=fmt,
    )
    assert rm.has_output(tmp_path, "award_sol")
    assert not rm.has_output(tmp_path, "payment_sol")
    values = rm.long_values(tmp_path, "award_sol")
    assert values == {
        (block, uid): float(100 * uid + block)
        for block in (1, 2, 3, 4)
        for uid in (1, 2)
    }
    assert rm.long_values(tmp_path, "payment_sol") == {}


@pytest.mark.parametrize("fmt", _FORMATS)
@pytest.mark.parametrize("layout", LAYOUTS)
def test_pcp_read_table_every_layout(tmp_path: Path, layout: str, fmt: str) -> None:
    _two_phases(tmp_path, "Bus/balance_dual", layout, fmt)
    rows = pcp._read_table(tmp_path, "Bus", "balance_dual")  # pylint: disable=protected-access
    got = sorted((r["block"], r["uid"], r["value"]) for r in rows)
    assert got == sorted(
        (float(b), float(u), float(100 * u + b)) for b in (1, 2, 3, 4) for u in (1, 2)
    )


def test_pcp_read_table_missing(tmp_path: Path) -> None:
    with pytest.raises(FileNotFoundError):
        pcp._read_table(tmp_path, "Bus", "balance_dual")  # pylint: disable=protected-access


def test_pcp_read_table_wide_legacy(tmp_path: Path) -> None:
    cls = tmp_path / "ReserveZone"
    cls.mkdir()
    (cls / "urequirement_sol.csv").write_text(
        "scenario,stage,block,uid:3\n1,1,1,190.5\n1,1,2,\n", encoding="utf-8"
    )
    rows = pcp._read_table(tmp_path, "ReserveZone", "urequirement_sol")  # pylint: disable=protected-access
    assert rows == [{"block": 1.0, "uid": 3.0, "value": 190.5}]
