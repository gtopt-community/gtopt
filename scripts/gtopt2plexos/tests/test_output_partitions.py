# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt2plexos.read_output reads every output layout the same way."""

from __future__ import annotations

from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from gtopt2plexos.results import read_output
from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream

CELLS = {
    (s, p): long_table([(s, p, p, u, float(s + p + u)) for u in (3, 4)])
    for s in (1, 2)
    for p in (1, 2)
}


@pytest.mark.parametrize("layout", LAYOUTS)
@pytest.mark.parametrize("fmt", ["parquet", "csv"])
def test_read_output_partitions(tmp_path: Path, layout: str, fmt: str) -> None:
    write_stream(tmp_path, "Generator/generation_sol", CELLS, layout=layout, fmt=fmt)
    df = read_output(tmp_path, "Generator", "generation_sol")
    assert list(df.columns) == ["scenario", "stage", "block", "uid", "value"]
    assert len(df) == 8
    assert df["value"].sum() == pytest.approx(
        sum(s + p + u for s in (1, 2) for p in (1, 2) for u in (3, 4))
    )
    assert read_output(tmp_path, "Generator", "missing_sol").empty


def test_read_output_wide_legacy(tmp_path: Path) -> None:
    (tmp_path / "Generator").mkdir()
    wide = pa.table({"scenario": [1], "stage": [1], "block": [1], "uid:3": [2.5]})
    pq.write_table(wide, tmp_path / "Generator" / "generation_sol.parquet")
    df = read_output(tmp_path, "Generator", "generation_sol")
    assert df["uid"].tolist() == [3]
    assert df["value"].tolist() == [2.5]
