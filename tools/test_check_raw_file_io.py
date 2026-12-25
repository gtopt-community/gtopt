"""Tests for tools/check_raw_file_io.py (the raw file-write guard).

Run:  cd tools && python -m pytest test_check_raw_file_io.py -q
"""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import check_raw_file_io as crf  # pylint: disable=wrong-import-position

ROOT = Path(__file__).resolve().parent.parent


def test_tree_is_clean() -> None:
    """The checked-in tree has no raw write outside the layer / allow list."""
    hits = [h for rel in crf.tracked_files(ROOT) for h in crf.scan_file(ROOT, rel)]
    assert not hits, "\n".join(f"{h.path}:{h.line}: {h.text}" for h in hits)


def test_allowlist_entries_are_live() -> None:
    """Every allowlisted file still holds a raw write (no stale entries)."""
    for rel in crf.ALLOWED:
        src = (ROOT / rel).read_text(encoding="utf-8")
        assert crf.scan_cpp(rel, src), f"stale ALLOWED entry: {rel}"


def test_layer_entries_exist() -> None:
    """A moved / renamed layer file leaves no dead LAYER entry behind."""
    missing = [rel for rel in crf.LAYER if not (ROOT / rel).is_file()]
    assert not missing, f"LAYER names missing files: {missing}"


def test_every_allowlist_entry_has_a_reason() -> None:
    """A reason is mandatory."""
    assert all(reason.strip() for reason in crf.ALLOWED.values())


@pytest.mark.parametrize(
    "line",
    [
        "std::ofstream out(path);",
        "auto out = sandbox_ofstream(path, std::ios::trunc);",
        'FILE* f = std::fopen(name.c_str(), "w");',
        "auto s = arrow::io::FileOutputStream::Open(path);",
        "auto s = sandbox_open_output(path);",
        "const int fd = ::open(p, O_WRONLY | O_CREAT, 0644);",
        "fd = platform::open_fd(p, platform::o_wronly | platform::o_creat);",
        'gzFile g = gzopen(p, "wb");',
        "std::fstream f(p);",
    ],
)
def test_flags_raw_writes(line: str) -> None:
    """Each raw write form is caught."""
    assert crf.scan_cpp("source/x.cpp", line + "\n")


@pytest.mark.parametrize(
    "line",
    [
        "// std::ofstream out(path);  a comment",
        "/* fopen( */ int x = 0;",
        "auto r = fio::write_atomic(path, bytes);",
        "std::ifstream in(path);",
        "const char q = '\"'; // ofstream after a quote char",
        "constexpr int big = 1'000; // fopen( after a digit separator",
    ],
)
def test_ignores_comments_and_layer_calls(line: str) -> None:
    """Comments, reads and the layer's own API are not violations."""
    assert not crf.scan_cpp("source/x.cpp", line + "\n")


def test_multiline_comment_keeps_line_numbers() -> None:
    """A hit after a block comment reports its real line."""
    src = "/* a\n b\n */\nstd::ofstream o;\n"
    hits = crf.scan_cpp("source/x.cpp", src)
    assert [h.line for h in hits] == [4]


def test_layer_and_out_of_scope_files_are_skipped(tmp_path: Path) -> None:
    """The layer, tests and non-C++ files are never scanned."""
    (tmp_path / "source").mkdir()
    (tmp_path / "test").mkdir()
    (tmp_path / "source" / "file_io.cpp").write_text("std::ofstream o;\n")
    (tmp_path / "test" / "t.cpp").write_text("std::ofstream o;\n")
    (tmp_path / "source" / "x.py").write_text("open('f', 'w')\n")
    (tmp_path / "source" / "bad.cpp").write_text("std::ofstream o;\n")
    assert not crf.scan_file(tmp_path, "source/file_io.cpp")
    assert not crf.scan_file(tmp_path, "test/t.cpp")
    assert not crf.scan_file(tmp_path, "source/x.py")
    assert crf.scan_file(tmp_path, "source/bad.cpp")


def test_main_exit_codes(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    """main() returns 0 on a clean file list, 1 on a violation."""
    assert crf.main([str(ROOT / "source" / "file_io.cpp")]) == 0
    monkeypatch.setattr(
        crf, "scan_file", lambda _root, rel: [crf.Hit(rel, 1, "std::ofstream o;")]
    )
    assert crf.main([str(ROOT / "source" / "file_io.cpp")]) == 1
    assert "raw file write" in capsys.readouterr().out
