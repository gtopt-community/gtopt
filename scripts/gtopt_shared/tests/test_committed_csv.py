# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Committed CSV files: size rule, resolver, compressed readers."""

from __future__ import annotations

import bz2
import gzip
import io
import logging
from pathlib import Path

import pandas as pd
import pytest

from gtopt_shared import committed_csv as cc
from gtopt_shared.field_sched import (
    TABLE_EXTENSIONS_CSV,
    TABLE_EXTENSIONS_PARQUET,
    find_table_file,
    read_table_file,
)

_TEXT = 'uid,name,value\n1,a,1.5\n2,"b,c",2\n'


def _zst(text: str) -> bytes:
    return cc.zstd_compress(text.encode())


def test_constants():
    assert cc.MIN_ZST_BYTES == 4096
    assert cc.ZSTD_LEVEL == 19
    assert ".csv.zst" not in cc.FORBIDDEN_CSV_SUFFIXES
    assert cc.CSV_VARIANT_SUFFIXES[0] == ".csv"


def test_csv_stem():
    assert cc.csv_stem(Path("d/x.csv")) == Path("d/x")
    assert cc.csv_stem(Path("d/x.csv.zst")) == Path("d/x")
    assert cc.csv_stem(Path("d/x.csv.gz")) == Path("d/x")
    assert cc.csv_stem(Path("d/x.parquet")) is None
    assert cc.csv_stem(Path(".csv")) is None


def test_resolve_named_csv_to_zst(tmp_path):
    (tmp_path / "a.csv.zst").write_bytes(_zst(_TEXT))
    assert cc.resolve_csv_path(tmp_path / "a.csv") == tmp_path / "a.csv.zst"
    assert cc.read_csv_text(tmp_path / "a.csv") == _TEXT
    rows = cc.read_csv_dicts(tmp_path / "a.csv")
    assert rows[1]["name"] == "b,c"
    df = cc.read_csv_frame(tmp_path / "a.csv")
    assert list(df["value"]) == [1.5, 2.0]


def test_resolve_plain_wins_and_warns(tmp_path, caplog):
    (tmp_path / "b.csv").write_text("x\n1\n", encoding="utf-8")
    (tmp_path / "b.csv.zst").write_bytes(_zst("x\n2\n"))
    with caplog.at_level(logging.WARNING, logger="gtopt_shared.committed_csv"):
        assert cc.resolve_csv_path(tmp_path / "b.csv") == tmp_path / "b.csv"
    assert "b.csv.zst" in caplog.text
    # An explicitly named variant is read as named.
    assert cc.read_csv_text(tmp_path / "b.csv.zst") == "x\n2\n"
    assert cc.read_csv_text(tmp_path / "b.csv") == "x\n1\n"


def test_resolve_unchanged(tmp_path):
    assert cc.resolve_csv_path(tmp_path / "c.parquet") == tmp_path / "c.parquet"
    assert cc.resolve_csv_path(tmp_path / "none.csv") == tmp_path / "none.csv"
    with pytest.raises(FileNotFoundError):
        cc.read_csv_text(tmp_path / "none.csv")


def test_legacy_codecs_read(tmp_path):
    (tmp_path / "g.csv.gz").write_bytes(gzip.compress(_TEXT.encode()))
    (tmp_path / "b.csv.bz2").write_bytes(bz2.compress(_TEXT.encode()))
    assert cc.read_csv_text(tmp_path / "g.csv") == _TEXT
    assert cc.read_csv_dicts(tmp_path / "b.csv")[0]["uid"] == "1"


def test_embedded_newline_kept(tmp_path):
    text = 'a,b\n1,"x\ny"\n'
    (tmp_path / "n.csv.zst").write_bytes(_zst(text))
    assert cc.read_csv_dicts(tmp_path / "n.csv") == [{"a": "1", "b": "x\ny"}]


def test_zstd_roundtrip():
    assert cc.zstd_decompress(cc.zstd_compress(b"abc" * 100)) == b"abc" * 100


@pytest.mark.parametrize("size", [100, 4095, 4096, 10000])
def test_store_for_commit_size_rule(tmp_path, size):
    text = "v\n" + "1" * (size - 3) + "\n"
    assert len(text) == size
    src = tmp_path / "t.csv"
    src.write_text(text, encoding="utf-8")
    out = cc.store_for_commit(src)
    if size >= cc.MIN_ZST_BYTES:
        assert out == tmp_path / "t.csv.zst"
        assert not src.exists()
        assert cc.zstd_decompress(out.read_bytes()).decode() == text
    else:
        assert out == src
        assert not (tmp_path / "t.csv.zst").exists()
        assert src.read_text(encoding="utf-8") == text


def test_store_for_commit_small_zst_and_gz(tmp_path):
    small = tmp_path / "s.csv.zst"
    small.write_bytes(_zst("x\n1\n"))
    assert cc.store_for_commit(small) == tmp_path / "s.csv"
    assert not small.exists()
    big_text = "x\n" + "9" * 5000 + "\n"
    gz = tmp_path / "g.csv.gz"
    gz.write_bytes(gzip.compress(big_text.encode()))
    stale = tmp_path / "g.csv"
    stale.write_text("stale\n", encoding="utf-8")
    out = cc.store_for_commit(gz)
    assert out == tmp_path / "g.csv.zst"
    assert not gz.exists()
    assert not stale.exists()
    assert cc.read_csv_text(out) == big_text


def test_store_for_commit_rejects_non_csv(tmp_path):
    with pytest.raises(ValueError, match="not a CSV"):
        cc.store_for_commit(tmp_path / "x.parquet")


def test_table_extensions_include_zst():
    assert TABLE_EXTENSIONS_CSV[:3] == (".csv", ".csv.gz", ".csv.zst")
    assert TABLE_EXTENSIONS_PARQUET[:3] == (".parquet", ".parquet.gz", ".parquet.zst")
    assert ".csv.zst" in TABLE_EXTENSIONS_PARQUET


def test_find_and_read_table_file_zst(tmp_path):
    base = tmp_path / "Demand" / "lmax"
    base.parent.mkdir()
    Path(str(base) + ".csv.zst").write_bytes(_zst("stage,uid,value\n1,1,10\n"))
    path = find_table_file(str(base), "csv")
    assert path is not None and path.name == "lmax.csv.zst"
    df = read_table_file(path)
    assert df["value"].tolist() == [10]
    assert find_table_file(str(base), "parquet") == path


def test_read_table_file_parquet_variants(tmp_path):
    df = pd.DataFrame({"uid": [1, 2], "value": [3.0, 4.0]})
    buf = io.BytesIO()
    df.to_parquet(buf)
    raw = buf.getvalue()
    (tmp_path / "p.parquet").write_bytes(raw)
    (tmp_path / "z.parquet.zst").write_bytes(cc.zstd_compress(raw))
    (tmp_path / "g.parquet.gz").write_bytes(gzip.compress(raw))
    for name in ("p.parquet", "z.parquet.zst", "g.parquet.gz"):
        assert read_table_file(tmp_path / name)["value"].tolist() == [3.0, 4.0]


def test_bom_is_dropped_by_default(tmp_path):
    """An Excel UTF-8 BOM must not end up in the first header (#861)."""
    plain = tmp_path / "bom.csv"
    plain.write_bytes(b"\xef\xbb\xbfuid,value\r\n1,2.5\r\n")
    rows = cc.read_csv_dicts(plain)
    assert rows == [{"uid": "1", "value": "2.5"}]
    packed = tmp_path / "bomz.csv.zst"
    packed.write_bytes(cc.zstd_compress(b"\xef\xbb\xbfuid,value\n1,2\n"))
    assert cc.read_csv_dicts(packed) == [{"uid": "1", "value": "2"}]
    assert cc.read_csv_text(plain).startswith("uid,")


# ── line endings: LF, CRLF, lone CR, with / without a final break ─────────


@pytest.mark.parametrize("eol", ["\n", "\r\n", "\r"], ids=["lf", "crlf", "cr"])
@pytest.mark.parametrize("final", [True, False], ids=["final", "nofinal"])
@pytest.mark.parametrize("zst", [False, True], ids=["csv", "zst"])
def test_line_endings_csv_module_and_pandas(
    tmp_path: Path, eol: str, final: bool, zst: bool
) -> None:
    """``csv`` and pandas readers split rows at every line end and keep no
    ``\\r`` in the last field."""
    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared.committed_csv import (
        read_csv_dicts,
        read_csv_frame,
        read_csv_text,
        zstd_compress,
    )

    text = eol.join(["uid,name,value", "1,a,1.5", "2,b,2.5"]) + (eol if final else "")
    path = tmp_path / ("t.csv.zst" if zst else "t.csv")
    path.write_bytes(zstd_compress(text.encode()) if zst else text.encode())

    rows = read_csv_dicts(path)
    assert rows == [
        {"uid": "1", "name": "a", "value": "1.5"},
        {"uid": "2", "name": "b", "value": "2.5"},
    ]
    df = read_csv_frame(path)
    assert df["value"].tolist() == pytest.approx([1.5, 2.5])
    assert df["name"].tolist() == ["a", "b"]
    assert "\r" not in read_csv_text(path)
    table = read_table_file(path)
    assert table["value"].tolist() == pytest.approx([1.5, 2.5])
    assert table["name"].tolist() == ["a", "b"]
