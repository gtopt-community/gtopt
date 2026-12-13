# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Decompressed-size cap (gtopt_shared.input_limits) and its use by
gtopt_shared.compressed_open: decompression bombs raise a clear error."""

from __future__ import annotations

import bz2
import gzip
import io
import lzma
import threading
from collections.abc import Callable
from pathlib import Path

import pytest

from gtopt_shared import compressed_open as co
from gtopt_shared.input_limits import (
    DEFAULT_MAX_INPUT_FILE_SIZE,
    ENV_MAX_INPUT_FILE_SIZE,
    DecompressedSizeError,
    LimitedReader,
    SizeBudget,
    limit_stream,
    max_input_file_size,
)

zstandard = pytest.importorskip("zstandard")
lz4_frame = pytest.importorskip("lz4.frame")

#: Bomb size: 2 MB of zeros (a few KB compressed); the tests cap at 64 KiB.
BOMB = b"\0" * 2_000_000
LIMIT = 64 * 1024

CODECS: dict[str, Callable[[bytes], bytes]] = {
    ".gz": gzip.compress,
    ".xz": lzma.compress,
    ".bz2": bz2.compress,
    ".zst": lambda d: zstandard.ZstdCompressor().compress(d),
    ".lz4": lz4_frame.compress,
}


@pytest.fixture(name="small_limit")
def fixture_small_limit(monkeypatch: pytest.MonkeyPatch) -> int:
    monkeypatch.setenv(ENV_MAX_INPUT_FILE_SIZE, str(LIMIT))
    return LIMIT


# ── max_input_file_size ─────────────────────────────────────────────────


@pytest.mark.parametrize(
    ("raw", "expected"),
    [
        ("", DEFAULT_MAX_INPUT_FILE_SIZE),
        ("  ", DEFAULT_MAX_INPUT_FILE_SIZE),
        ("1000", 1000),
        ("2e9", 2_000_000_000),
        ("0", None),
        ("-5", None),
        ("nan", None),
        ("1e30", None),
    ],
)
def test_max_input_file_size_env(raw: str, expected: int | None) -> None:
    assert max_input_file_size({ENV_MAX_INPUT_FILE_SIZE: raw}) == expected


def test_max_input_file_size_default_when_unset() -> None:
    assert max_input_file_size({}) == DEFAULT_MAX_INPUT_FILE_SIZE


def test_max_input_file_size_reads_os_environ(small_limit: int) -> None:
    assert max_input_file_size() == small_limit


def test_max_input_file_size_rejects_garbage() -> None:
    with pytest.raises(ValueError, match="not a number of bytes"):
        max_input_file_size({ENV_MAX_INPUT_FILE_SIZE: "16GiB"})


# ── SizeBudget / LimitedReader ──────────────────────────────────────────


def test_error_message_names_file_limit_and_override() -> None:
    err = DecompressedSizeError("x.csv.zst", 10)
    assert isinstance(err, ValueError)
    assert err.what == "x.csv.zst" and err.limit == 10
    text = str(err)
    assert "x.csv.zst" in text and "10 bytes" in text
    assert ENV_MAX_INPUT_FILE_SIZE in text and "max_input_file_size" in text


def test_budget_unlimited_and_nonpositive() -> None:
    budget = SizeBudget(None, "x")
    budget.consume(10**15)
    budget.consume(0)
    budget.consume(-3)
    assert budget.total == 10**15


def test_budget_is_shared_between_threads() -> None:
    """Exactly ``limit`` single-byte charges succeed across all threads."""
    budget = SizeBudget(1000, "x")
    errors: list[Exception] = []

    def work() -> None:
        try:
            for _ in range(100):
                budget.consume(1)
        except DecompressedSizeError as exc:
            errors.append(exc)

    threads = [threading.Thread(target=work) for _ in range(20)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    # 2000 bytes wanted, 1000 allowed: every failing thread failed once.
    assert len(errors) >= 10
    assert budget.total == 1000 + len(errors)


def test_limited_reader_read_under_limit_and_exact() -> None:
    data = b"abc" * 100
    with limit_stream(io.BytesIO(data), "mem", limit=len(data)) as fh:
        assert fh.read() == data


def test_limited_reader_readall_over_limit() -> None:
    reader = LimitedReader(io.BytesIO(b"x" * 101), SizeBudget(100, "mem"))
    with pytest.raises(DecompressedSizeError, match="mem"):
        reader.readall()
    reader.close()
    reader.close()  # idempotent
    assert reader.closed


def test_limited_reader_readinto_over_limit() -> None:
    reader = LimitedReader(io.BytesIO(b"x" * 101), SizeBudget(100, "mem"))
    buf = bytearray(60)
    assert reader.readinto(buf) == 60
    with pytest.raises(DecompressedSizeError):
        reader.readinto(buf)


def test_limited_reader_seek_tell() -> None:
    raw = io.BytesIO(b"0123456789")
    budget = SizeBudget(8, "mem")
    reader = LimitedReader(raw, budget)
    assert reader.readable() and reader.seekable()
    assert reader.seek(5) == 5 and reader.tell() == 5
    assert budget.total == 5  # forward seek charges the skipped bytes
    reader.seek(0)
    assert budget.total == 5  # backward seek is free
    buf = bytearray(4)
    assert reader.readinto(buf) == 4 and bytes(buf) == b"0123"
    assert budget.total == 5  # re-read below the high-water mark
    with pytest.raises(DecompressedSizeError):
        reader.seek(0, io.SEEK_END)


def test_limit_stream_closes_raw() -> None:
    raw = io.BytesIO(b"abc")
    fh = limit_stream(raw, "mem", limit=10)
    fh.close()
    assert raw.closed


def test_limit_stream_explicit_budget_shared() -> None:
    budget = SizeBudget(5, "both")
    with limit_stream(io.BytesIO(b"abc"), "a", budget=budget) as fh:
        assert fh.read() == b"abc"
    with limit_stream(io.BytesIO(b"abc"), "b", budget=budget) as fh:
        with pytest.raises(DecompressedSizeError, match="both"):
            fh.read()


# ── compressed_open: bombs per codec ────────────────────────────────────


@pytest.mark.parametrize("ext", sorted(CODECS))
def test_compressed_open_bomb_raises(
    tmp_path: Path, small_limit: int, ext: str
) -> None:
    bomb = tmp_path / f"plpbomb.dat{ext}"
    bomb.write_bytes(CODECS[ext](BOMB))
    assert bomb.stat().st_size < 100_000
    with pytest.raises(DecompressedSizeError, match=f"plpbomb.dat\\{ext}") as info:
        with co.compressed_open(bomb) as fh:
            fh.read()
    assert info.value.limit == small_limit


@pytest.mark.parametrize("ext", sorted(CODECS))
def test_open_binary_bomb_raises(tmp_path: Path, small_limit: int, ext: str) -> None:
    (tmp_path / f"x.xls{ext}").write_bytes(CODECS[ext](BOMB))
    with pytest.raises(DecompressedSizeError):
        with co.open_binary(tmp_path / "x.xls") as fh:
            fh.read()
    del small_limit


@pytest.mark.parametrize("ext", sorted(CODECS))
def test_read_text_bomb_raises(tmp_path: Path, small_limit: int, ext: str) -> None:
    (tmp_path / f"x.txt{ext}").write_bytes(CODECS[ext](BOMB))
    with pytest.raises(DecompressedSizeError):
        co.read_text(tmp_path / "x.txt")
    del small_limit


def test_bomb_read_in_lines_raises(tmp_path: Path, small_limit: int) -> None:
    """Line-by-line readers (the PLP parsers) hit the cap as well."""
    (tmp_path / "x.dat.xz").write_bytes(lzma.compress(b"1 2 3\n" * 400_000))
    with pytest.raises(DecompressedSizeError):
        with co.compressed_open(tmp_path / "x.dat.xz") as fh:
            for _ in fh:
                pass
    del small_limit


@pytest.mark.parametrize("ext", sorted(CODECS))
def test_files_under_limit_read_unchanged(
    tmp_path: Path, small_limit: int, ext: str
) -> None:
    text = "line 1\nline 2\n" * 100
    (tmp_path / f"ok.dat{ext}").write_bytes(CODECS[ext](text.encode()))
    assert co.read_text(tmp_path / "ok.dat") == text
    with co.open_binary(tmp_path / "ok.dat") as fh:
        assert fh.read() == text.encode()
    del small_limit


def test_plain_file_is_not_capped(tmp_path: Path, small_limit: int) -> None:
    """Plain files are read as they are on disk (their size is visible)."""
    (tmp_path / "big.dat").write_bytes(b"x" * (small_limit + 10))
    assert len(co.read_text(tmp_path / "big.dat")) == small_limit + 10
    with co.open_binary(tmp_path / "big.dat") as fh:
        assert len(fh.read()) == small_limit + 10


def test_unlimited_env_reads_bomb(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv(ENV_MAX_INPUT_FILE_SIZE, "0")
    (tmp_path / "x.dat.gz").write_bytes(gzip.compress(BOMB))
    with co.open_binary(tmp_path / "x.dat") as fh:
        assert len(fh.read()) == len(BOMB)


def test_open_binary_seekable_for_excel(tmp_path: Path, small_limit: int) -> None:
    """Excel readers seek; the capped stream stays seekable."""
    (tmp_path / "x.xlsx.xz").write_bytes(lzma.compress(b"PK" + b"y" * 1000))
    with co.open_binary(tmp_path / "x.xlsx") as fh:
        assert fh.seekable()
        fh.seek(0, io.SEEK_END)
        assert fh.tell() == 1002
        fh.seek(0)
        assert fh.read(2) == b"PK"
    del small_limit


# ── split parts: one shared budget ──────────────────────────────────────


def test_split_parts_share_one_budget(tmp_path: Path, small_limit: int) -> None:
    """Each part is under the limit, their concatenation is not."""
    part = b"a" * (small_limit // 2 + 100)
    for i in (1, 2, 3):
        (tmp_path / f"s.dat.{i}.xz").write_bytes(lzma.compress(part))
    with pytest.raises(DecompressedSizeError, match="split file, 3 parts"):
        with co.compressed_open(tmp_path / "s.dat.1.xz") as fh:
            fh.read()


def test_split_parts_under_limit(tmp_path: Path, small_limit: int) -> None:
    (tmp_path / "s.dat.1.gz").write_bytes(gzip.compress(b"one\n"))
    (tmp_path / "s.dat.2.zst").write_bytes(
        zstandard.ZstdCompressor().compress(b"two\n")
    )
    (tmp_path / "s.dat.3").write_bytes(b"three\n")
    sentinel = co.resolve_compressed_path(tmp_path / "s.dat")
    with co.compressed_open(sentinel) as fh:
        assert fh.read() == "one\ntwo\nthree\n"
    del small_limit


def test_split_single_part_bomb(tmp_path: Path, small_limit: int) -> None:
    """A lone part goes through the shared-budget path too."""
    (tmp_path / "s.dat.1.bz2").write_bytes(bz2.compress(BOMB))
    with pytest.raises(DecompressedSizeError):
        co._open_split_parts([tmp_path / "s.dat.1.bz2"])  # pylint: disable=protected-access
    del small_limit


def test_decompress_part_default_budget(tmp_path: Path, small_limit: int) -> None:
    (tmp_path / "p.1.gz").write_bytes(gzip.compress(BOMB))
    with pytest.raises(DecompressedSizeError):
        co._decompress_part(tmp_path / "p.1.gz")  # pylint: disable=protected-access
    (tmp_path / "q.1").write_bytes(b"plain")
    assert co._decompress_part(tmp_path / "q.1") == b"plain"  # pylint: disable=protected-access
    del small_limit
