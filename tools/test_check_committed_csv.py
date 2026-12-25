# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of tools/check_committed_csv.py (the committed-CSV size rule).

Also the repository gate: every tracked CSV of this checkout follows the
rule (CI runs it through pytest; pre-commit through the hook).
"""

from __future__ import annotations

import bz2
import gzip
import subprocess
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

# pylint: disable=wrong-import-position,wrong-import-order
import check_committed_csv as ccc
from gtopt_shared import committed_csv

REPO = Path(__file__).resolve().parent.parent
BIG = "v\n" + "1" * 5000 + "\n"
SMALL = "v\n1\n"


def _git(root: Path, *args: str) -> str:
    return subprocess.run(
        ["git", "-C", str(root), *args], capture_output=True, text=True, check=True
    ).stdout


@pytest.fixture(name="repo")
def _repo(tmp_path: Path) -> Path:
    _git(tmp_path, "init", "-q")
    _git(tmp_path, "config", "user.email", "t@example.invalid")
    _git(tmp_path, "config", "user.name", "t")
    return tmp_path


def _add(root: Path, rel: str, data: bytes) -> None:
    path = root / rel
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    _git(root, "add", "-f", rel)


def test_constants_match_gtopt_shared():
    assert ccc.MIN_ZST_BYTES == committed_csv.MIN_ZST_BYTES == 4096
    assert ccc.ZSTD_LEVEL == committed_csv.ZSTD_LEVEL == 19
    assert set(ccc.FORBIDDEN) == set(committed_csv.FORBIDDEN_CSV_SUFFIXES)


def test_repository_follows_the_rule():
    """The gate: every tracked CSV of this checkout follows the rule."""
    assert ccc.main(["-C", str(REPO)]) == 0


def test_csv_suffix():
    assert ccc.csv_suffix("a.csv") == ".csv"
    assert ccc.csv_suffix("a.csv.zst") == ".csv.zst"
    assert ccc.csv_suffix("a.csv.gz") == ".csv.gz"
    assert ccc.csv_suffix("a.json") is None
    assert ccc.csv_suffix(".csv") is None


def test_verdicts(tmp_path: Path):
    cases = {
        "small.csv": (SMALL.encode(), None),
        "big.csv": (BIG.encode(), "store it as .csv.zst"),
        "big.csv.zst": (ccc.zstd_compress(BIG.encode()), None),
        "small.csv.zst": (ccc.zstd_compress(SMALL.encode()), "store it plain"),
        "bad.csv.zst": (b"not zstd", "not a valid zstd file"),
        "a.csv.gz": (gzip.compress(SMALL.encode()), "never committed"),
        "a.csv.bz2": (bz2.compress(BIG.encode()), "never committed"),
        "x.json": (b"{}", None),
    }
    for name, (data, want) in cases.items():
        path = tmp_path / name
        path.write_bytes(data)
        got = ccc.verdict(path)
        if want is None:
            assert got is None, name
        else:
            assert got is not None and want in got, (name, got)


def test_exact_threshold(tmp_path: Path):
    at = tmp_path / "at.csv"
    at.write_bytes(b"x" * 4096)
    below = tmp_path / "below.csv"
    below.write_bytes(b"x" * 4095)
    assert ccc.verdict(at) is not None
    assert ccc.verdict(below) is None


def test_codecs_roundtrip(tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
    data = BIG.encode()
    for ext, comp in ((".csv.gz", gzip.compress), (".csv.bz2", bz2.compress)):
        path = tmp_path / f"a{ext}"
        path.write_bytes(comp(data))
        assert ccc.raw_bytes(path) == data
    # Without the modules the zstd command does the work.
    real = ccc.importlib.import_module

    def no_zstd(name: str):
        if name in ("compression.zstd", "zstandard"):
            raise ImportError(name)
        return real(name)

    monkeypatch.setattr(ccc.importlib, "import_module", no_zstd)
    if ccc.shutil.which("zstd"):
        assert ccc.zstd_decompress(ccc.zstd_compress(data)) == data
    monkeypatch.setattr(ccc.shutil, "which", lambda _n: None)
    with pytest.raises(RuntimeError, match="zstd"):
        ccc.zstd_compress(data)


def test_stdlib_zstd_path(monkeypatch: pytest.MonkeyPatch):
    """compression.zstd (3.14) is used when zstandard is missing."""
    pytest.importorskip("compression.zstd")
    real = ccc.importlib.import_module

    def no_zstandard(name: str):
        if name == "zstandard":
            raise ImportError(name)
        return real(name)

    monkeypatch.setattr(ccc.importlib, "import_module", no_zstandard)
    data = BIG.encode()
    assert ccc.zstd_decompress(ccc.zstd_compress(data)) == data


def test_lz4_needs_package(tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
    real = ccc.importlib.import_module

    def no_lz4(name: str):
        if name == "lz4.frame":
            raise ImportError(name)
        return real(name)

    monkeypatch.setattr(ccc.importlib, "import_module", no_lz4)
    path = tmp_path / "a.csv.lz4"
    path.write_bytes(b"x")
    with pytest.raises(RuntimeError, match="lz4"):
        ccc.raw_bytes(path)


def test_allow_list(tmp_path: Path):
    allow = tmp_path / "allow.txt"
    allow.write_text(
        "# comment\n\nfuzz/* | seeds\nno_reason.csv\nempty.csv |  \n",
        encoding="utf-8",
    )
    al = ccc.AllowList.load(allow)
    assert al.entries == [("fuzz/*", "seeds")]
    assert len(al.errors) == 2
    assert al.match("fuzz/a/b.csv") == "fuzz/*"
    assert al.match("cases/a.csv") is None
    assert not ccc.AllowList.load(tmp_path / "missing.txt").entries


def test_main_full_tree_fix_and_stats(repo: Path, capsys: pytest.CaptureFixture):
    _add(repo, "a/small.csv", SMALL.encode())
    _add(repo, "a/big.csv", BIG.encode())
    _add(repo, "a/old.csv.gz", gzip.compress(BIG.encode()))
    _add(repo, "a/tiny.csv.zst", ccc.zstd_compress(SMALL.encode()))
    _add(repo, "keep/raw.csv", BIG.encode())
    (repo / "tools").mkdir()
    (repo / ccc.ALLOW_FILE).write_text(
        "keep/* | bytes must stay\ngone/* | stale entry\n", encoding="utf-8"
    )
    assert ccc.main(["-C", str(repo)]) == 1
    err = capsys.readouterr().err
    assert "a/big.csv: plain CSV" in err
    assert "a/old.csv.gz" in err
    assert "a/tiny.csv.zst" in err
    assert "'gone/*' matches no tracked CSV" in err
    assert "keep/raw.csv" not in err

    (repo / ccc.ALLOW_FILE).write_text("keep/* | bytes must stay\n", encoding="utf-8")
    assert ccc.main(["-C", str(repo), "--fix", "--stats"]) == 0
    out = capsys.readouterr().out
    assert "fixed: a/big.csv.zst" in out
    assert "fixed: a/old.csv.zst" in out
    assert "fixed: a/tiny.csv" in out
    assert ".csv.zst (>= 4096 B raw): 2 files" in out
    assert "allow-listed: 1 files" in out
    tracked = set(_git(repo, "ls-files").split())
    assert {"a/big.csv.zst", "a/old.csv.zst", "a/tiny.csv", "a/small.csv"} <= tracked
    assert "a/big.csv" not in tracked and "a/old.csv.gz" not in tracked
    assert ccc.raw_bytes(repo / "a/big.csv.zst") == BIG.encode()
    assert (repo / "a/tiny.csv").read_text(encoding="utf-8") == SMALL
    assert ccc.main(["-C", str(repo)]) == 0


def test_main_files_mode(repo: Path, monkeypatch: pytest.MonkeyPatch):
    _add(repo, "big.csv", BIG.encode())
    _add(repo, "ok.csv", SMALL.encode())
    monkeypatch.chdir(repo)
    assert ccc.main(["ok.csv", "README.md"]) == 0
    assert ccc.main(["big.csv"]) == 1


def test_fix_refuses_existing_target(repo: Path):
    _add(repo, "d.csv", BIG.encode())
    (repo / "d.csv.zst").write_bytes(ccc.zstd_compress(BIG.encode()))
    with pytest.raises(RuntimeError, match="exists too"):
        ccc.fix(repo, "d.csv")


def _link(root: Path, rel: str, target: str) -> None:
    path = root / rel
    path.parent.mkdir(parents=True, exist_ok=True)
    path.symlink_to(target)
    _git(root, "add", "-f", rel)


def test_symlinks_follow_their_target(repo: Path, capsys: pytest.CaptureFixture):
    """A CSV symlink is judged by name and target, never by size; --fix
    compresses the target first, then retargets and renames the link."""
    _add(repo, "a/cuts.csv", BIG.encode())
    _add(repo, "a/small.csv", SMALL.encode())
    _link(repo, "b/cuts.csv", "../a/cuts.csv")
    _link(repo, "b/small.csv", "../a/small.csv")
    assert ccc.main(["-C", str(repo), "--allow", str(repo / "none")]) == 1
    err = capsys.readouterr().err
    assert "a/cuts.csv: plain CSV" in err
    assert "b/cuts.csv" not in err  # the link is not judged by size
    assert ccc.main(["-C", str(repo), "--fix", "--stats", "--allow", "x"]) == 0
    out = capsys.readouterr().out
    assert "fixed: b/cuts.csv.zst" in out
    assert "symlinks (follow their target): 2" in out
    link = repo / "b" / "cuts.csv.zst"
    assert link.is_symlink() and str(link.readlink()) == "../a/cuts.csv.zst"
    assert ccc.raw_bytes(link) == BIG.encode()
    assert (repo / "b" / "small.csv").is_symlink()
    tracked = _git(repo, "ls-files").split()
    assert "b/cuts.csv.zst" in tracked and "b/cuts.csv" not in tracked
    assert ccc.main(["-C", str(repo), "--allow", "x"]) == 0


def test_link_verdicts_and_fix_errors(repo: Path, capsys: pytest.CaptureFixture):
    _add(repo, "t.csv.zst", ccc.zstd_compress(BIG.encode()))
    _link(repo, "wrong.csv", "t.csv.zst")
    _link(repo, "gone.csv", "missing.csv")
    assert "name it with the target's .csv.zst suffix" in str(
        ccc.link_verdict(repo / "wrong.csv")
    )
    assert "dangling symlink" in str(ccc.link_verdict(repo / "gone.csv"))
    (repo / "allow.txt").write_text("gone.csv | test\n")
    assert ccc.main(["-C", str(repo), "--allow", str(repo / "allow.txt")]) == 1
    assert "wrong.csv: symlink" in capsys.readouterr().err
    assert ccc.fix_link(repo, "wrong.csv") == "wrong.csv.zst"
    with pytest.raises(RuntimeError, match="dangling"):
        ccc.fix_link(repo, "gone.csv")
    _link(repo, "w2.csv", "t.csv.zst")
    _add(repo, "w2.csv.zst", ccc.zstd_compress(BIG.encode()))
    with pytest.raises(RuntimeError, match="exists too"):
        ccc.fix_link(repo, "w2.csv")
    assert ccc.main(["-C", str(repo), str(repo / "w2.csv.zst")]) == 0


def test_studies_tree_is_not_covered(repo: Path):
    """``studies/`` is outside the rule: a big plain CSV there is not listed."""
    _add(repo, "studies/case/big.csv", BIG.encode())
    _add(repo, "data/big.csv", BIG.encode())
    assert ccc.tracked_csvs(repo) == ["data/big.csv"]
