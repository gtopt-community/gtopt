# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""run_gtopt's result-table reader is layout-agnostic."""

from __future__ import annotations

from pathlib import Path

import pytest

from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream
from run_gtopt._runner import _read_result_table

CELLS = {
    (s, p): long_table([(s, p, p, 1, float(s * p))]) for s in (1, 2) for p in (1, 2, 3)
}


@pytest.mark.parametrize("layout", LAYOUTS)
@pytest.mark.parametrize(
    ("fmt", "codec"), [("parquet", None), ("csv", None), ("csv", "gzip")]
)
def test_read_result_table_layouts(
    tmp_path: Path, layout: str, fmt: str, codec: str | None
) -> None:
    write_stream(
        tmp_path, "Bus/balance_dual", CELLS, layout=layout, fmt=fmt, codec=codec
    )
    df = _read_result_table(tmp_path, "Bus/balance_dual")
    assert df is not None
    assert len(df) == 6
    assert df["value"].sum() == pytest.approx(18.0)
    assert sorted(set(df["phase"])) == [1, 2, 3]
    assert _read_result_table(tmp_path, "Bus/none") is None
