"""Tests for tools/check_handrolled_io.py (hand-rolled JSON / CSV guard).

Run:  python -m pytest tools/test_check_handrolled_io.py -q
"""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import check_handrolled_io as chio  # pylint: disable=wrong-import-position

ROOT = Path(__file__).resolve().parent.parent


def test_tree_is_clean() -> None:
    """The checked-in tree passes, allowlist included, with no stale entry."""
    hits, errors = chio.run(ROOT, None)
    assert not errors, "\n".join(errors)
    assert not hits, "\n".join(f"{h.path}:{h.line}: {h.text}" for h in hits)


def test_allowlist_entries_have_reasons() -> None:
    """Every allowlist entry carries a reason."""
    text = (ROOT / chio.ALLOW_FILE).read_text(encoding="utf-8")
    allowed, errors = chio.load_allowlist(text)
    assert not errors
    assert allowed
    assert all(len(reason) > 10 for reason in allowed.values())


@pytest.mark.parametrize(
    "line",
    [
        'out += std::format("{{\\"name\\": \\"{}\\"}}", n);',
        'ofs << "  \\"gap\\": " << gap;',
        'json += R"({"options":{)";',
        'auto s = std::format(R"("capacity": {:.3f})", mvar);',
        'out += "\\\\\\"";',
        'const auto k = text.find("\\"level\\"");',
        "ofs << uid << ',' << value;",
        'ofs << a << "," << b;',
        "out += ',';",
        "row.push_back(',');",
        'ofs << std::format("{},{}\\n", a, b);',
        "while (std::getline(ss, cell, ',')) {",
        "for (auto p : split(line, ',')) {",
    ],
)
def test_cpp_flags(line: str) -> None:
    """Each C++ hand-rolled pattern is found."""
    assert chio.scan_cpp("source/x.cpp", line + "\n"), line


@pytest.mark.parametrize(
    "line",
    [
        "auto doc = daw::json::to_json(summary);",
        "// the old writer did out += ','; never again",
        '/* ofs << a << "," << b; */',
        'std::string s = "plain text, with a comma";',
        "auto v = std::getline(ss, cell);",
        'table.write(dir / "levels.csv");',
    ],
)
def test_cpp_clean(line: str) -> None:
    """Library calls, comments and ordinary text are not flagged."""
    assert not chio.scan_cpp("source/x.cpp", line + "\n"), line


def test_cpp_multiline_comment_keeps_line_numbers() -> None:
    """Block comments are blanked without shifting the reported line."""
    src = "/* a\n b\n c */\nout += ',';\n"
    hits = chio.scan_cpp("source/x.cpp", src)
    assert [h.line for h in hits] == [4]


def test_cpp_raw_string_with_comment_marker() -> None:
    """A ``//`` inside a raw string is not a comment."""
    src = 'auto j = R"({"url": "http://x"})";\n'
    assert chio.scan_cpp("source/x.cpp", src)


@pytest.mark.parametrize(
    "line",
    [
        'fields = line.split(",")',
        'cells = [c.strip() for c in ln.split(",")]',
        'header = fh.readline().strip().split(",")',
        'names = lines[0].split(",")',
        'parts = row.strip().split(",")',
        'fh.write(",".join(names) + "\\n")',
        'fh.write(f"{uid},{h}\\n")',
        "fh.write('block_uid,duration\\n')",
        's = f\'{{"name": "{n}"}}\'',
        "s = '{\"name\": ' + json_value",
        "esc = name.replace('\"', '\\\\\"')",
        "m = re.search(r'\"gap\":\\s*([0-9.]+)', text)",
    ],
)
def test_py_flags(line: str) -> None:
    """Each Python hand-rolled pattern is found."""
    assert chio.scan_py("scripts/x/y.py", line + "\n"), line


@pytest.mark.parametrize(
    "line",
    [
        "rows = list(csv.reader(fh))",
        "json.dump(doc, fh, indent=2)",
        'items = args.tie_group.split(",")',
        'label = "(" + ",".join(cols) + ")"',
        'fh.write("plain text line\\n")',
        '# fields = line.split(",")',
        'logger.info("a, b")',
    ],
)
def test_py_clean(line: str) -> None:
    """Library calls, CLI list parsing, labels and comments are not flagged."""
    assert not chio.scan_py("scripts/x/y.py", line + "\n"), line


@pytest.mark.parametrize(
    ("rel", "kind"),
    [
        ("source/a.cpp", "cpp"),
        ("include/gtopt/a.hpp", "cpp"),
        ("scripts/pkg/mod.py", "py"),
        ("tools/x.py", "py"),
        ("scripts/pkg/tests/test_mod.py", None),
        ("tools/test_x.py", None),
        ("scripts/conftest.py", None),
        ("test/source/test_a.cpp", None),
        ("docs/a.md", None),
        ("tools/check_handrolled_io.py", None),
    ],
)
def test_in_scope(rel: str, kind: str | None) -> None:
    """Library code is scanned; tests, docs and the checker itself are not."""
    assert chio.in_scope(rel) == kind


def test_allowlist_parse_errors() -> None:
    """Missing reasons and duplicates are reported."""
    allowed, errors = chio.load_allowlist(
        "# comment\n\nsource/a.cpp | ok reason\nsource/b.cpp\n"
        "source/a.cpp | again\nsource/c.cpp |   \n"
    )
    assert allowed == {"source/a.cpp": "ok reason"}
    assert len(errors) == 3


def _tree(tmp_path: Path, files: dict[str, str], allow: str) -> Path:
    for rel, text in files.items():
        p = tmp_path / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding="utf-8")
    (tmp_path / chio.ALLOW_FILE).parent.mkdir(parents=True, exist_ok=True)
    (tmp_path / chio.ALLOW_FILE).write_text(allow, encoding="utf-8")
    return tmp_path


def test_run_explicit_files(tmp_path: Path) -> None:
    """Explicit files: allowlisted ones pass, others are reported."""
    root = _tree(
        tmp_path,
        {
            "source/bad.cpp": "out += ',';\n",
            "source/ok.cpp": "out += ',';\n",
            "scripts/p/m.py": 'x = line.split(",")\n',
        },
        "source/ok.cpp | reason given here\n",
    )
    hits, errors = chio.run(
        root, ["source/bad.cpp", "source/ok.cpp", "scripts/p/m.py", "gone.py"]
    )
    assert not errors
    assert sorted(h.path for h in hits) == ["scripts/p/m.py", "source/bad.cpp"]


def test_run_full_reports_stale(tmp_path: Path, monkeypatch) -> None:
    """A full run flags allowlist entries that are gone or clean."""
    root = _tree(
        tmp_path,
        {"source/clean.cpp": "int x = 0;\n"},
        "source/clean.cpp | reason given here\nsource/gone.cpp | reason gone\n"
        "docs/a.md | out of scope reason\n",
    )
    (root / "docs").mkdir()
    (root / "docs/a.md").write_text("x\n", encoding="utf-8")
    monkeypatch.setattr(chio, "tracked_files", lambda _root: ["source/clean.cpp"])
    hits, errors = chio.run(root, None)
    assert not hits
    joined = "\n".join(errors)
    assert "no finding left" in joined
    assert "no such file" in joined
    assert "out of scope" in joined


def test_main_exit_codes(monkeypatch, capsys) -> None:
    """main(): 0 on a clean file, 1 on a violation or an allowlist error."""
    assert chio.main([str(ROOT / "tools" / "gtopt_compare_csv.py")]) == 0
    hit = chio.Hit("source/x.cpp", 3, "cpp-csv-sep", "out += ',';")
    monkeypatch.setattr(chio, "run", lambda _r, _f: ([hit], []))
    assert chio.main([]) == 1
    assert "source/x.cpp:3: [cpp-csv-sep]" in capsys.readouterr().out
    monkeypatch.setattr(chio, "run", lambda _r, _f: ([], ["stale entry"]))
    assert chio.main([]) == 1
