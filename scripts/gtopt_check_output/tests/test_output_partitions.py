# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""check_output readers give the same answers for every output layout."""

from __future__ import annotations

from pathlib import Path

import pyarrow as pa
import pytest

from gtopt_check_output import _reader, _sealed
from gtopt_check_output._loss_exposure import _fragment_key, _group_fragments
from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream


def _cells(seed: float) -> dict[tuple[int, int], pa.Table]:
    return {
        (scene, phase): long_table(
            [
                (scene, phase, block, uid, seed + scene + phase * 0.5 + block + uid)
                for uid in (1, 2)
                for block in (2 * phase - 1, 2 * phase)
            ]
        )
        for scene in (1, 2)
        for phase in (1, 2)
    }


VARIANTS = [
    (layout, fmt, codec)
    for layout in LAYOUTS
    for fmt, codec in (("parquet", None), ("csv", None), ("csv", "zstd"))
]


def _write(root: Path, layout: str, fmt: str, codec: str | None) -> None:
    write_stream(
        root,
        "Generator/generation_sol",
        _cells(10.0),
        layout=layout,
        fmt=fmt,
        codec=codec,
    )
    write_stream(
        root, "Generator/srmc_sol", _cells(1.0), layout=layout, fmt=fmt, codec=codec
    )


@pytest.fixture(name="reference")
def _reference(tmp_path_factory: pytest.TempPathFactory) -> dict[str, float]:
    root = tmp_path_factory.mktemp("ref")
    _write(root, "per_phase", "parquet", None)
    gen = _reader.open_dataset(root, "Generator/generation_sol")
    srmc = _reader.open_dataset(root, "Generator/srmc_sol")
    durations = {b: 2.0 for b in range(1, 5)}
    frame = _reader.read_table(root, "Generator/generation_sol")
    assert frame is not None
    return {
        "pairwise": _reader.streaming_pairwise_weighted_sum(gen, srmc, durations),
        "sum": _reader.streaming_uid_sum(gen),
        "rows": float(len(frame)),
        "total": float(frame["value"].sum()),
    }


@pytest.mark.parametrize(("layout", "fmt", "codec"), VARIANTS)
def test_readers_agree(
    tmp_path: Path,
    reference: dict[str, float],
    layout: str,
    fmt: str,
    codec: str | None,
) -> None:
    _write(tmp_path, layout, fmt, codec)
    gen = _reader.open_dataset(tmp_path, "Generator/generation_sol")
    srmc = _reader.open_dataset(tmp_path, "Generator/srmc_sol")
    assert gen is not None and srmc is not None
    durations = {b: 2.0 for b in range(1, 5)}
    assert _reader.streaming_pairwise_weighted_sum(
        gen, srmc, durations
    ) == pytest.approx(reference["pairwise"])
    assert _reader.streaming_uid_sum(gen) == pytest.approx(reference["sum"])
    frame = _reader.read_table(tmp_path, "Generator/generation_sol")
    assert frame is not None
    assert len(frame) == reference["rows"]
    assert frame["value"].sum() == pytest.approx(reference["total"])
    assert {"scene", "phase"} <= set(frame.columns)
    # Hive fragments group per (scene, phase) under per_phase, per scene
    # under per_scene; CSV is decoded into one in-memory fragment.
    expected = {"per_phase": 4, "per_scene": 2}[layout] if fmt == "parquet" else 1
    assert len(_group_fragments(gen)) == expected
    assert _reader.read_table(tmp_path, "Generator/missing_sol") is None


class _Frag:  # pylint: disable=too-few-public-methods
    def __init__(self, path: str) -> None:
        self.path = path


@pytest.mark.parametrize(
    ("path", "key"),
    [
        (
            "/o/G/x_sol.parquet/scene=1/phase=2/part.parquet",
            "scene=1/phase=2/part.parquet",
        ),
        ("/o/G/x_sol.parquet/scene=1/part.parquet", "scene=1/part.parquet"),
        ("/o/G/x_sol_s3_p4.csv", "s3_p4"),
        ("/o/G/x_sol_s3.csv.zst", "s3"),
        ("/o/G/x_sol.csv", ""),
    ],
)
def test_fragment_cell_key(path: str, key: str) -> None:
    assert _reader.fragment_cell_key(_Frag(path)) == key
    assert _fragment_key(_Frag(path)) == key
    assert _reader.fragment_cell_key(object()) == ""


def test_sealed_shard_discovery_both_layouts(tmp_path: Path) -> None:
    gen = tmp_path / "Generator"
    gen.mkdir()
    for name in (
        "x_sol_s1_p1.csv.gtseal",
        "x_sol_s2.csv.gtseal",
        "x_solar_s1.csv.gtseal",
        "x_sol_s1.csv.zst.gtseal",
    ):
        (gen / name).write_bytes(b"")
    files = _sealed.stream_files(tmp_path, "Generator/x_sol")
    assert files is not None
    assert sorted(p.name for p in files) == [
        "x_sol_s1_p1.csv.gtseal",
        "x_sol_s2.csv.gtseal",
    ]
    base = tmp_path / "Generator" / "x_sol.parquet"
    assert _sealed._hive_parts(gen / "x_sol_s2.csv.gtseal", base) == {"scene": 2}  # pylint: disable=protected-access
    assert _sealed._hive_parts(gen / "x_sol_s2_p5.csv.gtseal", base) == {
        "scene": 2,
        "phase": 5,
    }  # pylint: disable=protected-access
    assert not _sealed._hive_parts(gen / "x_sol.csv.gtseal", base)  # pylint: disable=protected-access
    assert _sealed._hive_parts(base / "scene=3" / "part.parquet.gtseal", base) == {
        "scene": 3
    }  # pylint: disable=protected-access
