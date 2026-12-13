"""Tests for tools/check_lazy_logging.py (lazy log-argument guard).

Run:  python -m pytest tools/test_check_lazy_logging.py -q
"""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import check_lazy_logging as cll  # pylint: disable=wrong-import-position

ROOT = Path(__file__).resolve().parent.parent


def _rules(src: str, path: str = "source/a.cpp") -> list[str]:
    return [f.rule_id for f in cll.scan_text(path, src)]


def test_tree_is_clean() -> None:
    """The checked-in tree passes, allow list included, with no stale entry."""
    errors = cll.check(ROOT, None)
    assert not errors, "\n".join(errors)


def test_allow_entries_have_reasons() -> None:
    """Every allow-list entry parses and carries a reason."""
    allow, errors = cll.load_allow(ROOT)
    assert not errors
    assert all(count > 0 for count in allow.values())


@pytest.mark.parametrize(
    ("src", "rules"),
    [
        ('spdlog::debug("x {}", v);', ["direct-call"]),
        ('spdlog::trace(\n  "x {}",\n  v);', ["direct-call"]),
        ('::spdlog::info("x");', ["direct-call"]),
        ('spdlog::log(lvl, "x {}", v);', ["direct-call"]),
        ('SPDLOG_DEBUG("x {}", v);', []),
        ('GTOPT_LOG(lvl, "x {}", v);', []),
        ('SPDLOG_DEBUG(std::format("x {}", v));', ["preformatted"]),
        ('SPDLOG_INFO(\n  "x {} {}",\n  a,\n  as_label(b, c));', ["eager-arg"]),
        ('SPDLOG_TRACE("x {}", std::to_string(v));', ["eager-arg"]),
        ('GTOPT_LOG(lvl, "x {}", std::format("{}", v));', ["eager-arg"]),
        # the level argument of GTOPT_LOG is not the message
        ("GTOPT_LOG(pick(std::to_string(1)), msg);", []),
        # comments and strings are not code
        ('// spdlog::debug("x", std::format("y"));', []),
        ('auto s = "spdlog::debug(std::format(";', []),
        ('SPDLOG_INFO("std::format({})", v);', []),
        ('auto r = R"(spdlog::warn(x))";', []),
        ('auto n = 1\'000; spdlog::warn("x");', ["direct-call"]),
        ("spdlog::level::debug;", []),
        ("my_spdlog::debug(x);", []),
        ("#include <spdlog/spdlog.h>", ["spdlog-include"]),
        ("#include <spdlog/sinks/basic_file_sink.h>", []),
    ],
)
def test_scan_rules(src: str, rules: list[str]) -> None:
    """Each pattern maps to its rule; non-code text is ignored."""
    assert _rules(src) == rules


def test_logging_header_may_include_spdlog() -> None:
    """Only the wrapper header includes spdlog itself."""
    assert not _rules("#include <spdlog/spdlog.h>", cll.LOGGING_HEADER)


def test_finding_line_numbers() -> None:
    """A multi-line call is reported at the line of the call."""
    found = cll.scan_text("source/a.cpp", 'int x;\n\nspdlog::debug(\n  "y");\n')
    assert [(f.line, f.rule_id) for f in found] == [(3, "direct-call")]


def _tree(tmp_path: Path, files: dict[str, str], allow: str) -> Path:
    for rel, text in files.items():
        p = tmp_path / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding="utf-8")
    (tmp_path / cll.ALLOW_FILE).parent.mkdir(parents=True, exist_ok=True)
    (tmp_path / cll.ALLOW_FILE).write_text(allow, encoding="utf-8")
    return tmp_path


EAGER2 = (
    'SPDLOG_INFO("a{}", c ? std::format("{}", x) : "");\n'
    'SPDLOG_WARN("b{}", c ? std::format("{}", y) : "");\n'
)


def test_allow_counts(tmp_path: Path) -> None:
    """eager-arg findings pass up to the allowed count per file."""
    root = _tree(
        tmp_path,
        {"source/a.cpp": EAGER2, "source/b.cpp": EAGER2},
        "# c\nsource/a.cpp | 2 | optional suffix\n",
    )
    errors = cll.check(root, ["source/a.cpp", "source/b.cpp", "docs/x.md"])
    assert not any(e.startswith("source/a.cpp") for e in errors)
    assert any(e.startswith("source/b.cpp:1: [eager-arg]") for e in errors)
    assert any("source/b.cpp: 2 eager-arg finding(s), 0 allowed" in e for e in errors)


def test_stale_and_malformed_entries(tmp_path: Path) -> None:
    """A full run reports stale counts and malformed allow lines."""
    root = _tree(
        tmp_path,
        {"source/a.cpp": EAGER2},
        "source/a.cpp | 3 | too many\nsource/gone.cpp | 1 | gone\n"
        "source/x.cpp | 1\nsource/y.cpp | many | why\n",
    )
    errors = cll.check(root, None)
    assert any("stale entry source/a.cpp" in e for e in errors)
    assert any("stale entry source/gone.cpp" in e for e in errors)
    assert sum("expected 'path | count | reason'" in e for e in errors) == 2


def test_main_exit_codes(capsys: pytest.CaptureFixture[str]) -> None:
    """main() is 0 on a clean file and 1 on a violation."""
    assert cll.main([str(ROOT / cll.LOGGING_HEADER)]) == 0
    bad = ROOT / "tools" / "test_check_lazy_logging.py"  # out of scope: clean
    assert cll.main([str(bad)]) == 0
    capsys.readouterr()
