# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Utilities for reading gtopt FieldSched values from Parquet/CSV files.

gtopt input files follow this schema:

- **Index columns** (any subset of): ``scenario``, ``stage``, ``block``
- **Element columns**: named ``uid:<N>`` or by element name (e.g. ``d1``)

The :func:`read_file_sched` function resolves a FieldSched file reference
to actual numeric values for a given element and (scenario, block) pair.
"""

from collections.abc import Sequence
from pathlib import Path
from typing import Any

# Shared with the other preflight tools (re-exported for callers here).
from gtopt_shared.field_sched import (
    TABLE_EXTENSIONS_CSV,
    TABLE_EXTENSIONS_PARQUET,
    build_table_path,
    read_table_file,
)

__all__ = [
    "build_table_path",
    "long_block_totals",
    "resolve_file_sched_series",
    "resolve_file_sched_value",
    "try_read_table",
]


def try_read_table(
    base_path: str,
    preferred_format: str = "parquet",
) -> Any:
    """Try to read a table from Parquet or CSV with fallback.

    Parameters
    ----------
    base_path
        Path without extension (e.g. ``input/Demand/lmax``).
    preferred_format
        ``"parquet"`` or ``"csv"``.

    Returns
    -------
    pandas.DataFrame or None
        The loaded table, or None if no file found.
    """
    extensions = (
        TABLE_EXTENSIONS_PARQUET
        if preferred_format == "parquet"
        else TABLE_EXTENSIONS_CSV
    )

    for ext in extensions:
        fpath = Path(base_path + ext)
        if not fpath.exists():
            continue
        try:
            return _pivot_long_to_wide(read_table_file(fpath))
        except Exception:  # noqa: BLE001, S112  # pylint: disable=broad-exception-caught
            continue
    return None


def long_block_totals(
    base_path: str, block_uids: Sequence[int]
) -> tuple[list[float], int] | None:
    """Per-block totals of a large long-layout Parquet table.

    The value of every uid is averaged over its rows of the block when
    the table has a ``scenario`` column (summed otherwise), then added
    over the uids: the same numbers as the pivoted table, read batch by
    batch, so a table of tens of millions of rows is never pivoted.

    Returns ``(totals, number of uids with a value)``, or ``None`` when
    the plain ``.parquet`` file is missing or has another layout.
    """
    # pylint: disable=import-outside-toplevel
    import numpy as np
    import pyarrow.parquet as pq

    path = Path(base_path + ".parquet")
    if not path.exists() or len(block_uids) == 0:
        return None
    with pq.ParquetFile(path) as table:
        names = set(table.schema_arrow.names)
        if not {"block", "uid", "value"} <= names:
            return None
        blocks = np.unique(np.asarray(block_uids, dtype=np.int64))
        sums: dict[int, Any] = {}
        counts: dict[int, Any] = {}
        for batch in table.iter_batches(1 << 20, columns=["block", "uid", "value"]):
            batch = batch.filter(batch.column("value").is_valid())
            value = batch.column("value").to_numpy(zero_copy_only=False).astype(float)
            block = batch.column("block").to_numpy(zero_copy_only=False)
            uids, uid_at = np.unique(
                batch.column("uid").to_numpy(zero_copy_only=False), return_inverse=True
            )
            keep = ~np.isnan(value)
            row = np.searchsorted(blocks, block).clip(max=len(blocks) - 1)
            seen = np.zeros(len(uids), dtype=bool)
            seen[uid_at[keep]] = True
            keep &= blocks[row] == block
            cell = uid_at[keep] * len(blocks) + row[keep]
            shape = (len(uids), len(blocks))
            size = shape[0] * shape[1]
            part = np.bincount(cell, value[keep], size).reshape(shape)
            hits = np.bincount(cell, minlength=size).reshape(shape)
            for i in np.flatnonzero(seen):
                uid = int(uids[i])
                sums[uid] = sums.get(uid, 0.0) + part[i]
                counts[uid] = counts.get(uid, 0) + hits[i]
    if not sums:
        return None
    total = np.zeros(len(blocks))
    for uid, water in sums.items():
        total += water / np.maximum(counts[uid], 1) if "scenario" in names else water
    by_block = dict(zip(blocks.tolist(), total.tolist()))
    return [by_block[int(b)] for b in block_uids], len(sums)


def _pivot_long_to_wide(df: Any) -> Any:
    """Pivot a long-layout FieldSched table to the wide ``uid:<N>`` shape.

    gtopt's I/O is long-only: every per-element FieldSched file ships as
    ``[<index cols...>, uid, value]`` rows (index cols = a subset of
    ``scenario`` / ``stage`` / ``block``).  This reshapes it into the wide
    ``{<index cols>, uid:<N>}`` layout the column-scanning helpers below
    expect.  Legacy wide fixtures (no ``uid`` / ``value`` columns) pass
    through untouched.
    """
    if "uid" not in df.columns or "value" not in df.columns:
        return df
    import pandas as pd  # pylint: disable=import-outside-toplevel

    index_cols = [c for c in df.columns if c not in ("uid", "value")]
    if index_cols:
        df = df.pivot_table(
            index=index_cols, columns="uid", values="value", aggfunc="first"
        ).reset_index()
    else:
        # Scalar-per-element file (no index columns): one value per uid.
        df = (
            df.drop_duplicates(subset="uid", keep="first")
            .set_index("uid")[["value"]]
            .T.reset_index(drop=True)
        )
    df.columns = pd.Index(
        [col if isinstance(col, str) else f"uid:{int(col)}" for col in df.columns]
    )
    df.columns.name = None
    return df


def resolve_file_sched_value(
    base_dir: str,
    class_name: str,
    field_name: str,
    element_uid: int | None,
    element_name: str | None,
    scenario_uid: int | None,
    block_uid: int | None,
    preferred_format: str = "parquet",
) -> float | None:
    """Resolve a single scalar from a FieldSched file reference.

    Parameters
    ----------
    base_dir
        The base directory for the case (where the JSON file lives).
    class_name
        Element class (e.g. ``"Demand"``, ``"Generator"``).
    field_name
        The FieldSched file reference string (e.g. ``"lmax"``).
    element_uid
        UID of the element to look up.
    element_name
        Name of the element (fallback column name).
    scenario_uid
        Scenario UID to filter by (or None to skip filter).
    block_uid
        Block UID to filter by (or None to skip filter).
    preferred_format
        ``"parquet"`` or ``"csv"``.

    Returns
    -------
    float or None
        The resolved value, or None if not found.
    """
    input_dir = _get_input_directory(base_dir)
    table_base = build_table_path(input_dir, class_name, field_name)
    df = try_read_table(table_base, preferred_format)
    if df is None:
        return None

    return _lookup_value(df, element_uid, element_name, scenario_uid, block_uid)


def resolve_file_sched_series(
    base_dir: str,
    class_name: str,
    field_name: str,
    element_uid: int | None,
    element_name: str | None,
    preferred_format: str = "parquet",
    tables: dict[str, Any] | None = None,
) -> list[float]:
    """Resolve all values from a FieldSched file reference.

    Returns all values for the element across all scenario/stage/block
    combinations in the file.  ``tables`` keeps the tables already read,
    so a loop over the elements of one file reads it once.
    """
    input_dir = _get_input_directory(base_dir)
    table_base = build_table_path(input_dir, class_name, field_name)
    if tables is None:
        df = try_read_table(table_base, preferred_format)
    else:
        if table_base not in tables:
            tables[table_base] = try_read_table(table_base, preferred_format)
        df = tables[table_base]
    if df is None:
        return []

    col = _find_element_column(df, element_uid, element_name)
    if col is None:
        return []

    return [float(v) for v in df[col].dropna().tolist()]


def _get_input_directory(base_dir: str) -> str:
    """Return *base_dir* as the input directory root.

    The caller should have already resolved the options.input_directory
    relative to the case file location.
    """
    return base_dir


def _find_element_column(
    df: Any,
    element_uid: int | None,
    element_name: str | None,
) -> str | None:
    """Find the column for an element by UID or name."""
    cols = list(df.columns)

    # Try uid:<N> pattern first
    if element_uid is not None:
        uid_col = f"uid:{element_uid}"
        if uid_col in cols:
            return uid_col

    # Try element name
    if element_name and element_name in cols:
        return element_name

    # Try bare UID as column name
    if element_uid is not None and str(element_uid) in cols:
        return str(element_uid)

    return None


def _lookup_value(
    df: Any,
    element_uid: int | None,
    element_name: str | None,
    scenario_uid: int | None,
    block_uid: int | None,
) -> float | None:
    """Look up a single value from a DataFrame."""
    col = _find_element_column(df, element_uid, element_name)
    if col is None:
        return None

    filtered = df
    if scenario_uid is not None and "scenario" in filtered.columns:
        filtered = filtered[filtered["scenario"] == scenario_uid]
    if block_uid is not None and "block" in filtered.columns:
        filtered = filtered[filtered["block"] == block_uid]

    if filtered.empty:
        # No exact match — return the first available value
        if not df.empty:
            return float(df[col].iloc[0])
        return None

    return float(filtered[col].iloc[0])
