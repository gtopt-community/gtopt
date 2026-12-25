# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Write a converted AMEBA case: planning JSON, input tables, tech map."""

from __future__ import annotations

import json
import logging
from pathlib import Path

import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq

from ameba2gtopt.convert import ConvertResult
from gtopt_shared.parquet import probe_parquet_codec

logger = logging.getLogger("ameba2gtopt")

#: Sidecar with the AMEBA technology of every gtopt element.
TECHNOLOGY_FILE = "ameba_technology.csv"


def _require_finite(frame: pd.DataFrame, what: str) -> None:
    """No NaN / inf in the numeric columns of an input table (nothing is
    written when one is found: gtopt would read a NaN bound or cost)."""
    num = frame.select_dtypes(include="number")
    bad = ~np.isfinite(num.to_numpy(dtype=float))
    if bad.any():
        row, col = (int(i[0]) for i in np.nonzero(bad))
        raise ValueError(
            f"{what}: {int(bad.sum())} non-finite value(s), first in column "
            f"{num.columns[col]!r} row {row}"
        )


def write_case(result: ConvertResult, out_dir: str | Path, name: str) -> Path:
    """Write *result* under *out_dir*; returns the planning JSON path."""
    root = Path(out_dir)
    root.mkdir(parents=True, exist_ok=True)
    codec = probe_parquet_codec("zstd")
    input_dir = root / name
    path = root / f"{name}.json"
    try:
        text = json.dumps(result.planning, indent=1, allow_nan=False)
    except ValueError as exc:  # a NaN / inf would be invalid JSON
        raise ValueError(f"{path}: non-finite number in the planning: {exc}") from exc
    for (cls, fld), frame in sorted(result.tables.items()):
        _require_finite(frame, f"{cls}/{fld}")
    for (cls, fld), frame in sorted(result.tables.items()):
        table_path = input_dir / cls / f"{fld}.parquet"
        table_path.parent.mkdir(parents=True, exist_ok=True)
        table = pa.Table.from_pandas(
            frame.sort_values(["uid", "stage", "block"]), preserve_index=False
        )
        pq.write_table(table, table_path, compression=codec)
    result.technology.to_csv(root / TECHNOLOGY_FILE, index=False)
    path.write_text(text + "\n", encoding="utf-8")
    logger.info("wrote %s (%d input tables)", path, len(result.tables))
    return path
