# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of tools/check_committed_json.py (committed-JSON rule, 1 MiB)."""

from __future__ import annotations

import gzip
import subprocess
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

# pylint: disable=wrong-import-position,wrong-import-order
import check_committed_json as ccj

BIG = '{"v": "' + "x" * 5000 + '"}\n'
SMALL = '{"v": 1}\n'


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


def _add(repo: Path, rel: str, data: bytes) -> Path:
    p = repo / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_bytes(data)
    _git(repo, "add", "-f", rel)
    return p


def test_rule_threshold_is_one_mib():
    assert ccj.MIN_JSON_ZST_BYTES == 1 << 20
    assert ccj.ZSTD_LEVEL == 19


def test_disabled_guard_passes_everything(repo, monkeypatch):
    monkeypatch.setattr(ccj, "MIN_JSON_ZST_BYTES", None)
    _add(repo, "big.json", BIG.encode())
    _add(repo, "bad.json.gz", gzip.compress(SMALL.encode()))
    assert ccj.main(["-C", str(repo)]) == 0
    assert ccj.verdict(repo / "big.json", None) is None


def test_default_threshold_keeps_small_json_plain(repo):
    big = _add(repo, "big.json", BIG.encode())
    assert ccj.verdict(big) is None  # 5 kB < 1 MiB
    huge = _add(repo, "huge.json", b'{"v": "' + b"x" * (1 << 20) + b'"}')
    assert "store it as .json.zst" in (ccj.verdict(huge) or "")
    assert ccj.main(["-C", str(repo), str(huge)]) == 1


def test_suffixes_and_never_compress():
    assert ccj.json_suffix("a.json.zst") == ".json.zst"
    assert ccj.json_suffix("a.json") == ".json"
    assert ccj.json_suffix("a.json.gz") == ".json.gz"
    assert ccj.json_suffix(".json") is None
    assert ccj.json_suffix("a.csv") is None
    assert ccj.never_compress("gtopt_case.cred.json")
    assert ccj.never_compress("package.json")
    assert not ccj.never_compress("case.json")


def test_verdict_when_enabled(repo):
    big = _add(repo, "big.json", BIG.encode())
    small = _add(repo, "small.json", SMALL.encode())
    tiny_zst = _add(repo, "tiny.json.zst", ccj.zstd_compress(SMALL.encode()))
    big_zst = _add(repo, "bigz.json.zst", ccj.zstd_compress(BIG.encode()))
    gz = _add(repo, "g.json.gz", gzip.compress(SMALL.encode()))
    cred = _add(repo, "x.cred.json", BIG.encode())
    cred_zst = _add(repo, "y.cred.json.zst", ccj.zstd_compress(BIG.encode()))
    bad = _add(repo, "bad.json.zst", b"not zstd")
    assert "store it as .json.zst" in (ccj.verdict(big, 4096) or "")
    assert ccj.verdict(small, 4096) is None
    assert "store it plain" in (ccj.verdict(tiny_zst, 4096) or "")
    assert ccj.verdict(big_zst, 4096) is None
    assert "never committed" in (ccj.verdict(gz, 4096) or "")
    # #1214: never compressed, but not exempt from the size cap.
    assert "stays plain" in (ccj.verdict(cred, 4096) or "")
    assert ccj.verdict(cred, 1 << 20) is None
    assert "committed plain" in (ccj.verdict(cred_zst, 4096) or "")
    assert "not a valid zstd" in (ccj.verdict(bad, 4096) or "")


def test_enabled_main_reports_and_fixes(repo, monkeypatch, capsys):
    monkeypatch.setattr(ccj, "MIN_JSON_ZST_BYTES", 4096)
    _add(repo, "d/big.json", BIG.encode())
    _add(repo, "d/small.json", SMALL.encode())
    _add(repo, "d/tiny.json.zst", ccj.zstd_compress(SMALL.encode()))
    (repo / "tools").mkdir()
    (repo / "tools/json_uncompressed_allow.txt").write_text(
        "d/small.json | reason\nbroken line\n", encoding="utf-8"
    )
    assert ccj.main(["-C", str(repo)]) == 1
    err = capsys.readouterr().err
    assert "d/big.json" in err and "d/tiny.json.zst" in err
    assert "want '<path or glob> | <reason>'" in err
    (repo / "tools/json_uncompressed_allow.txt").write_text(
        "d/small.json | reason\n", encoding="utf-8"
    )
    assert ccj.main(["-C", str(repo), "--fix"]) == 0
    assert (repo / "d/big.json.zst").is_file() and not (repo / "d/big.json").exists()
    assert ccj.raw_bytes(repo / "d/big.json.zst") == BIG.encode()
    assert (repo / "d/tiny.json").read_text(encoding="utf-8") == SMALL
    assert ccj.main(["-C", str(repo)]) == 0
    # Explicit file arguments (pre-commit) are checked the same way.
    _add(repo, "e/big2.json", BIG.encode())
    assert ccj.main(["-C", str(repo), str(repo / "e/big2.json")]) == 1


def test_fix_refuses_when_target_exists(repo):
    _add(repo, "a.json", BIG.encode())
    _add(repo, "a.json.zst", ccj.zstd_compress(BIG.encode()))
    with pytest.raises(RuntimeError, match="exists too"):
        ccj.fix(repo, "a.json", 4096)


def test_raw_bytes_gz(repo):
    p = _add(repo, "g.json.gz", gzip.compress(SMALL.encode()))
    assert ccj.raw_bytes(p) == SMALL.encode()


def test_decompression_is_capped(repo, monkeypatch):
    """#1214: a small .json.zst / .json.gz that expands past the cap is a
    violation, never decoded whole into memory."""
    monkeypatch.setattr(ccj, "MAX_RAW_JSON_BYTES", 1 << 20)
    bomb = ("[" + "0," * (2 << 20) + "0]\n").encode()  # ~4 MiB
    zst = _add(repo, "bomb.json.zst", ccj.zstd_compress(bomb))
    gz = _add(repo, "bomb.json.gz", gzip.compress(bomb))
    assert zst.stat().st_size < (1 << 20)
    for path in (zst, gz):
        with pytest.raises(ValueError, match="cap"):
            ccj.raw_bytes(path, max_bytes=1 << 20)
    why = ccj.verdict(zst, min_bytes=1 << 10)
    assert why is not None and "cap" in why
    # Under the cap the content is read whole and exact.
    assert ccj.raw_bytes(zst, max_bytes=8 << 20) == bomb
    assert ccj.raw_bytes(gz, max_bytes=8 << 20) == bomb


def test_stats_measures_without_enabling(repo, capsys, monkeypatch):
    _add(repo, "big.json", BIG.encode())
    _add(repo, "small.json", SMALL.encode())
    _add(repo, "pkg/package.json", BIG.encode())
    _add(repo, "allowed.json", BIG.encode())
    (repo / "allow.txt").write_text("allowed.json | kept plain\n", encoding="utf-8")
    rc = ccj.main(
        ["-C", str(repo), "--allow", str(repo / "allow.txt"), "--stats"]
        + ["--threshold", "4096", "-j", "2"]
    )
    assert rc == 0
    out = capsys.readouterr().out
    assert "threshold 4096 B: 1 files" in out
    assert "big.json:" in out
    # Default threshold (1 MiB): nothing here is that large.
    assert ccj.main(["-C", str(repo), "--stats"]) == 0
    assert "threshold 1048576 B: 0 files" in capsys.readouterr().out
    # With the rule disabled, --stats needs --threshold.
    monkeypatch.setattr(ccj, "MIN_JSON_ZST_BYTES", None)
    assert ccj.main(["-C", str(repo), "--stats"]) == 2


def test_repository_follows_the_rule():
    """Gate: every committed JSON of this checkout follows the 1 MiB rule."""
    assert ccj.main([]) == 0


def test_never_compress_names_are_exact_or_dotted_suffixes() -> None:
    """``options-catalog.json`` may be compressed; the GUI catalog may not."""
    assert ccj.never_compress("element_catalog.json")
    assert ccj.never_compress("units_catalog.json")
    assert ccj.never_compress("case.cred.json")
    assert ccj.never_compress("package-lock.json")
    assert not ccj.never_compress("options-catalog.json")
    assert not ccj.never_compress("my-package.json")


def test_studies_tree_is_not_covered(repo: Path):
    """``studies/`` is outside the rule: a JSON there is not listed."""
    _add(repo, "studies/case/big.json", BIG.encode())
    _add(repo, "data/big.json", BIG.encode())
    assert ccj.tracked_jsons(repo) == ["data/big.json"]


def test_never_compress_json_is_size_capped_and_never_fixed(repo, monkeypatch, capsys):
    """#1214: a signed / tool-owned JSON stays plain but is not exempt from
    the size cap: over it, the guard reports it (shrink or allow-list) and
    --fix leaves it alone instead of compressing it."""
    monkeypatch.setattr(ccj, "MIN_JSON_ZST_BYTES", 4096)
    cred = _add(repo, "c/case.cred.json", BIG.encode())
    _add(repo, "c/package.json", SMALL.encode())
    assert ccj.main(["-C", str(repo)]) == 1
    err = capsys.readouterr().err
    assert "c/case.cred.json" in err and "stays plain" in err
    assert "c/package.json" not in err
    assert ccj.main(["-C", str(repo), "--fix"]) == 1
    assert cred.read_bytes() == BIG.encode()
    assert not (repo / "c/case.cred.json.zst").exists()
    (repo / "tools").mkdir()
    (repo / "tools/json_uncompressed_allow.txt").write_text(
        "c/case.cred.json | signed, read by name\n", encoding="utf-8"
    )
    assert ccj.main(["-C", str(repo)]) == 0
