# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Compressed CSV / Parquet table readers are capped (csv.zst bombs)."""

from __future__ import annotations

import gzip
import io
import lzma
from pathlib import Path

import pytest

from gtopt_shared import committed_csv as cc
from gtopt_shared.field_sched import read_table_file
from gtopt_shared.input_limits import ENV_MAX_INPUT_FILE_SIZE, DecompressedSizeError

pd = pytest.importorskip("pandas")
zstandard = pytest.importorskip("zstandard")

LIMIT = 64 * 1024


def _bomb_csv() -> bytes:
    """~2 MB of CSV rows that compress to a few KB."""
    return b"uid,value\n" + b"1,0\n" * 500_000


def _zst(data: bytes) -> bytes:
    return zstandard.ZstdCompressor().compress(data)


@pytest.fixture(name="small_limit", autouse=True)
def fixture_small_limit(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv(ENV_MAX_INPUT_FILE_SIZE, str(LIMIT))


@pytest.mark.parametrize(
    ("suffix", "pack"),
    [(".csv.zst", _zst), (".csv.gz", gzip.compress), (".csv.xz", lzma.compress)],
)
def test_read_csv_frame_bomb_raises(tmp_path: Path, suffix: str, pack) -> None:
    (tmp_path / f"x{suffix}").write_bytes(pack(_bomb_csv()))
    with pytest.raises(DecompressedSizeError, match=f"x\\{suffix}"):
        cc.read_csv_frame(tmp_path / "x.csv")


def test_read_csv_frame_compressed_under_limit(tmp_path: Path) -> None:
    (tmp_path / "x.csv.zst").write_bytes(_zst(b"uid,value\n1,2.5\n2,3.5\n"))
    df = cc.read_csv_frame(tmp_path / "x.csv")
    assert df["value"].tolist() == [2.5, 3.5]


def test_read_csv_frame_plain_by_path(tmp_path: Path) -> None:
    (tmp_path / "x.csv").write_bytes(_bomb_csv())
    assert len(cc.read_csv_frame(tmp_path / "x.csv")) == 500_000


def test_open_csv_text_and_dicts_bomb_raise(tmp_path: Path) -> None:
    (tmp_path / "x.csv.zst").write_bytes(_zst(_bomb_csv()))
    with pytest.raises(DecompressedSizeError):
        cc.read_csv_dicts(tmp_path / "x.csv")
    with pytest.raises(DecompressedSizeError):
        cc.read_csv_text(tmp_path / "x.csv")


def test_store_for_commit_bomb_raises(tmp_path: Path) -> None:
    (tmp_path / "x.csv.gz").write_bytes(gzip.compress(_bomb_csv()))
    with pytest.raises(DecompressedSizeError):
        cc.store_for_commit(tmp_path / "x.csv.gz")
    assert (tmp_path / "x.csv.gz").exists()  # nothing removed on failure


def test_zstd_decompress_capped() -> None:
    assert cc.zstd_decompress(_zst(b"abc")) == b"abc"
    with pytest.raises(DecompressedSizeError, match="zstd data"):
        cc.zstd_decompress(_zst(_bomb_csv()))


def test_read_table_file_csv_zst_bomb(tmp_path: Path) -> None:
    path = tmp_path / "Generator" / "pmax.csv.zst"
    path.parent.mkdir()
    path.write_bytes(_zst(_bomb_csv()))
    with pytest.raises(DecompressedSizeError):
        read_table_file(path)


def test_read_table_file_parquet_zst_bomb(tmp_path: Path) -> None:
    buf = io.BytesIO()
    pd.DataFrame({"uid": range(400_000), "value": [0.0] * 400_000}).to_parquet(
        buf, compression=None, use_dictionary=False
    )
    raw = buf.getvalue()
    assert len(raw) > LIMIT
    (tmp_path / "pmax.parquet.zst").write_bytes(_zst(raw))
    with pytest.raises(DecompressedSizeError):
        read_table_file(tmp_path / "pmax.parquet.zst")
