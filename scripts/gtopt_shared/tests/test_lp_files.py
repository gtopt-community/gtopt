# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for gtopt_shared.lp_files (compressed LP / MPS model-file names)."""

from __future__ import annotations

import gzip
from pathlib import Path

import pytest
import zstandard

from gtopt_shared.input_limits import ENV_MAX_INPUT_FILE_SIZE, DecompressedSizeError
from gtopt_shared.lp_files import (
    glob_model_files,
    is_model_file,
    model_codec,
    model_stem,
    open_model_text,
    read_model_text,
    split_model_name,
)

_LP = "\\ tiny\nMinimize\n obj: x\nSubject To\n c1: x >= 1\nEnd\n"


def _write_variants(tmp_path: Path, stem: str = "m") -> dict[str, Path]:
    plain = tmp_path / f"{stem}.lp"
    plain.write_text(_LP, encoding="utf-8")
    zst = tmp_path / f"{stem}_z.lp.zst"
    zst.write_bytes(zstandard.ZstdCompressor().compress(_LP.encode()))
    gz = tmp_path / f"{stem}_g.lp.gz"
    gz.write_bytes(gzip.compress(_LP.encode()))
    return {"plain": plain, "zst": zst, "gz": gz}


@pytest.mark.parametrize(
    ("name", "expected"),
    [
        ("error_0.lp", ("error_0", ".lp", "")),
        ("error_0.lp.zst", ("error_0", ".lp", ".zst")),
        ("error_0.lp.gz", ("error_0", ".lp", ".gz")),
        ("error_0.lp.gzip", ("error_0", ".lp", ".gzip")),
        ("model.mps", ("model", ".mps", "")),
        ("model.mps.zst", ("model", ".mps", ".zst")),
        ("model.MPS.GZ", ("model", ".MPS", ".GZ")),
        ("a.b.lp.zst", ("a.b", ".lp", ".zst")),
    ],
)
def test_split_model_name(name: str, expected: tuple[str, str, str]) -> None:
    assert split_model_name(name) == expected
    assert is_model_file(Path(name))
    assert model_stem(name) == expected[0]


@pytest.mark.parametrize(
    "name", ["x.txt", "x.zst", ".lp", "x.lp.xz", "x.json.gz", "lp", "x.lpx"]
)
def test_split_model_name_rejects(name: str) -> None:
    assert split_model_name(name) is None
    assert not is_model_file(name)


def test_split_model_name_kinds() -> None:
    assert split_model_name("m.mps.zst", kinds=(".lp",)) is None
    assert split_model_name("m.lp.zst", kinds=(".lp",)) == ("m", ".lp", ".zst")


def test_model_stem_fallback() -> None:
    assert model_stem("report.txt") == "report"


@pytest.mark.parametrize(
    ("name", "codec"),
    [("a.lp", ""), ("a.lp.zst", "zstd"), ("a.lp.gz", "gzip"), ("a.LP.GZIP", "gzip")],
)
def test_model_codec(name: str, codec: str) -> None:
    assert model_codec(name) == codec


def test_read_model_text_all_codecs(tmp_path: Path) -> None:
    for path in _write_variants(tmp_path).values():
        assert read_model_text(path) == _LP
        with open_model_text(path) as fh:
            assert fh.readline() == "\\ tiny\n"


def test_read_model_text_size_cap(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    paths = _write_variants(tmp_path)
    monkeypatch.setenv(ENV_MAX_INPUT_FILE_SIZE, "8")
    for key in ("zst", "gz"):
        with pytest.raises(DecompressedSizeError):
            read_model_text(paths[key])


def test_glob_model_files(tmp_path: Path) -> None:
    assert glob_model_files(tmp_path / "missing") == []
    for name in (
        "error_0.lp",
        "error_1.lp.zst",
        "error_2.lp.gz",
        "error_3.lp.gzip",
        "error_4.mps.zst",
        "error_5.lp.xz",
        "error_6.lp.tmp",
        "model.lp.zst",
        "notes.txt",
    ):
        (tmp_path / name).write_bytes(b"x")
    names = [p.name for p in glob_model_files(tmp_path, "error*")]
    assert names == ["error_0.lp", "error_1.lp.zst", "error_2.lp.gz", "error_3.lp.gzip"]
    every_lp = [p.name for p in glob_model_files(tmp_path)]
    assert "model.lp.zst" in every_lp and "error_4.mps.zst" not in every_lp
    both = [p.name for p in glob_model_files(tmp_path, kinds=(".lp", ".mps"))]
    assert "error_4.mps.zst" in both
    assert len(both) == len(set(both))
