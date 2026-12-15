# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for :mod:`gtopt_shared.output_reader` across every output layout."""

from __future__ import annotations

import logging
from pathlib import Path

import pyarrow as pa
import pyarrow.csv as pacsv
import pyarrow.parquet as pq
import pytest

from gtopt_shared import output_reader as orr
from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream

STEM = "Bus/balance_dual"


def _cells() -> dict[tuple[int, int], pa.Table]:
    """2 scenes x 3 phases; stage == phase, 2 blocks, 2 uids."""
    cells = {}
    for scene in (1, 2):
        for phase in (1, 2, 3):
            rows = [
                (
                    scene,
                    phase,
                    block,
                    uid,
                    float(scene * 100 + phase * 10 + block + uid / 10),
                )
                for uid in (7, 9)
                for block in (phase * 2 - 1, phase * 2)
            ]
            cells[(scene, phase)] = long_table(rows)
    return cells


def _sorted(table: pa.Table) -> pa.Table:
    keys = ["scene", "phase", "scenario", "stage", "block", "uid"]
    return table.sort_by([(k, "ascending") for k in keys])


FORMATS = [("parquet", None), ("csv", None), ("csv", "zstd"), ("csv", "gzip")]


@pytest.mark.parametrize("layout", LAYOUTS)
@pytest.mark.parametrize(("fmt", "codec"), FORMATS)
def test_read_stream_same_rows_every_layout(
    tmp_path: Path, layout: str, fmt: str, codec: str | None
) -> None:
    write_stream(tmp_path, STEM, _cells(), layout=layout, fmt=fmt, codec=codec)
    table = orr.read_stream(tmp_path, STEM)
    assert table is not None
    assert table.column_names == [
        "scenario",
        "stage",
        "block",
        "uid",
        "value",
        "phase",
        "scene",
    ]
    for name in ("scenario", "stage", "block", "uid", "phase", "scene"):
        assert table.schema.field(name).type == pa.int32()
    assert table.num_rows == 2 * 3 * 2 * 2

    ref_dir = tmp_path.parent / f"{tmp_path.name}_ref"
    write_stream(ref_dir, STEM, _cells(), layout="per_phase", fmt="parquet")
    ref = orr.read_stream(ref_dir, STEM)
    assert ref is not None
    got = _sorted(table)
    want = _sorted(ref)
    assert got.drop(["value"]).equals(want.drop(["value"]))
    assert got.column("value").cast(pa.float64()).to_pylist() == pytest.approx(
        want.column("value").cast(pa.float64()).to_pylist(), rel=1e-6
    )


@pytest.mark.parametrize("layout", LAYOUTS)
def test_filters_push_down(tmp_path: Path, layout: str) -> None:
    write_stream(tmp_path, STEM, _cells(), layout=layout)
    one_cell = orr.read_stream(tmp_path, STEM, scene=2, phase=3)
    assert one_cell is not None
    assert set(one_cell.column("scene").to_pylist()) == {2}
    assert set(one_cell.column("phase").to_pylist()) == {3}
    assert one_cell.num_rows == 4

    lmp_map = orr.read_stream(tmp_path, STEM, block=3)  # all buses one block
    assert lmp_map is not None
    assert set(lmp_map.column("block").to_pylist()) == {3}
    assert lmp_map.num_rows == 2 * 2  # 2 scenes x 2 uids

    element = orr.read_stream(tmp_path, STEM, uid=[9], scene=[1, 2])
    assert element is not None
    assert set(element.column("uid").to_pylist()) == {9}
    assert element.num_rows == 12

    cols = orr.read_stream(tmp_path, STEM, columns=["uid", "value", "nope"])
    assert cols is not None
    assert cols.column_names == ["uid", "value"]

    frame = orr.read_stream_pandas(tmp_path, STEM, stage=2)
    assert frame is not None
    assert str(frame["phase"].dtype) == "int32"
    assert str(frame["scene"].dtype) == "int32"
    assert set(frame["stage"]) == {2}


@pytest.mark.parametrize("layout", LAYOUTS)
@pytest.mark.parametrize(("fmt", "codec"), FORMATS)
def test_find_and_layout(
    tmp_path: Path, layout: str, fmt: str, codec: str | None
) -> None:
    write_stream(tmp_path, STEM, _cells(), layout=layout, fmt=fmt, codec=codec)
    ref = orr.find_stream(tmp_path, STEM)
    assert ref is not None
    assert ref.layout == layout
    if fmt == "parquet":
        assert ref.kind == "parquet_dataset"
    else:
        assert ref.kind == "csv_shards"
        assert len(ref.paths) == (2 if layout == "per_scene" else 6)
    assert orr.detect_layout(tmp_path) == layout
    assert orr.list_streams(tmp_path) == [STEM]
    assert orr.find_stream(tmp_path, "Bus/theta_sol") is None
    assert orr.read_stream(tmp_path, "Bus/theta_sol") is None
    assert orr.read_stream_pandas(tmp_path, "Bus/theta_sol") is None


def test_flat_files_and_list(tmp_path: Path) -> None:
    flat = long_table([(1, 1, 1, 3, 2.5)])
    (tmp_path / "Generator").mkdir()
    pq.write_table(flat, tmp_path / "Generator" / "generation_sol.parquet")
    pacsv.write_csv(flat, tmp_path / "Generator" / "srmc_sol.csv")
    (tmp_path / "Generator" / "notes.txt").write_text("x")
    (tmp_path / "Generator" / "scratch").mkdir()
    (tmp_path / "solution.csv").write_text("scene,phase\n")
    write_stream(tmp_path, STEM, _cells(), layout="per_scene")
    assert orr.list_streams(tmp_path) == [
        STEM,
        "Generator/generation_sol",
        "Generator/srmc_sol",
    ]
    assert orr.find_stream(tmp_path, "Generator/generation_sol").kind == "parquet_file"  # type: ignore[union-attr]
    assert orr.find_stream(tmp_path, "Generator/srmc_sol").kind == "csv_file"  # type: ignore[union-attr]
    table = orr.read_stream(tmp_path, "Generator/generation_sol")
    assert table is not None
    assert table.column("phase").null_count == 1
    assert orr.find_stream(tmp_path, "Generator/srmc_sol").layout == "flat"  # type: ignore[union-attr]
    assert orr.detect_layout(tmp_path) == "per_scene"
    assert orr.list_streams(tmp_path / "missing") == []
    assert orr.detect_layout(tmp_path / "missing") is None


def test_mixed_layouts_detected(tmp_path: Path) -> None:
    write_stream(tmp_path, STEM, _cells(), layout="per_scene")
    write_stream(tmp_path, "Bus/theta_sol", _cells(), layout="per_phase")
    assert orr.detect_layout(tmp_path) == "mixed"
    # Both phase kinds inside one dataset dir.
    mixed = tmp_path / "m"
    write_stream(mixed, STEM, _cells(), layout="per_scene")
    write_stream(mixed, STEM, {(9, 1): _cells()[(1, 1)]}, layout="per_phase")
    ref = orr.find_stream(mixed, STEM)
    assert ref is not None and ref.layout == "mixed"
    csv_mixed = tmp_path / "c"
    write_stream(csv_mixed, STEM, _cells(), layout="per_scene", fmt="csv")
    write_stream(
        csv_mixed, STEM, {(9, 1): _cells()[(1, 1)]}, layout="per_phase", fmt="csv"
    )
    ref = orr.find_stream(csv_mixed, STEM)
    assert ref is not None and ref.layout == "mixed"


def test_streams_in_different_layouts_still_read(tmp_path: Path) -> None:
    """Two streams in two layouts is legal (each one is consistent)."""
    write_stream(tmp_path, STEM, _cells(), layout="per_scene")
    write_stream(tmp_path, "Bus/theta_sol", _cells(), layout="per_phase")
    for stem in (STEM, "Bus/theta_sol"):
        table = orr.read_stream(tmp_path, stem)
        assert table is not None and table.num_rows == 2 * 3 * 2 * 2


@pytest.mark.parametrize("fmt", ["parquet", "csv"])
def test_one_stream_in_both_layouts_raises(tmp_path: Path, fmt: str) -> None:
    """A rerun with another output_partition into the same directory."""
    write_stream(tmp_path, STEM, _cells(), layout="per_phase", fmt=fmt)
    write_stream(tmp_path, STEM, _cells(), layout="per_scene", fmt=fmt)
    with pytest.raises(orr.MixedLayoutError) as info:
        orr.read_stream(tmp_path, STEM)
    msg = str(info.value)
    assert STEM in msg
    assert "per_phase" in msg and "per_scene" in msg
    assert "empty output directory" in msg
    assert info.value.stem == STEM
    assert isinstance(info.value, ValueError)
    with pytest.raises(orr.MixedLayoutError):
        orr.open_stream(tmp_path, STEM)
    with pytest.raises(orr.MixedLayoutError):
        orr.open_results(tmp_path).read(STEM)
    # Detection alone never raises.
    assert orr.detect_layout(tmp_path) == "mixed"


def test_empty_dataset_dir_counts_as_per_phase(tmp_path: Path) -> None:
    (tmp_path / "Bus" / "balance_dual.parquet").mkdir(parents=True)
    ref = orr.find_stream(tmp_path, STEM)
    assert ref is not None and ref.layout == "per_phase"


def test_wide_legacy_columns_pass_through(tmp_path: Path) -> None:
    wide = pa.table(
        {
            "scenario": pa.array([1], pa.int64()),
            "stage": pa.array([1], pa.int64()),
            "block": pa.array([1], pa.int64()),
            "uid:3": pa.array([1.0]),
        }
    )
    (tmp_path / "Bus").mkdir()
    pq.write_table(wide, tmp_path / "Bus" / "balance_dual.parquet")
    table = orr.read_stream(tmp_path, STEM)
    assert table is not None
    assert table.column_names == [
        "scenario",
        "stage",
        "block",
        "uid:3",
        "phase",
        "scene",
    ]
    assert table.schema.field("scenario").type == pa.int32()


def test_unreadable_stream_warns(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    bad = tmp_path / "Bus" / "balance_dual.parquet"
    bad.parent.mkdir(parents=True)
    bad.write_bytes(b"not parquet")
    with caplog.at_level(logging.WARNING):
        assert orr.open_stream(tmp_path, STEM) is None
    assert "cannot open" in caplog.text


@pytest.mark.parametrize(
    ("path", "key"),
    [
        ("Bus/balance_dual.parquet/scene=1/phase=2/part.parquet", "Bus/balance_dual"),
        ("Bus/balance_dual.parquet/scene=1/part.parquet", "Bus/balance_dual"),
        ("Bus/balance_dual.parquet/scene=1/part.parquet.gtseal", "Bus/balance_dual"),
        ("Bus/balance_dual_s1_p2.csv", "Bus/balance_dual"),
        ("Bus/balance_dual_s12.csv.zst", "Bus/balance_dual"),
        ("Bus/balance_dual_s1_p2.csv.gz.gtseal", "Bus/balance_dual"),
        ("Bus/balance_dual.parquet", "Bus/balance_dual"),
        ("Bus/balance_dual.csv", "Bus/balance_dual"),
        ("results/Bus/balance_dual_s1.csv", "Bus/balance_dual"),
        ("balance_dual.parquet/scene=1/part.parquet", "balance_dual"),
        ("balance_dual.csv", "balance_dual"),
        ("solution.json", None),
        ("", None),
    ],
)
def test_stream_key(path: str, key: str | None) -> None:
    assert orr.stream_key(path) == key


def test_split_shard_and_hive_parts() -> None:
    assert orr.split_shard("x_sol_s3_p4.csv.zst") == ("x_sol", 3, 4)
    assert orr.split_shard("x_sol_s3.csv") == ("x_sol", 3, None)
    assert orr.split_shard("x_sol.csv") == ("x_sol", None, None)
    assert orr.split_shard("x_sol.parquet") == ("x_sol", None, None)
    assert orr.hive_parts("a/x.parquet/scene=2/phase=5/part.parquet") == {
        "scene": 2,
        "phase": 5,
    }
    assert orr.hive_parts("a/x.parquet/scene=2/part.parquet") == {"scene": 2}
    assert orr.strip_csv_ext("a.txt") is None


def test_build_filter_ignores_missing_columns() -> None:
    schema = pa.schema([("uid", pa.int32())])
    assert orr.build_filter(schema, scene=1) is None
    assert orr.build_filter(schema) is None
    assert orr.build_filter(schema, uid=[1, 2]) is not None


@pytest.mark.parametrize("layout", LAYOUTS)
def test_output_dir_handle(tmp_path: Path, layout: str) -> None:
    write_stream(tmp_path, STEM, _cells(), layout=layout)
    res = orr.open_results(tmp_path)
    assert res.streams() == [STEM]
    assert res.has(STEM)
    assert not res.has("Bus/x")
    assert res.find(STEM) is not None
    assert res.dataset(STEM) is res.dataset(STEM)  # cached
    assert res.layout == layout
    table = res.read(STEM, phase=2, columns=["uid", "phase"])
    assert table is not None
    assert table.column_names == ["uid", "phase"]
    assert set(table.column("phase").to_pylist()) == {2}
    frame = res.read_pandas(STEM, scene=1)
    assert frame is not None and set(frame["scene"]) == {1}
    assert res.read("Bus/x") is None
    assert res.read_pandas("Bus/x") is None


def test_empty_cells_per_scene(tmp_path: Path) -> None:
    cells = {(1, 1): long_table([]), (1, 2): long_table([(1, 2, 3, 4, 1.0)])}
    write_stream(tmp_path, STEM, cells, layout="per_scene")
    table = orr.read_stream(tmp_path, STEM)
    assert table is not None and table.num_rows == 1
    assert (
        pq.ParquetFile(
            tmp_path / "Bus/balance_dual.parquet/scene=1/part.parquet"
        ).num_row_groups
        == 1
    )


def test_legacy_parquet_shards(tmp_path: Path) -> None:
    (tmp_path / "Bus").mkdir()
    for scene, phase in ((1, 1), (1, 2)):
        pq.write_table(
            _cells()[(scene, phase)],
            tmp_path / "Bus" / f"balance_dual_s{scene}_p{phase}.parquet",
        )
    (tmp_path / "Bus" / "balance_dual_s9_p9.parquet").mkdir()  # not a file
    ref = orr.find_stream(tmp_path, STEM)
    assert ref is not None and ref.kind == "parquet_shards"
    assert ref.layout == "per_phase"
    table = orr.read_stream(tmp_path, STEM, phase=2)
    assert table is not None and table.num_rows == 4
    assert set(table.column("scene").to_pylist()) == {1}


def test_csv_shards_are_one_fragment(tmp_path: Path) -> None:
    write_stream(tmp_path, STEM, _cells(), layout="per_phase", fmt="csv")
    dataset = orr.open_stream(tmp_path, STEM)
    assert dataset is not None
    assert len(list(dataset.get_fragments())) == 1
