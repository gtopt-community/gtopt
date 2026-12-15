# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Compressed JSON input: resolver precedence, readers, directory globbing."""

from __future__ import annotations

import gzip
import json
import logging
from pathlib import Path

import pytest

from gtopt_shared import json_input as ji
from gtopt_shared.committed_csv import zstd_compress
from gtopt_shared.compressed_variants import (
    existing_variants,
    resolve_variant,
    variant_stem,
    variant_suffixes,
)

_DOC = {"options": {"demand_fail_cost": 1000}, "system": {"name": "é"}}
_TEXT = json.dumps(_DOC, indent=2, ensure_ascii=False)


def _write(path: Path, text: str = _TEXT) -> Path:
    raw = text.encode()
    if path.name.endswith(".zst"):
        path.write_bytes(zstd_compress(raw))
    elif path.name.endswith(".gz"):
        path.write_bytes(gzip.compress(raw))
    else:
        path.write_bytes(raw)
    return path


def test_suffixes_and_names():
    assert ji.JSON_VARIANT_SUFFIXES == (".json", ".json.gz", ".json.zst")
    assert variant_suffixes(".csv") == (".csv", ".csv.gz", ".csv.zst")
    assert ji.json_stem("d/x.json.zst") == Path("d/x")
    assert ji.json_stem("d/x.json") == Path("d/x")
    assert ji.json_stem("d/x.csv") is None
    assert ji.json_stem(".json") is None
    assert ji.is_json_name("a.json.gz")
    assert not ji.is_json_name("a.parquet")
    assert ji.is_compressed_json_name("a.json.zst")
    assert not ji.is_compressed_json_name("a.json")
    assert not ji.is_compressed_json_name(".json.zst")
    assert ji.logical_json_path("d/x.json.gz") == Path("d/x.json")
    assert ji.logical_json_path("d/x.txt") == Path("d/x.txt")


@pytest.mark.parametrize("suffix", [".json.zst", ".json.gz"])
def test_named_json_falls_back_to_compressed(tmp_path, suffix):
    _write(tmp_path / f"case{suffix}")
    assert ji.resolve_json_path(tmp_path / "case.json") == tmp_path / f"case{suffix}"
    assert ji.load_json(tmp_path / "case.json") == _DOC
    assert ji.read_json_text(tmp_path / "case.json") == _TEXT
    with ji.open_json_text(tmp_path / "case.json") as fh:
        assert json.load(fh) == _DOC


def test_plain_wins_then_gz_then_zst_and_warns(tmp_path, caplog):
    _write(tmp_path / "c.json", '{"v": 1}')
    _write(tmp_path / "c.json.gz", '{"v": 2}')
    _write(tmp_path / "c.json.zst", '{"v": 3}')
    with caplog.at_level(logging.WARNING, logger="gtopt_shared.json_input"):
        assert ji.load_json(tmp_path / "c.json") == {"v": 1}
    assert "c.json.gz" in caplog.text and "c.json.zst" in caplog.text
    (tmp_path / "c.json").unlink()
    assert ji.load_json(tmp_path / "c.json") == {"v": 2}
    # An explicit compressed name is read as given.
    assert ji.load_json(tmp_path / "c.json.zst") == {"v": 3}


def test_missing_and_non_json_names(tmp_path):
    assert ji.resolve_json_path(tmp_path / "none.json") == tmp_path / "none.json"
    assert ji.resolve_json_path(tmp_path / "x.txt") == tmp_path / "x.txt"
    assert ji.find_json_file(tmp_path / "none") is None
    with pytest.raises(FileNotFoundError):
        ji.load_json(tmp_path / "none.json")


def test_find_json_file_bare_stem(tmp_path):
    _write(tmp_path / "case.json.zst")
    assert ji.find_json_file(tmp_path / "case") == tmp_path / "case.json.zst"
    assert ji.find_json_file(tmp_path / "case.json") == tmp_path / "case.json.zst"
    other = _write(tmp_path / "data.bin", "{}")
    assert ji.find_json_file(other) == other


def test_json_files_in(tmp_path):
    _write(tmp_path / "a.json")
    _write(tmp_path / "a.json.zst")
    _write(tmp_path / "b.json.gz")
    _write(tmp_path / "c.json.zst")
    (tmp_path / "d.json.zst").mkdir()
    _write(tmp_path / "e.csv", "x\n")
    got = ji.json_files_in(tmp_path)
    assert got == [tmp_path / "a.json", tmp_path / "b.json.gz", tmp_path / "c.json.zst"]
    assert ji.json_files_in(tmp_path, "b*") == [tmp_path / "b.json.gz"]


def test_load_json_kwargs_and_bom(tmp_path):
    _write(tmp_path / "k.json.zst", '{"b": 1, "a": 2}')
    pairs = ji.load_json(tmp_path / "k.json", object_pairs_hook=list)
    assert pairs == [("b", 1), ("a", 2)]
    (tmp_path / "bom.json.gz").write_bytes(gzip.compress(b'\xef\xbb\xbf{"a": 1}'))
    assert ji.load_json(tmp_path / "bom.json") == {"a": 1}


def test_corrupt_compressed_json_raises(tmp_path):
    (tmp_path / "bad.json.zst").write_bytes(b"not zstd")
    with pytest.raises(json.JSONDecodeError, match="cannot decompress"):
        ji.load_json(tmp_path / "bad.json")


def test_generic_variants(tmp_path):
    sfx = variant_suffixes(".txt")
    (tmp_path / "t.txt.zst").write_bytes(b"x")
    assert variant_stem(tmp_path / "t.txt.zst", sfx) == tmp_path / "t"
    assert existing_variants(tmp_path / "t", sfx) == [tmp_path / "t.txt.zst"]
    assert resolve_variant(tmp_path / "t.txt", sfx, "TXT") == tmp_path / "t.txt.zst"


def test_corrupt_gz_json_raises_oserror(tmp_path):
    (tmp_path / "bad.json.gz").write_bytes(b"not gzip")
    with pytest.raises(OSError):
        ji.load_json(tmp_path / "bad.json")


@pytest.mark.parametrize("name", ["cap.json", "cap.json.zst", "cap.json.gz"])
def test_max_bytes_caps_decompressed_size(tmp_path, name):
    big = json.dumps({"x": "a" * 8000})
    _write(tmp_path / name, big)
    with pytest.raises(ValueError, match="exceeds 4096 bytes"):
        ji.load_json(tmp_path / name, max_bytes=4096)
    assert ji.load_json(tmp_path / name, max_bytes=len(big)) == {"x": "a" * 8000}
    assert ji.read_json_text(tmp_path / name, max_bytes=len(big)) == big
