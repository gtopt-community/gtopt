# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Compressed JSON readers are capped by default (json.zst / json.gz bombs)."""

from __future__ import annotations

import gzip
import json
from pathlib import Path

import pytest

from gtopt_shared import json_input as ji
from gtopt_shared.input_limits import ENV_MAX_INPUT_FILE_SIZE, DecompressedSizeError

zstandard = pytest.importorskip("zstandard")

LIMIT = 64 * 1024


def _bomb_doc() -> bytes:
    """A valid JSON document of ~2 MB that compresses to a few KB."""
    return json.dumps({"system": {"name": " " * 2_000_000}}).encode()


def _write(path: Path, data: bytes) -> Path:
    if path.name.endswith(".gz"):
        path.write_bytes(gzip.compress(data))
    else:
        path.write_bytes(zstandard.ZstdCompressor().compress(data))
    return path


@pytest.fixture(name="small_limit", autouse=True)
def fixture_small_limit(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv(ENV_MAX_INPUT_FILE_SIZE, str(LIMIT))


@pytest.mark.parametrize("suffix", [".json.gz", ".json.zst"])
def test_load_json_bomb_raises_without_max_bytes(tmp_path: Path, suffix: str) -> None:
    _write(tmp_path / f"case{suffix}", _bomb_doc())
    with pytest.raises(DecompressedSizeError, match=f"case\\{suffix}"):
        ji.load_json(tmp_path / "case.json")


@pytest.mark.parametrize("suffix", [".json.gz", ".json.zst"])
def test_read_json_bytes_bomb_is_not_a_decode_error(
    tmp_path: Path, suffix: str
) -> None:
    """The cap error is not turned into a JSONDecodeError (zstd branch)."""
    _write(tmp_path / f"case{suffix}", _bomb_doc())
    with pytest.raises(DecompressedSizeError) as info:
        ji.read_json_bytes(tmp_path / f"case{suffix}")
    assert not isinstance(info.value, json.JSONDecodeError)


@pytest.mark.parametrize("suffix", [".json.gz", ".json.zst"])
def test_open_json_text_bomb_raises(tmp_path: Path, suffix: str) -> None:
    _write(tmp_path / f"case{suffix}", _bomb_doc())
    with pytest.raises(DecompressedSizeError):
        with ji.open_json_text(tmp_path / "case.json") as fh:
            fh.read()


def test_explicit_max_bytes_below_global_cap(tmp_path: Path) -> None:
    """An explicit, smaller *max_bytes* keeps its own ValueError."""
    _write(tmp_path / "case.json.zst", b'{"a": "' + b"x" * 1000 + b'"}')
    with pytest.raises(ValueError, match="content exceeds 100 bytes"):
        ji.read_json_bytes(tmp_path / "case.json", max_bytes=100)


@pytest.mark.parametrize("suffix", [".json.gz", ".json.zst"])
def test_compressed_json_under_limit_reads(tmp_path: Path, suffix: str) -> None:
    doc = {"system": {"name": "ok", "bus_array": [{"uid": 1}]}}
    _write(tmp_path / f"case{suffix}", json.dumps(doc).encode())
    assert ji.load_json(tmp_path / "case.json") == doc
    with ji.open_json_binary(tmp_path / "case.json") as fh:
        assert json.loads(fh.read()) == doc


def test_plain_json_not_capped(tmp_path: Path) -> None:
    (tmp_path / "case.json").write_bytes(_bomb_doc())
    assert ji.load_json(tmp_path / "case.json")["system"]["name"].strip() == ""


def test_plain_open_json_text_and_variants(tmp_path: Path) -> None:
    (tmp_path / "case.json").write_text('{"a": 1}', encoding="utf-8")
    _write(tmp_path / "case.json.zst", b'{"a": 2}')
    with ji.open_json_text(tmp_path / "case.json") as fh:
        assert json.loads(fh.read()) == {"a": 1}
    assert ji.json_variants(tmp_path / "case") == [
        tmp_path / "case.json",
        tmp_path / "case.json.zst",
    ]
