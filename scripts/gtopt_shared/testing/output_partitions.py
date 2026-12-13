# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Write synthetic result streams in every gtopt output layout (tests).

:func:`write_stream` lays out one stream ``<Class>/<field>`` exactly as the
C++ writer (``source/output_context.cpp``) does for each
``output_partition`` x ``output_format``, so a consumer's tests can run the
same assertions against both layouts::

    @pytest.mark.parametrize("layout", LAYOUTS)
    def test_reader(tmp_path, layout):
        write_stream(tmp_path, "Bus/balance_dual", cells, layout=layout)
        ...

``cells`` maps ``(scene, phase)`` to the long table of that cell (columns
``scenario, stage, block, uid, value``).
"""

from __future__ import annotations

from collections.abc import Mapping
from pathlib import Path
from typing import Final

import pyarrow as pa
import pyarrow.csv as pacsv
import pyarrow.parquet as pq

#: Both output layouts, ``per_phase`` (default) first.
LAYOUTS: Final[tuple[str, ...]] = ("per_phase", "per_scene")

_CSV_EXT: Final[dict[str | None, str]] = {
    None: ".csv",
    "zstd": ".csv.zst",
    "gzip": ".csv.gz",
}


def long_table(
    rows: list[tuple[int, int, int, int, float]],
) -> pa.Table:
    """A long-form cell table from ``(scenario, stage, block, uid, value)``
    tuples (int32 keys, float32 value, as gtopt writes by default)."""
    cols: list[tuple[int | float, ...]] = (
        list(zip(*rows, strict=True)) if rows else [(), (), (), (), ()]
    )
    return pa.table(
        {
            "scenario": pa.array(cols[0], pa.int32()),
            "stage": pa.array(cols[1], pa.int32()),
            "block": pa.array(cols[2], pa.int32()),
            "uid": pa.array(cols[3], pa.int32()),
            "value": pa.array(cols[4], pa.float32()),
        }
    )


def _with_phase(table: pa.Table, phase: int) -> pa.Table:
    return table.append_column("phase", pa.array([phase] * table.num_rows, pa.int32()))


def _write_csv(table: pa.Table, path: Path, codec: str | None) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if codec is None:
        pacsv.write_csv(table, path)
        return
    with pa.CompressedOutputStream(str(path), codec) as out:
        pacsv.write_csv(table, out)


def write_stream(
    root: Path,
    stem: str,
    cells: Mapping[tuple[int, int], pa.Table],
    *,
    layout: str = "per_phase",
    fmt: str = "parquet",
    codec: str | None = None,
) -> None:
    """Write stream @p stem (``"<Class>/<field>"``) under @p root.

    ``fmt="parquet"``: hive dataset ``<field>.parquet/scene=S[/phase=P]/
    part.parquet``; ``fmt="csv"``: shards ``<field>_s<S>[_p<P>]`` with
    @p codec ``None`` / ``"zstd"`` / ``"gzip"``.  ``per_scene`` adds the
    int32 ``phase`` column and writes one row group per phase, in phase
    order.
    """
    base = root / stem
    scenes = sorted({s for s, _ in cells})
    for scene in scenes:
        phases = sorted(p for s, p in cells if s == scene)
        if layout == "per_phase":
            for phase in phases:
                table = cells[(scene, phase)]
                if fmt == "parquet":
                    leaf = (
                        base.parent
                        / f"{base.name}.parquet"
                        / f"scene={scene}"
                        / f"phase={phase}"
                    )
                    leaf.mkdir(parents=True, exist_ok=True)
                    pq.write_table(table, leaf / "part.parquet", compression="zstd")
                else:
                    name = f"{base.name}_s{scene}_p{phase}{_CSV_EXT[codec]}"
                    _write_csv(table, base.parent / name, codec)
            continue
        tables = [_with_phase(cells[(scene, phase)], phase) for phase in phases]
        if fmt == "parquet":
            leaf = base.parent / f"{base.name}.parquet" / f"scene={scene}"
            leaf.mkdir(parents=True, exist_ok=True)
            with pq.ParquetWriter(
                leaf / "part.parquet", tables[0].schema, compression="zstd"
            ) as w:
                for table in tables:
                    if table.num_rows:
                        w.write_table(table, row_group_size=table.num_rows)
        else:
            merged = pa.concat_tables(tables)
            _write_csv(
                merged, base.parent / f"{base.name}_s{scene}{_CSV_EXT[codec]}", codec
            )
