# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End to end: the result-file layout options of the compiled gtopt.

The 2 scenes x 2 phases tiny hydro case is solved with the default
writer and with every layout option set to the former writer
(``output_row_group_rows=0``, ``output_key_encoding=dictionary``,
``output_value_encoding=byte_stream_split``,
``output_compression_level=0``, ``output_dense_continuous=false``,
``output_drop_rounded_zeros=false``, ``output_write_empty=true``).  Checked with pyarrow alone:

- the non-zero rows of every stream are identical;
- the default key columns are DELTA_BINARY_PACKED (readable by pyarrow);
- a ``per_scene`` row group holds whole phases, and with small row
  groups the ``phase`` statistics let a filtered read skip the others;
- every stream keeps its file by default; ``output_write_empty=false``
  leaves no footer-only (zero-row) file;
- the default continuous streams are dense: the sparse ones
  (``output_dense_continuous=false``) plus their zero rows;
- ``output_precision=bits`` stays within its documented bound.
"""

from __future__ import annotations

from pathlib import Path

import pyarrow as pa
import pyarrow.dataset as pads
import pyarrow.parquet as pq
import pytest

from gtopt_shared import output_reader as orr
from gtopt_shared.tests.test_output_partition_e2e import (
    _NEEDS_GTOPT,
    _solve,
    _write_case,
)

_KEYS = ["scene", "phase", "scenario", "stage", "block", "uid"]
_FORMER = (
    "output_row_group_rows=0",
    "output_key_encoding=dictionary",
    "output_value_encoding=byte_stream_split",
    "output_compression_level=0",
    "output_dense_continuous=false",
    "output_drop_rounded_zeros=false",
    "output_write_empty=true",
)


def _files(out: Path) -> list[Path]:
    return sorted(p for p in out.rglob("*.parquet") if p.is_file())


def _nonzero(out: Path) -> dict[str, pa.Table]:
    res = orr.open_results(out)
    tables: dict[str, pa.Table] = {}
    for stream in res.streams():
        table = res.read(stream)
        if table is None or "uid" not in table.column_names:
            continue
        mask = pa.array(
            [v != 0 for v in table.column("value").to_pylist()], type=pa.bool_()
        )
        table = table.filter(mask)
        keys = [k for k in _KEYS if k in table.column_names]
        tables[stream] = table.sort_by([(k, "ascending") for k in keys])
    return {s: t for s, t in tables.items() if t.num_rows > 0}


def _column_encodings(path: Path, name: str) -> set[str]:
    md = pq.ParquetFile(path).metadata
    out: set[str] = set()
    for i in range(md.num_row_groups):
        rg = md.row_group(i)
        for j in range(rg.num_columns):
            col = rg.column(j)
            if col.path_in_schema == name:
                out.update(col.encodings)
    return out


@_NEEDS_GTOPT
def test_default_layout_matches_former_writer(tmp_path: Path) -> None:
    case = _write_case(tmp_path / "case")
    new = _solve(case, tmp_path / "new", ())
    old = _solve(case, tmp_path / "old", _FORMER)

    a, b = _nonzero(old), _nonzero(new)
    assert a, "no result streams were written"
    assert sorted(a) == sorted(b)
    for stream, ta in a.items():
        tb = b[stream]
        keys = [k for k in _KEYS if k in ta.column_names]
        assert ta.select(keys).equals(tb.select(keys)), stream
        va = ta.column("value").cast(pa.float64()).to_pylist()
        vb = tb.column("value").cast(pa.float64()).to_pylist()
        assert va == pytest.approx(vb, rel=0, abs=0), stream

    # Every stream keeps its file by default (output_write_empty=true).
    assert set(orr.list_streams(old)) == set(orr.list_streams(new))
    # output_write_empty=false (opt-in): no footer-only file, and only
    # streams without a non-zero row are gone.
    lean = _solve(case, tmp_path / "lean", ("output_write_empty=false",))
    assert all(pq.ParquetFile(f).metadata.num_rows > 0 for f in _files(lean))
    dropped = set(orr.list_streams(new)) - set(orr.list_streams(lean))
    assert not dropped & set(a)
    assert _nonzero(lean).keys() == b.keys()

    # DELTA keys by default (and readable: the reads above), dictionary
    # in the former writer; float32 values plain.
    sample = next(f for f in _files(new) if "balance_dual" in str(f))
    assert "DELTA_BINARY_PACKED" in _column_encodings(sample, "uid")
    assert "DELTA_BINARY_PACKED" in _column_encodings(sample, "phase")
    assert "PLAIN" in _column_encodings(sample, "value")
    former = next(f for f in _files(old) if "balance_dual" in str(f))
    assert "RLE_DICTIONARY" in _column_encodings(former, "uid")
    assert "BYTE_STREAM_SPLIT" in _column_encodings(former, "value")


@_NEEDS_GTOPT
def test_dense_continuous_adds_only_zero_rows(tmp_path: Path) -> None:
    case = _write_case(tmp_path / "case")
    dense = orr.open_results(_solve(case, tmp_path / "dense", ()))
    sparse = orr.open_results(
        _solve(case, tmp_path / "sparse", ("output_dense_continuous=false",))
    )
    added = 0
    for stream in dense.streams():
        cells: list[dict[tuple[int, ...], float]] = []
        for res in (dense, sparse):
            table = res.read(stream)
            assert table is not None, stream
            keys = [k for k in _KEYS if k in table.column_names]
            rows = list(zip(*(table.column(k).to_pylist() for k in keys), strict=True))
            assert len(rows) == len(set(rows)), stream  # one row per cell
            values = table.column("value").to_pylist()
            cells.append(dict(zip(rows, values, strict=True)))
        full, short = cells[0], cells[1]
        assert short.items() <= full.items(), stream
        extra = full.keys() - short.keys()
        assert all(full[k] == 0 for k in extra), stream
        if stream.endswith("_dual"):
            assert not extra, stream
        added += len(extra)
    assert added > 0


@_NEEDS_GTOPT
def test_row_groups_hold_whole_phases_and_prune(tmp_path: Path) -> None:
    case = _write_case(tmp_path / "case")
    big = _solve(case, tmp_path / "big", ())
    small = _solve(case, tmp_path / "small", ("output_row_group_rows=1",))
    for out, per_phase_groups in ((big, False), (small, True)):
        for f in _files(out):
            md = pq.ParquetFile(f).metadata
            phase_col = md.schema.names.index("phase")
            for i in range(md.num_row_groups):
                st = md.row_group(i).column(phase_col).statistics
                assert st is not None and st.has_min_max
                if per_phase_groups:
                    assert st.min == st.max, f  # one phase per row group
            if md.num_rows == 0:
                # footer-only file of a stream without rows
                # (output_write_empty=true, the default)
                assert md.num_row_groups == 0, f
            elif not per_phase_groups:
                assert md.num_row_groups == 1, f  # tiny: one row group
    # A filtered read returns exactly that phase's rows.
    stream = small / "Bus" / "balance_dual.parquet"
    ds = pads.dataset(stream, format="parquet", partitioning="hive")
    whole = ds.to_table()
    part = ds.to_table(filter=pads.field("phase") == 2)
    assert part.num_rows == whole.column("phase").to_pylist().count(2)
    assert set(part.column("phase").to_pylist()) == {2}


@_NEEDS_GTOPT
@pytest.mark.parametrize("bits", [24, 20])
def test_bits_precision_within_bound(tmp_path: Path, bits: int) -> None:
    case = _write_case(tmp_path / "case")
    full = _nonzero(_solve(case, tmp_path / "full", ("output_precision=full",)))
    trimmed = _nonzero(
        _solve(
            case,
            tmp_path / f"bits{bits}",
            ("output_precision=bits", f"output_mantissa_bits={bits}"),
        )
    )
    assert full
    for stream, tf in full.items():
        tt = trimmed.get(stream)
        if tt is None:
            # every value below the 0.5e-7 zero floor
            assert max(abs(x) for x in tf.column("value").to_pylist()) < 5e-8, stream
            continue
        assert tt.schema.field("value").type == pa.float64()
        joined = tf.join(
            tt, [k for k in _KEYS if k in tf.column_names], right_suffix="_t"
        )
        v = joined.column("value").to_pylist()
        t = joined.column("value_t").to_pylist()
        for x, y in zip(v, t, strict=True):
            if y is None:  # row dropped: stored as 0 below the zero floor
                assert abs(x) < 5e-8, (stream, x)
                continue
            assert abs(x - y) <= abs(x) * 2.0**-bits, (stream, x, y)
