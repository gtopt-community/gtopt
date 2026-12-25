"""Tests for tools/check_atomic_writes.py (the hand-rolled temp-file guard).

Run:  cd tools && python -m pytest test_check_atomic_writes.py -q
"""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import check_atomic_writes as caw  # pylint: disable=wrong-import-position

ROOT = Path(__file__).resolve().parent.parent


def test_tree_is_clean() -> None:
    """The checked-in tree has no hand-rolled temporary outside the helpers."""
    hits = [h for rel in caw.tracked_files(ROOT) for h in caw.scan_file(ROOT, rel)]
    assert not hits, "\n".join(f"{h.path}:{h.line}: {h.text}" for h in hits)


def test_allowlist_entries_are_live() -> None:
    """Every allowlisted file still holds the pattern (no stale entries)."""
    for rel in caw.ALLOWED:
        src = (ROOT / rel).read_text(encoding="utf-8")
        scan = caw.scan_cpp if rel.endswith((".cpp", ".hpp")) else caw.scan_py
        assert scan(rel, src), f"stale ALLOWED entry: {rel}"


def test_helper_entries_exist() -> None:
    """A moved / renamed helper leaves no dead HELPERS entry behind."""
    missing = [rel for rel in caw.HELPERS if not (ROOT / rel).is_file()]
    assert not missing, f"HELPERS names missing files: {missing}"


@pytest.mark.parametrize(
    "line",
    [
        'const auto tmp = path.string() + ".tmp";',
        'auto t = std::format("{}.tmp.{}", name, pid);',
        "const int fd = ::mkstemp(templ.data());",
        'fs::path p {name + ".part"};',
    ],
)
def test_cpp_violations(line: str) -> None:
    assert caw.scan_cpp("source/x.cpp", line + "\n")


@pytest.mark.parametrize(
    "line",
    [
        '// a comment about "<path>.tmp" files',
        '/* old: path + ".tmp" */',
        'const auto s = "a \\" quote";',
        "write_file_atomic(path, text);",
    ],
)
def test_cpp_clean(line: str) -> None:
    assert not caw.scan_cpp("source/x.cpp", line + "\n")


@pytest.mark.parametrize(
    "line",
    [
        'tmp = path.with_name(path.name + ".tmp")',
        'tmp = path.with_suffix(path.suffix + ".part")',
        'tmp = path.with_suffix(".json.tmp")',
        'fd, n = tempfile.mkstemp(prefix="x", suffix=".part", dir=d)',
    ],
)
def test_py_violations(line: str) -> None:
    assert caw.scan_py("scripts/pkg/mod.py", line + "\n")


@pytest.mark.parametrize(
    "line",
    [
        '# tmp = path.with_name(path.name + ".tmp")',
        'if name.endswith(".tmp"):',
        "write_text_atomic(path, body)",
    ],
)
def test_py_clean(line: str) -> None:
    assert not caw.scan_py("scripts/pkg/mod.py", line + "\n")


def test_scope(tmp_path: Path) -> None:
    (tmp_path / "scripts" / "pkg" / "tests").mkdir(parents=True)
    (tmp_path / "docs").mkdir()
    bad = 'tmp = path.with_name(path.name + ".tmp")\n'
    (tmp_path / "scripts" / "pkg" / "mod.py").write_text(bad)
    (tmp_path / "scripts" / "pkg" / "tests" / "test_mod.py").write_text(bad)
    (tmp_path / "docs" / "x.py").write_text(bad)
    assert caw.scan_file(tmp_path, "scripts/pkg/mod.py")
    assert not caw.scan_file(tmp_path, "scripts/pkg/tests/test_mod.py")
    assert not caw.scan_file(tmp_path, "docs/x.py")
    assert not caw.scan_file(tmp_path, "scripts/gtopt_shared/atomic_write.py")


def test_main_exit_codes(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    assert caw.main([]) == 0
    assert caw.main([str(ROOT / "source" / "atomic_file.cpp")]) == 0

    def fake_scan(_root: Path, rel: str) -> list[caw.Hit]:
        return [caw.Hit(rel, 1, 'p + ".tmp"')]

    monkeypatch.setattr(caw, "scan_file", fake_scan)
    assert caw.main([str(ROOT / "source" / "atomic_file.cpp")]) == 1
    assert "hand-rolled temporary" in capsys.readouterr().out
