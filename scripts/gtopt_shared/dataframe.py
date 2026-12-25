# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared DataFrame layout helpers (issue #507 cross-converter sharing).

gtopt's input reader auto-detects layout (a bare ``uid`` + ``value``
column ⇒ long) and pivots long → wide at load, so writers can emit
either shape.  ``long`` is the default because it is the tidy form
Power BI / Power Query expect (no unpivot needed) and matches gtopt's
own solve-output default.

This module centralises the wide→long reshape primitives that were
previously private to ``plp2gtopt.base_writer`` but consumed across
package boundaries by ``gtopt2pbi`` and any future converter that
emits Parquet/CSV output.

Functions:

* :func:`to_long_layout` — pivot a single DataFrame from
  ``[<index cols>, uid:1, uid:2, …]`` wide form into
  ``[<index cols>, uid, value]`` long form.  Returns ``None`` when
  the input isn't a recognisable wide field table.
* :func:`column_to_uid` — parse the integer uid out of a wide
  column name (``uid:N`` or ``<name>:N``).
* :func:`int32_columns` / :func:`int32_table` — cast every integer
  column of a DataFrame / Arrow table to ``int32`` (gtopt's file
  integer type, release 1.3.0 policy) before it is written.
* :func:`write_parquet` — ``to_parquet`` after :func:`int32_columns`;
  the one call converters use for Parquet files gtopt reads.

``plp2gtopt.base_writer`` keeps the legacy ``to_long_layout`` /
``convert_tree_to_long`` names as backward-compat re-exports for
existing consumers (``gtopt2pbi/main.py``,
``plp2gtopt/tests/test_long_layout.py``).
"""

from __future__ import annotations

from typing import TYPE_CHECKING, Any, Optional

import numpy as np
import pandas as pd

if TYPE_CHECKING:
    from pathlib import Path

    import pyarrow as pa


#: Columns that, when present, identify a row's position in the
#: simulation grid (and so must stay as id_vars during the melt).
INDEX_COLS: tuple[str, ...] = ("scenario", "stage", "block")


#: Range of gtopt's file integer type.  Integer columns are written as
#: ``int32``: the C++ reader accepts any Arrow integer width but casts to
#: ``int32`` (range-checked) at the read boundary, and every integer
#: column gtopt itself writes is ``int32``.
INT32_MIN: int = int(np.iinfo(np.int32).min)
INT32_MAX: int = int(np.iinfo(np.int32).max)


def _fits_int32(lo: Any, hi: Any) -> bool:
    """Whether ``[lo, hi]`` (NA = empty / all-null column) fits int32."""
    if pd.isna(lo) or pd.isna(hi):
        return True
    return INT32_MIN <= int(lo) and int(hi) <= INT32_MAX


def int32_columns(df: pd.DataFrame) -> pd.DataFrame:
    """Return *df* with every integer column cast to ``int32``.

    Applies to numpy integer dtypes of any width / signedness (cast to
    ``np.int32``) and pandas nullable integer dtypes (cast to ``Int32``,
    nulls preserved).  Float, bool, string and datetime columns are left
    alone, so values never change.  A column whose values do not fit
    int32 is left as is: gtopt's reader range-checks it and reports the
    offending column, which is clearer than a silent wrap here.  Returns
    *df* itself (no copy) when nothing needs a cast.
    """
    casts: dict[Any, Any] = {}
    for i, (col, dtype) in enumerate(df.dtypes.items()):
        if not pd.api.types.is_integer_dtype(dtype):
            continue
        nullable = isinstance(dtype, pd.api.extensions.ExtensionDtype)
        target: Any = "Int32" if nullable else np.int32
        if dtype == target or col in casts:
            continue
        ser = df.iloc[:, i]
        if ser.empty or _fits_int32(ser.min(), ser.max()):
            casts[col] = target
    return df.astype(casts) if casts else df


def int32_table(table: "pa.Table") -> "pa.Table":
    """Arrow counterpart of :func:`int32_columns`.

    Casts every integer field of *table* (int8/16/64, uint8/16/32/64) to
    ``pa.int32()`` when its values fit; other fields, field metadata and
    out-of-range integer fields are kept unchanged.
    """
    # Local import: keep pyarrow off the import path of pandas-only users.
    import pyarrow as pa  # pylint: disable=import-outside-toplevel

    for i, field in enumerate(table.schema):
        if not pa.types.is_integer(field.type) or field.type == pa.int32():
            continue
        col = table.column(i)
        vals = col.drop_null().to_numpy()
        if vals.size and not _fits_int32(vals.min(), vals.max()):
            continue
        table = table.set_column(i, field.with_type(pa.int32()), col.cast(pa.int32()))
    return table


def write_parquet(
    df: pd.DataFrame,
    path: "str | Path | Any",
    *,
    index: bool | None = False,
    **kwargs: Any,
) -> None:
    """Write *df* to Parquet with integer columns as ``int32``.

    Thin wrapper over ``DataFrame.to_parquet`` (*kwargs* are forwarded,
    e.g. ``compression``) that runs :func:`int32_columns` first.  Use it
    for every Parquet file gtopt reads as input.  *path* may also be a
    writable binary buffer; *index* has the ``to_parquet`` meaning.
    """
    int32_columns(df).to_parquet(path, index=index, **kwargs)


def column_to_uid(col: str) -> Optional[int]:
    """Parse the integer uid out of a wide value-column name.

    Accepts ``uid:<N>`` and ``<name>:<N>`` (the two forms
    ``pcol_name`` produces).  Returns ``None`` for anything else,
    so the caller can tell a field table from a structural one.
    """
    if ":" not in col:
        return None
    try:
        return int(col.rsplit(":", 1)[1])
    except ValueError:
        return None


def to_long_layout(df: pd.DataFrame) -> Optional[pd.DataFrame]:
    """Reshape a wide field table into long ``[<index cols>, uid, value]``.

    Index columns are the subset of ``scenario`` / ``stage`` / ``block``
    present; every other column must be a ``uid:N`` / ``name:N`` value
    column.  Returns ``None`` when *df* is not a recognisable wide field
    table (e.g. a block or stage definition table), so structural files
    pass through untouched.  The reshape is dense — every wide cell
    becomes one row — so the gtopt long→wide pivot reconstructs the
    original table exactly.
    """
    if df is None or df.empty:
        return None
    id_vars = [c for c in df.columns if c in INDEX_COLS]
    value_vars = [c for c in df.columns if c not in id_vars]
    if not id_vars or not value_vars:
        return None
    uids = [column_to_uid(str(col)) for col in value_vars]
    if any(uid is None for uid in uids):
        return None
    # numpy instead of DataFrame.melt: a discharge table has tens of
    # millions of cells, and melt builds a label column of that length.
    rows = len(df)
    position = [i for i, c in enumerate(df.columns) if c not in INDEX_COLS]
    long: dict[str, Any] = {
        col: np.tile(df[col].to_numpy().astype(np.int32), len(position))
        for col in id_vars
    }
    long["uid"] = np.repeat(np.array(uids, dtype=np.int32), rows)
    long["value"] = np.concatenate([df.iloc[:, i].to_numpy() for i in position])
    return pd.DataFrame(long)


def to_wide_layout(df: pd.DataFrame) -> Optional[pd.DataFrame]:
    """Pivot a long field table ``[<index cols>, uid, value]`` back into
    wide ``[<index cols>, uid:N, …]`` form — the inverse of
    :func:`to_long_layout`.

    Returns ``None`` when *df* is not a recognisable long field table (no
    ``uid`` / ``value`` pair, or no ``scenario`` / ``stage`` / ``block``
    index column), so callers can pass the result straight through when it
    is already wide / structural.  Intended for the few in-pipeline
    read-modify-write consumers that still operate on the wide shape after
    the writers switched to emitting long natively.
    """
    if df is None or df.empty:
        return None
    if "uid" not in df.columns or "value" not in df.columns:
        return None
    id_vars = [c for c in df.columns if c in INDEX_COLS]
    if not id_vars:
        return None
    wide = df.pivot_table(
        index=id_vars, columns="uid", values="value", aggfunc="first"
    ).reset_index()
    wide.columns = pd.Index(
        [c if c in id_vars else f"uid:{int(c)}" for c in wide.columns]
    )
    wide.columns.name = None
    return wide
