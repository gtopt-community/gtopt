# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Integer columns of the rewritten input Parquets are int32 (gtopt file
policy), whatever width the base case's file had."""

from __future__ import annotations

from pathlib import Path
from typing import cast

import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from gtopt_daily import pmin_check
from gtopt_daily.resample import Resampler, resample_file


def _write(path: Path, int_type: pa.DataType) -> None:
    table = pa.table(
        {
            "stage": pa.array([1, 1, 2], int_type),
            "block": pa.array([1, 2, 3], int_type),
            "uid": pa.array([7, 7, 7], int_type),
            "value": pa.array([1.0, 2.0, 3.0]),
        }
    )
    pq.write_table(table, path)


@pytest.mark.parametrize(
    "int_type", [pa.int8(), pa.int16(), pa.int64(), pa.uint32()], ids=str
)
def test_write_like_narrows_to_int32(tmp_path: Path, int_type: pa.DataType) -> None:
    """``_write_like`` keeps the base file's columns but writes int32."""
    path = tmp_path / "pmin.parquet"
    _write(path, int_type)
    df = pq.read_table(path).to_pandas()
    pmin_check._write_like(path, df)  # pylint: disable=protected-access
    schema = pq.read_schema(path)
    for col in ("stage", "block", "uid"):
        assert schema.field(col).type == pa.int32(), col
    assert schema.field("value").type == pa.float64()
    pd.testing.assert_frame_equal(
        pq.read_table(path).to_pandas(), df, check_dtype=False
    )


def test_resample_passthrough_narrows_to_int32(tmp_path: Path) -> None:
    """A table without a stage axis is copied through, as int32."""
    src = tmp_path / "src.parquet"
    pq.write_table(
        pa.table({"uid": pa.array([3, 4], pa.int64()), "value": [1.0, 2.0]}), src
    )
    dst = tmp_path / "out" / "dst.parquet"
    # resample_frame returns a stage-less frame unchanged: no Resampler use.
    n = resample_file(src, dst, cast(Resampler, None))
    assert n == 2
    schema = pq.read_schema(dst)
    assert schema.field("uid").type == pa.int32()
    assert pq.read_table(dst).column("uid").to_pylist() == [3, 4]
