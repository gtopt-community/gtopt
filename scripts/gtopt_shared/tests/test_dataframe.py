# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for :mod:`gtopt_shared.dataframe`."""

from __future__ import annotations

from pathlib import Path

import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from gtopt_shared.dataframe import (
    INDEX_COLS,
    INT32_MAX,
    INT32_MIN,
    column_to_uid,
    int32_columns,
    int32_table,
    to_long_layout,
    to_wide_layout,
    write_parquet,
)


@pytest.mark.parametrize(
    "col,expected",
    [
        ("uid:1", 1),
        ("uid:42", 42),
        ("g_pmax:7", 7),
        ("hydro:99", 99),
        ("uid:", None),
        ("uid:abc", None),
        ("no_colon", None),
        ("scenario", None),
    ],
)
def test_column_to_uid_parses_each_recognised_shape(
    col: str, expected: int | None
) -> None:
    """``uid:N`` / ``<name>:N`` parse; everything else returns ``None``."""
    assert column_to_uid(col) == expected


def test_index_cols_is_the_canonical_triple() -> None:
    """``INDEX_COLS`` exposes the (scenario, stage, block) triple gtopt expects."""
    assert INDEX_COLS == ("scenario", "stage", "block")


def test_to_long_layout_pivots_wide_field_table() -> None:
    """Wide ``[scenario, stage, block, uid:1, uid:2]`` → long ``[..., uid, value]``."""
    wide = pd.DataFrame(
        {
            "scenario": [1, 1, 1, 1],
            "stage": [1, 1, 2, 2],
            "block": [1, 2, 1, 2],
            "uid:1": [10.0, 11.0, 12.0, 13.0],
            "uid:2": [20.0, 21.0, 22.0, 23.0],
        }
    )
    long_df = to_long_layout(wide)
    assert long_df is not None
    assert list(long_df.columns) == ["scenario", "stage", "block", "uid", "value"]
    assert len(long_df) == 8  # 4 rows × 2 value cols
    # Round-trip via pivot → wide → equals input.
    wide_again = long_df.pivot_table(
        index=["scenario", "stage", "block"],
        columns="uid",
        values="value",
    ).reset_index()
    wide_again.columns.name = None
    wide_again = wide_again.rename(columns={1: "uid:1", 2: "uid:2"})
    pd.testing.assert_frame_equal(
        wide_again.reset_index(drop=True),
        wide.reset_index(drop=True),
        check_dtype=False,
    )


def test_to_long_layout_preserves_int32_dtypes() -> None:
    """Index cols + uid land as int32 (gtopt long-layout convention)."""
    wide = pd.DataFrame(
        {
            "scenario": [1, 1],
            "stage": [1, 1],
            "block": [1, 2],
            "uid:7": [100.0, 200.0],
        }
    )
    long_df = to_long_layout(wide)
    assert long_df is not None
    for col in ("scenario", "stage", "block", "uid"):
        assert long_df[col].dtype == np.int32, f"{col} dtype is {long_df[col].dtype}"


def test_to_long_layout_returns_none_for_structural_table() -> None:
    """A block / stage definition table (no ``uid:N`` cols) → ``None``."""
    blocks = pd.DataFrame(
        {"uid": [1, 2, 3], "first_block": [0, 1, 2], "count_block": [1, 1, 1]}
    )
    assert to_long_layout(blocks) is None


def test_to_long_layout_returns_none_for_empty_or_none() -> None:
    """Empty DataFrame or ``None`` → ``None`` (writer skips the file)."""
    assert to_long_layout(None) is None  # type: ignore[arg-type]
    assert to_long_layout(pd.DataFrame()) is None


def test_to_long_layout_rejects_mixed_recognised_and_unrecognised_cols() -> None:
    """If any value column doesn't parse as ``<name>:N``, the table is rejected."""
    wide = pd.DataFrame(
        {
            "scenario": [1, 1],
            "stage": [1, 1],
            "block": [1, 2],
            "uid:1": [10.0, 11.0],
            "comment": ["a", "b"],
        }
    )
    assert to_long_layout(wide) is None


def test_to_wide_layout_round_trips_to_long() -> None:
    """``to_wide_layout(to_long_layout(wide))`` reconstructs the wide table."""
    wide = pd.DataFrame(
        {
            "stage": [1, 1, 2, 2],
            "block": [1, 2, 1, 2],
            "uid:1": [10.0, 11.0, 12.0, 13.0],
            "uid:2": [20.0, 21.0, 22.0, 23.0],
        }
    )
    long_df = to_long_layout(wide)
    assert long_df is not None
    wide_again = to_wide_layout(long_df)
    assert wide_again is not None
    assert set(wide_again.columns) == {"stage", "block", "uid:1", "uid:2"}
    # Same cells (order-insensitive), regardless of column order.
    pd.testing.assert_frame_equal(
        wide_again[["stage", "block", "uid:1", "uid:2"]]
        .sort_values(["stage", "block"])
        .reset_index(drop=True),
        wide.sort_values(["stage", "block"]).reset_index(drop=True),
        check_dtype=False,
    )


def test_to_wide_layout_returns_none_for_non_long_tables() -> None:
    """Missing ``uid``/``value`` or index columns → ``None`` (pass-through)."""
    # Already wide (no uid/value pair).
    assert to_wide_layout(pd.DataFrame({"stage": [1], "uid:1": [3.0]})) is None
    # No index column among scenario/stage/block.
    assert to_wide_layout(pd.DataFrame({"uid": [1], "value": [2.0]})) is None
    # Empty / None.
    assert to_wide_layout(pd.DataFrame()) is None
    assert to_wide_layout(None) is None  # type: ignore[arg-type]


def test_plp2gtopt_re_export_shim_preserves_identity() -> None:
    """``plp2gtopt.base_writer`` re-exports the same layout helpers."""
    # pylint: disable=import-outside-toplevel,protected-access
    import plp2gtopt.base_writer as legacy

    assert legacy.to_long_layout is to_long_layout
    assert legacy.to_wide_layout is to_wide_layout


# ── int32 file-integer policy ────────────────────────────────────────────


def test_int32_columns_casts_every_integer_width() -> None:
    """Every numpy / nullable integer column becomes int32; others stay."""
    df = pd.DataFrame(
        {
            "scenario": np.array([1, 2], dtype=np.int8),
            "stage": np.array([1, 2], dtype=np.int16),
            "block": np.array([1, 2], dtype=np.int64),
            "uid": np.array([7, 9], dtype=np.uint32),
            "big": np.array([3, 4], dtype=np.uint64),
            "opt": pd.array([1, None], dtype="Int64"),
            "value": [1.5, 2.5],
            "flag": [True, False],
            "name": ["a", "b"],
        }
    )
    out = int32_columns(df)
    for col in ("scenario", "stage", "block", "uid", "big"):
        assert out[col].dtype == np.int32, col
        assert out[col].tolist() == df[col].tolist(), col
    assert out["opt"].dtype == pd.Int32Dtype()
    assert out["opt"].isna().tolist() == [False, True]
    assert out["opt"].iloc[0] == 1
    assert out["value"].dtype == np.float64
    assert out["flag"].dtype == bool
    assert out["name"].tolist() == ["a", "b"]


def test_int32_columns_keeps_out_of_range_and_no_copy() -> None:
    """Out-of-range columns are left for gtopt's range check; an all-int32
    frame is returned as is."""
    df = pd.DataFrame(
        {"uid": np.array([1, INT32_MAX + 1], np.int64), "x": np.int32([1, 2])}
    )
    out = int32_columns(df)
    assert out["uid"].dtype == np.int64
    assert out["x"].dtype == np.int32
    assert out is df
    neg = pd.DataFrame({"uid": np.array([INT32_MIN - 1], np.int64)})
    assert int32_columns(neg)["uid"].dtype == np.int64
    empty = pd.DataFrame({"uid": pd.Series([], dtype="int64")})
    assert int32_columns(empty)["uid"].dtype == np.int32


def test_int32_table_casts_integer_fields() -> None:
    """Arrow integer fields of any width become int32 when they fit."""
    table = pa.table(
        {
            "scenario": pa.array([1, None], pa.int64()),
            "uid": pa.array([3, 4], pa.uint8()),
            "same": pa.array([5, 6], pa.int32()),
            "big": pa.array([0, INT32_MAX + 1], pa.int64()),
            "value": pa.array([1.0, 2.0]),
        }
    )
    out = int32_table(table)
    assert out.schema.field("scenario").type == pa.int32()
    assert out.schema.field("uid").type == pa.int32()
    assert out.schema.field("same").type == pa.int32()
    assert out.schema.field("big").type == pa.int64()
    assert out.schema.field("value").type == pa.float64()
    assert out.column("scenario").to_pylist() == [1, None]
    assert out.column("uid").to_pylist() == [3, 4]
    nulls = pa.table({"x": pa.array([None, None], pa.int64())})
    assert int32_table(nulls).schema.field("x").type == pa.int32()


@pytest.mark.parametrize("int_type", ["int8", "int16", "int64", "uint32"])
def test_write_parquet_index_columns_are_int32(tmp_path: Path, int_type: str) -> None:
    """A long field table written by :func:`write_parquet` has int32 index
    columns whatever the in-memory width, and the same values."""
    df = pd.DataFrame(
        {
            "scenario": [1, 1, 2],
            "stage": [1, 2, 1],
            "block": [1, 2, 3],
            "uid": [10, 10, 20],
            "value": [0.5, 1.5, 2.5],
        }
    ).astype({c: int_type for c in ("scenario", "stage", "block", "uid")})
    path = tmp_path / "f.parquet"
    write_parquet(df, path, compression="zstd")
    schema = pq.read_schema(path)
    for col in ("scenario", "stage", "block", "uid"):
        assert schema.field(col).type == pa.int32(), col
    assert schema.field("value").type == pa.float64()
    back = pd.read_parquet(path)
    assert back["uid"].tolist() == [10, 10, 20]
    assert back["value"].tolist() == [0.5, 1.5, 2.5]


def test_structural_table_written_as_int32(tmp_path: Path) -> None:
    """A structural (non-field) table, e.g. a block-hour map built with
    pandas' default int64, lands as int32 too."""
    df = pd.DataFrame({"hour": [1, 2, 3], "stage": [1, 1, 1], "block": [1, 1, 2]})
    assert to_long_layout(df) is None
    path = tmp_path / "block_hour_map.parquet"
    write_parquet(df, path)
    schema = pq.read_schema(path)
    assert all(f.type == pa.int32() for f in schema)
