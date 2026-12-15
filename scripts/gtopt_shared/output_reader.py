# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Layout-agnostic reader of a gtopt output directory.

One place that knows every on-disk shape of gtopt's per-element result
streams ``<Class>/<field>_<kind>`` (``kind`` = ``sol``, ``dual``, ``cost``,
``rc``, ...), so readers never hard-code paths, globs or shard regexes:

* Parquet, ``output_partition = per_scene`` (default since 2026-12):
  ``<field>.parquet/scene=<S>/part.parquet`` with an explicit ``phase``
  column and one row group per phase;
* Parquet, ``output_partition = per_phase`` (the former default): a hive
  dataset directory ``<field>.parquet/scene=<S>/phase=<P>/part.parquet``;
* a single legacy ``<field>.parquet`` file;
* CSV shards ``<field>_s<S>_p<P>.csv`` (per_phase) or ``<field>_s<S>.csv``
  (per_scene), plain or ``.csv.zst`` / ``.csv.gz``, or a single
  ``<field>.csv[.zst|.gz]``.

Every reader returns the same columns whatever the layout:
``scenario, stage, block, uid, value`` (long form; legacy wide ``uid:<N>``
columns pass through unchanged) followed by ``phase, scene`` as int32 (null
when the layout does not record them, e.g. a single flat file).  Rows of a
long stream are uniquely keyed by ``(scene, phase, scenario, stage, block,
uid)``; row ORDER is not part of the contract -- sort when it matters.

Typical queries::

    res = open_results(out_dir)
    res.streams()                                   # ['Bus/balance_dual', ...]
    res.read("Bus/balance_dual", block=3)           # LMP map of one block
    res.read("Generator/generation_sol", uid=12)    # one element, all blocks
    res.read("Line/flow_sol", scene=1, phase=4)     # one cell
    res.dataset("Bus/balance_dual")                 # lazy pyarrow dataset

Filters on ``scene`` / ``phase`` / ``stage`` prune whole files or row
groups before any data is decoded (partition pruning under ``per_phase``,
row-group statistics under ``per_scene``).
"""

from __future__ import annotations

import logging
import re
from collections.abc import Iterable, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Literal

import pandas as pd
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.csv as pacsv
import pyarrow.dataset as pads
import pyarrow.parquet as pq

log = logging.getLogger(__name__)

#: CSV extensions gtopt writes, most specific first.
CSV_EXTS: tuple[str, ...] = (".csv.zst", ".csv.gz", ".csv")
_CSV_CODECS: dict[str, str | None] = {
    ".csv.zst": "zstd",
    ".csv.gz": "gzip",
    ".csv": None,
}

#: Column types of gtopt's long-form CSV output.
_CSV_TYPES: dict[str, pa.DataType] = {
    "scenario": pa.int32(),
    "stage": pa.int32(),
    "block": pa.int32(),
    "uid": pa.int32(),
    "phase": pa.int32(),
    "value": pa.float64(),
}

#: Long-form key columns, in gtopt's order.
KEY_COLUMNS: tuple[str, ...] = ("scenario", "stage", "block", "uid")
#: Columns the readers add / normalize from the layout.
PARTITION_COLUMNS: tuple[str, ...] = ("phase", "scene")

#: ``<stem>_s<S>`` or ``<stem>_s<S>_p<P>`` (CSV shard file stem).
SHARD_RE = re.compile(r"^(?P<stem>.+?)_s(?P<scene>\d+)(?:_p(?P<phase>\d+))?$")
#: ``scene=<S>`` / ``phase=<P>`` hive directory names.
_HIVE_RE = re.compile(r"^(?P<key>scene|phase)=(?P<val>-?\d+)$")

Layout = Literal["per_phase", "per_scene", "flat", "mixed"]
StreamKind = Literal[
    "parquet_dataset", "parquet_file", "parquet_shards", "csv_shards", "csv_file"
]


class MixedLayoutError(ValueError):
    """One stream holds files of both ``output_partition`` layouts.

    Typically a rerun into a non-empty output directory with a different
    ``output_partition``: the stale leaves of the former layout would be
    read together with the new ones (duplicated or stale rows).
    """

    def __init__(self, stem: str, location: Path) -> None:
        super().__init__(
            f"stream {stem!r} under {location} mixes the per_phase layout "
            "(scene=<S>/phase=<P>/part.parquet or _s<S>_p<P>.csv) with the "
            "per_scene layout (scene=<S>/part.parquet or _s<S>.csv); delete "
            "the stale files of the former layout, or rerun gtopt into an "
            "empty output directory"
        )
        self.stem = stem
        self.location = location


@dataclass(frozen=True)
class StreamRef:
    """Where one stream ``<Class>/<field>`` lives on disk."""

    stem: str
    kind: StreamKind
    paths: tuple[Path, ...]

    @property
    def layout(self) -> Layout:
        """``per_phase``, ``per_scene``, ``flat`` or ``mixed``."""
        if self.kind == "parquet_dataset":
            return _dataset_dir_layout(self.paths[0])
        if self.kind in ("csv_shards", "parquet_shards"):
            kinds = {split_shard(p)[2] is None for p in self.paths}
            if kinds == {True}:
                return "per_scene"
            return "per_phase" if kinds == {False} else "mixed"
        return "flat"


def strip_csv_ext(name: str) -> tuple[str, str] | None:
    """``("x_sol_s1_p2", ".csv.zst")`` for ``"x_sol_s1_p2.csv.zst"``."""
    for ext in CSV_EXTS:
        if name.endswith(ext):
            return name[: -len(ext)], ext
    return None


def split_shard(path: str | Path) -> tuple[str, int | None, int | None]:
    """(stem, scene, phase) of a CSV shard / file name; ints are ``None``
    when the name does not carry them (``phase`` is ``None`` under
    ``per_scene``)."""
    name = Path(path).name
    base = strip_csv_ext(name)
    stem = base[0] if base else name.removesuffix(".parquet")
    m = SHARD_RE.match(stem)
    if not m:
        return stem, None, None
    phase = m.group("phase")
    return m.group("stem"), int(m.group("scene")), int(phase) if phase else None


def hive_parts(path: str | Path) -> dict[str, int]:
    """``{"scene": S, "phase": P}`` from the hive directories of @p path
    (only the keys present: no ``phase`` under ``per_scene``)."""
    out: dict[str, int] = {}
    for part in Path(path).parts:
        m = _HIVE_RE.match(part)
        if m:
            out[m.group("key")] = int(m.group("val"))
    return out


def stream_key(rel_path: str | Path) -> str | None:
    """Map any path of an output tree (file, shard, hive leaf, ZIP member;
    relative to the output root) to its ``<Class>/<field>`` stream key, or
    ``None`` for files that are not result streams (``solution.csv``, ...).

    A ``.gtseal`` suffix (sealed output) is ignored.
    """
    parts = [
        p
        for p in Path(str(rel_path).removesuffix(".gtseal")).parts
        if p not in ("", "/")
    ]
    if not parts:
        return None
    # Hive dataset: a DIRECTORY component ends in .parquet.
    for i, part in enumerate(parts[:-1]):
        if part.endswith(".parquet"):
            stem = part[: -len(".parquet")]
            return f"{parts[i - 1]}/{stem}" if i > 0 else stem
    base = parts[-1]
    split = strip_csv_ext(base)
    if split is None:
        if not base.endswith(".parquet"):
            return None
        stem = base[: -len(".parquet")]
    else:
        stem = split[0]
    stem = split_shard(stem)[0]
    return f"{parts[-2]}/{stem}" if len(parts) > 1 else stem


def _dataset_dir_layout(dataset_dir: Path) -> Layout:
    leaves = [p for p in dataset_dir.rglob("*") if p.is_file()]
    kinds = {"phase" in hive_parts(p.relative_to(dataset_dir)) for p in leaves}
    if kinds == {True}:
        return "per_phase"
    if kinds == {False}:
        return "per_scene"
    return "mixed" if kinds else "per_phase"


def _is_shard_of(path: Path, name: str, ext: str) -> bool:
    if ext == ".parquet":
        if not path.is_file() or not path.name.endswith(ext):
            return False
        base = path.name[: -len(ext)]
    else:
        split = strip_csv_ext(path.name)
        if split is None or split[1] != ext:
            return False
        base = split[0]
    stem, scene, _ = split_shard(base)
    return stem == name and scene is not None


def find_stream(out_dir: str | Path, stem: str) -> StreamRef | None:
    """Locate stream @p stem (``"<Class>/<field>"``) under @p out_dir.

    Precedence: Parquet dataset dir / file, then CSV shards, then a single
    CSV file.  Shards of one codec only (gtopt writes one codec per run).
    """
    root = Path(out_dir)
    pq_path = root / f"{stem}.parquet"
    if pq_path.is_dir():
        return StreamRef(stem, "parquet_dataset", (pq_path,))
    if pq_path.is_file():
        return StreamRef(stem, "parquet_file", (pq_path,))
    parent = (root / stem).parent
    name = Path(stem).name
    if parent.is_dir():
        shards = sorted(
            p
            for p in parent.glob(f"{name}_s*.parquet")
            if _is_shard_of(p, name, ".parquet")
        )
        if shards:  # legacy flat Parquet shards
            return StreamRef(stem, "parquet_shards", tuple(shards))
        for ext in CSV_EXTS:
            shards = sorted(
                p for p in parent.glob(f"{name}_s*{ext}") if _is_shard_of(p, name, ext)
            )
            if shards:
                return StreamRef(stem, "csv_shards", tuple(shards))
        for ext in CSV_EXTS:
            single = root / f"{stem}{ext}"
            if single.is_file():
                return StreamRef(stem, "csv_file", (single,))
    return None


def list_streams(out_dir: str | Path) -> list[str]:
    """Every ``<Class>/<field>`` stream under @p out_dir, sorted."""
    root = Path(out_dir)
    if not root.is_dir():
        return []
    keys: set[str] = set()
    for cls_dir in (p for p in root.iterdir() if p.is_dir()):
        for entry in cls_dir.iterdir():
            if entry.is_dir() and not entry.name.endswith(".parquet"):
                continue
            key = stream_key(entry.relative_to(root))
            if key is not None:
                keys.add(key)
    return sorted(keys)


def read_csv_file(path: str | Path) -> pa.Table:
    """One CSV output file (plain, ``.csv.zst`` or ``.csv.gz``) as Arrow."""
    path = Path(path)
    split = strip_csv_ext(path.name)
    codec = _CSV_CODECS[split[1]] if split else None
    # Pin the long-form types: Arrow writes an integral float as ``12``,
    # so inference alone gives int64 in one shard and double in the next.
    convert = pacsv.ConvertOptions(column_types=_CSV_TYPES)
    if codec is None:
        return pacsv.read_csv(path, convert_options=convert)
    with pa.CompressedInputStream(pa.OSFile(str(path)), codec) as stream:
        return pacsv.read_csv(stream, convert_options=convert)


def _with_constant(table: pa.Table, name: str, value: int | None) -> pa.Table:
    if name in table.column_names:
        return table
    return table.append_column(
        name, pa.array([value] * table.num_rows, type=pa.int32())
    )


def _normalize(table: pa.Table) -> pa.Table:
    """Key/partition columns to int32 (hive dictionaries decoded), column
    order ``<file columns>, phase, scene``."""
    cols: dict[str, pa.ChunkedArray] = {}
    for name in table.column_names:
        col = table.column(name)
        if name in (*KEY_COLUMNS, *PARTITION_COLUMNS):
            if pa.types.is_dictionary(col.type):
                col = col.cast(col.type.value_type)
            if col.type != pa.int32() and (
                pa.types.is_integer(col.type) or pa.types.is_null(col.type)
            ):
                col = col.cast(pa.int32())
        cols[name] = col
    for name in PARTITION_COLUMNS:
        if name not in cols:
            cols[name] = pa.chunked_array([pa.nulls(table.num_rows, pa.int32())])
    order = [c for c in table.column_names if c not in PARTITION_COLUMNS]
    order += list(PARTITION_COLUMNS)
    return pa.table({c: cols[c] for c in order})


def _shards_dataset(ref: StreamRef) -> pads.Dataset:
    tables = []
    for path in ref.paths:
        table = (
            pq.read_table(path) if ref.kind == "parquet_shards" else read_csv_file(path)
        )
        _, scene, phase = split_shard(path)
        table = _with_constant(table, "phase", phase)
        table = _with_constant(table, "scene", scene)
        tables.append(_normalize(table))
    merged = (
        pa.concat_tables(tables, promote_options="permissive")
        if tables
        else pa.table({})
    )
    # One record batch = one in-memory fragment: readers that pair
    # fragments across streams (check_output) see the whole stream once.
    return pads.dataset(merged.combine_chunks())


def open_stream(out_dir: str | Path, stem: str) -> pads.Dataset | None:
    """Lazy :class:`pyarrow.dataset.Dataset` of stream @p stem, or ``None``.

    Raises :class:`MixedLayoutError` when the stream holds files of both
    ``output_partition`` layouts (a rerun into a non-empty directory).

    Parquet is opened lazily (hive partitioning: ``scene`` / ``phase``
    from the directories, ``phase`` from the file under ``per_scene``);
    CSV shards are decoded at open (CSV has no lazy equivalent), with
    ``scene`` / ``phase`` taken from the shard names.
    """
    ref = find_stream(out_dir, stem)
    if ref is None:
        return None
    if ref.layout == "mixed":
        where = ref.paths[0]
        raise MixedLayoutError(
            stem, where if ref.kind == "parquet_dataset" else where.parent
        )
    try:
        if ref.kind == "parquet_dataset":
            return pads.dataset(ref.paths[0], format="parquet", partitioning="hive")
        if ref.kind == "parquet_file":
            return pads.dataset(ref.paths[0], format="parquet")
        return _shards_dataset(ref)
    except (OSError, pa.ArrowException) as exc:
        log.warning("open_stream: cannot open %s: %s", stem, exc)
        return None


def _as_list(value: int | Iterable[int]) -> list[int]:
    if isinstance(value, int):
        return [value]
    return list(value)


def build_filter(
    schema: pa.Schema,
    *,
    scene: int | Iterable[int] | None = None,
    phase: int | Iterable[int] | None = None,
    scenario: int | Iterable[int] | None = None,
    stage: int | Iterable[int] | None = None,
    block: int | Iterable[int] | None = None,
    uid: int | Iterable[int] | None = None,
) -> pc.Expression | None:
    """Conjunction of ``column in values`` for every given key that the
    dataset @p schema has (a missing key column is ignored)."""
    expr: pc.Expression | None = None
    for name, value in (
        ("scene", scene),
        ("phase", phase),
        ("scenario", scenario),
        ("stage", stage),
        ("block", block),
        ("uid", uid),
    ):
        if value is None or name not in schema.names:
            continue
        values = _as_list(value)
        term = (
            pads.field(name) == values[0]
            if len(values) == 1
            else pads.field(name).isin(values)
        )
        expr = term if expr is None else expr & term
    return expr


def read_stream(
    out_dir: str | Path,
    stem: str,
    *,
    columns: Sequence[str] | None = None,
    scene: int | Iterable[int] | None = None,
    phase: int | Iterable[int] | None = None,
    scenario: int | Iterable[int] | None = None,
    stage: int | Iterable[int] | None = None,
    block: int | Iterable[int] | None = None,
    uid: int | Iterable[int] | None = None,
) -> pa.Table | None:
    """Stream @p stem as one normalized Arrow table (see module doc), or
    ``None`` when absent.  Key filters are pushed down to the scan."""
    dataset = open_stream(out_dir, stem)
    if dataset is None:
        return None
    flt = build_filter(
        dataset.schema,
        scene=scene,
        phase=phase,
        scenario=scenario,
        stage=stage,
        block=block,
        uid=uid,
    )
    table = _normalize(dataset.to_table(filter=flt))
    if columns is not None:
        table = table.select([c for c in columns if c in table.column_names])
    return table


def read_stream_pandas(
    out_dir: str | Path, stem: str, **kwargs: object
) -> pd.DataFrame | None:
    """:func:`read_stream` as a pandas frame (int32 keys, no categoricals)."""
    table = read_stream(out_dir, stem, **kwargs)  # type: ignore[arg-type]
    return None if table is None else table.to_pandas()


def detect_layout(out_dir: str | Path) -> Layout | None:
    """Layout of the result streams under @p out_dir (``None``: none)."""
    found: set[Layout] = set()
    for key in list_streams(out_dir):
        ref = find_stream(out_dir, key)
        if ref is not None:
            found.add(ref.layout)
    if len(found) > 1:
        found.discard("flat")
    if not found:
        return None
    return found.pop() if len(found) == 1 else "mixed"


class OutputDir:
    """Handle on one gtopt output directory (see :func:`open_results`)."""

    def __init__(self, out_dir: str | Path) -> None:
        self.path = Path(out_dir)
        self._datasets: dict[str, pads.Dataset | None] = {}

    def streams(self) -> list[str]:
        """Every ``<Class>/<field>`` stream key."""
        return list_streams(self.path)

    def has(self, stem: str) -> bool:
        """True when stream @p stem exists."""
        return find_stream(self.path, stem) is not None

    def find(self, stem: str) -> StreamRef | None:
        """Where stream @p stem lives (``None``: absent)."""
        return find_stream(self.path, stem)

    def dataset(self, stem: str) -> pads.Dataset | None:
        """Lazy dataset of @p stem (cached per handle)."""
        if stem not in self._datasets:
            self._datasets[stem] = open_stream(self.path, stem)
        return self._datasets[stem]

    def read(self, stem: str, **kwargs: object) -> pa.Table | None:
        """:func:`read_stream` through the cached dataset."""
        dataset = self.dataset(stem)
        if dataset is None:
            return None
        columns = kwargs.pop("columns", None)
        flt = build_filter(dataset.schema, **kwargs)  # type: ignore[arg-type]
        table = _normalize(dataset.to_table(filter=flt))
        if columns is not None:
            table = table.select([c for c in columns if c in table.column_names])  # type: ignore[attr-defined]
        return table

    def read_pandas(self, stem: str, **kwargs: object) -> pd.DataFrame | None:
        """:meth:`read` as a pandas frame."""
        table = self.read(stem, **kwargs)
        return None if table is None else table.to_pandas()

    @property
    def layout(self) -> Layout | None:
        """See :func:`detect_layout`."""
        return detect_layout(self.path)


def open_results(out_dir: str | Path) -> OutputDir:
    """Open gtopt output directory @p out_dir for reading."""
    return OutputDir(out_dir)
