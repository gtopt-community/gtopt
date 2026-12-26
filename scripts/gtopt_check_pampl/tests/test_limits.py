# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the PAMPL input limits mirrored from gtopt (``_limits``)."""

from __future__ import annotations

import configparser
import re
from dataclasses import fields
from pathlib import Path

import pytest

from gtopt_check_pampl._checks import ELEMENT_TYPES, Severity, run_all_checks
from gtopt_check_pampl._config import CHECK_DEFAULTS
from gtopt_check_pampl._limits import (
    DEFAULT_LIMITS,
    EXPRESSION_KEYWORDS,
    HARD_MAX_EXPANSION_SIZE,
    HARD_MAX_NESTING_DEPTH,
    PAMPL_KEYWORDS,
    SINGLETON_CLASSES,
    PamplLimits,
    check_bytes,
    find_limit_issues,
)
from gtopt_check_pampl.gtopt_check_pampl import check_pampl

REPO_ROOT = Path(__file__).resolve().parents[3]
LIMITS_HPP = REPO_ROOT / "include" / "gtopt" / "pampl_limits.hpp"
LIMITS_CONF = REPO_ROOT / "share" / "gtopt" / "defaults" / "ampl" / "limits.conf"
CPARSER_CPP = REPO_ROOT / "source" / "constraint_parser.cpp"
PPARSER_CPP = REPO_ROOT / "source" / "pampl_parser.cpp"


def _issues(source: str, **kw: object) -> list[str]:
    limits = PamplLimits(**kw)  # type: ignore[arg-type]
    return [i.message for i in find_limit_issues(source, limits, ELEMENT_TYPES)]


# ── Sync with the C++ solver ─────────────────────────────────────────────────


def _cpp_default(name: str) -> str:
    """The value the solver loads: its defaults file, not the C++ header."""
    conf = configparser.ConfigParser()
    conf.read_string(LIMITS_CONF.read_text(encoding="utf-8"))
    return conf["sanity.pampl-limits"][name.replace("_", "-")]


@pytest.mark.skipif(not LIMITS_HPP.exists(), reason="no C++ source tree")
@pytest.mark.parametrize(
    "name",
    [
        "max_file_bytes",
        "max_statements",
        "max_expression_tokens",
        "max_nesting_depth",
        "max_identifier_length",
        "max_string_length",
        "max_expansion_size",
        "max_abs_value",
    ],
)
def test_defaults_match_cpp(name: str) -> None:
    """Every numeric default equals the C++ one."""
    cpp = _cpp_default(name)
    value = eval(cpp, {"__builtins__": {}})  # pylint: disable=eval-used
    assert getattr(DEFAULT_LIMITS, name) == value


@pytest.mark.skipif(not LIMITS_HPP.exists(), reason="no C++ source tree")
def test_field_set_matches_cpp() -> None:
    """The Python dataclass has exactly the C++ struct's option fields."""
    text = LIMITS_HPP.read_text(encoding="utf-8")
    cpp_fields = set(re.findall(r"^\s*Opt(?:Bool|Int|Real)\s+(\w+)\s*\{\}", text, re.M))
    assert cpp_fields == {f.name for f in fields(PamplLimits)}
    hard = re.search(r"hard_max_nesting_depth\s*=\s*(\d+)", text)
    assert hard and int(hard.group(1)) == HARD_MAX_NESTING_DEPTH
    hard = re.search(r"hard_max_expansion_size\s*=\s*([\d']+)", text)
    assert hard and int(hard.group(1).replace("'", "")) == HARD_MAX_EXPANSION_SIZE


@pytest.mark.skipif(not CPARSER_CPP.exists(), reason="no C++ source tree")
def test_reserved_words_match_cpp() -> None:
    """The keyword lists equal the C++ ones."""

    def words(path: Path, marker: str) -> set[str]:
        text = path.read_text(encoding="utf-8")
        start = text.index(marker)
        # `kKeywords {...};` or `kKeywords = std::to_array<...>({...});`
        block = text[start : text.index("}", start)]
        return set(re.findall(r'"(\w+)"', block))

    assert words(CPARSER_CPP, "kKeywords") == set(EXPRESSION_KEYWORDS)
    assert words(PPARSER_CPP, "kKeywords") == set(PAMPL_KEYWORDS)
    singleton = CPARSER_CPP.read_text(encoding="utf-8")
    start = singleton.index("is_singleton_class_name(std::string_view name)")
    block = singleton[start : singleton.index("}", start)]
    assert set(re.findall(r'"(\w+)"', block)) == set(SINGLETON_CLASSES)


def test_limits_check_is_on_by_default() -> None:
    assert CHECK_DEFAULTS["limits"] == "true"


# ── Each limit at / below / above its boundary ──────────────────────────────


def test_identifier_length_boundary() -> None:
    assert not _issues("param " + "n" * 20 + " = 1;", max_identifier_length=20)
    assert _issues("param " + "n" * 21 + " = 1;", max_identifier_length=20)


def test_string_length_boundary() -> None:
    ok = "constraint c 'dddd': generator('g').generation <= 1;"
    assert not _issues(ok, max_string_length=4)
    assert _issues(ok.replace("dddd", "ddddd"), max_string_length=4)


def test_statement_count_boundary() -> None:
    src = "param a = 1; param b = 2; param c = 3;"
    assert not _issues(src, max_statements=3)
    assert _issues(src, max_statements=2)


def test_token_count_boundary() -> None:
    src = "param a = 1 + 2;"  # param a = 1 + 2 -> 6 tokens
    assert not _issues(src, max_expression_tokens=6)
    assert _issues(src, max_expression_tokens=5)


def test_nesting_depth_boundary() -> None:
    assert not _issues("param a = ((1));", max_nesting_depth=2)
    assert _issues("param a = (((1)));", max_nesting_depth=2)
    # clamped to the hard maximum
    deep = "param a = " + "(" * 1500 + "1" + ")" * 1500 + ";"
    assert _issues(deep, max_nesting_depth=100_000)


def test_expansion_boundary() -> None:
    src = "x <= 1, for(block in {lo}..{hi});"
    assert not _issues(src.format(lo=1, hi=10), max_expansion_size=10)
    assert _issues(src.format(lo=1, hi=11), max_expansion_size=10)
    assert _issues("if stage in {0..2147483647} then (x) <= 5;")
    # clamped to the hard maximum
    huge = "if stage in {0..2147483647} then (x) <= 5;"
    assert _issues(huge, max_expansion_size=2**40)


def test_magnitude_boundary() -> None:
    assert not _issues("param a = 1e15;")
    assert _issues("param a = 1.5e15;")
    assert not _issues("param a = 10;", max_abs_value=10.0)
    assert _issues("param a = 10.5;", max_abs_value=10.0)


def test_file_size_boundary() -> None:
    src = "param a = 1;"
    assert not _issues(src, max_file_bytes=len(src))
    assert _issues(src, max_file_bytes=len(src) - 1)


@pytest.mark.parametrize(
    "decl",
    [
        "param sum = 1;",
        "param generator = 1;",
        "set for within stage := 1;",
        "var stage;",
    ],
)
def test_reserved_names(decl: str) -> None:
    assert any("reserved" in m for m in _issues(decl))
    assert not _issues(decl, reject_reserved_names=False)


def test_reserved_name_only_in_declaration_position() -> None:
    assert not _issues("param cap = 1; sum(generator(all).generation) <= cap;")


def test_disabled_reports_nothing() -> None:
    assert not _issues("param sum = 1e300;", enable=False)


# ── Malformed input classes ─────────────────────────────────────────────────


def test_control_character_in_string() -> None:
    assert any("control" in m for m in _issues("constraint c 'a\x1bb': x <= 1;"))


def test_unterminated_string() -> None:
    assert any("unterminated" in m for m in _issues("constraint c: g('a).x <= 1;"))


def test_semicolon_in_comment_and_string_not_a_statement() -> None:
    src = "constraint c: generator('a;b').generation <= 10 # x; y; z\n;"
    assert not _issues(src, max_statements=1)


def test_template_blocks_are_neutral() -> None:
    src = "param m[month] = [{{ values | join(', ') }}];\n"
    assert not _issues(src)


def test_check_bytes_size_and_utf8() -> None:
    text, issues = check_bytes(b"\xef\xbb\xbfparam a = 1;")
    assert text == "param a = 1;" and not issues
    text, issues = check_bytes(b"param a = 1;\n# caf\xe9\n")
    assert text is None and issues[0].line == 2
    text, issues = check_bytes(b"# caf\xe9\n", PamplLimits(require_utf8=False))
    assert text is not None and not issues
    text, issues = check_bytes(b"x" * 11, PamplLimits(max_file_bytes=10))
    assert text is None and "exceeds" in issues[0].message


def test_run_all_checks_reports_limits_as_critical() -> None:
    findings = run_all_checks("param sum = 1;")
    lim = [f for f in findings if f.check_id == "limits"]
    assert lim and lim[0].severity == Severity.CRITICAL and lim[0].line == 1


def test_cli_does_not_crash_on_non_utf8(tmp_path: Path) -> None:
    bad = tmp_path / "bad.pampl"
    bad.write_bytes(b"param a = 1;\n# caf\xe9\n")
    cfg = tmp_path / "gtopt.conf"
    assert check_pampl([str(bad)], config_path=cfg) == 1


# ── Committed files pass ────────────────────────────────────────────────────


def _committed_pampl() -> list[Path]:
    out = []
    for sub in ("cases", "scripts"):
        root = REPO_ROOT / sub
        if root.exists():
            out += [
                p
                for p in root.rglob("*.pampl")
                if "/errors/" not in p.as_posix() and ".venv" not in p.parts
            ]
            out += [p for p in root.rglob("*.tampl") if "/errors/" not in p.as_posix()]
    return sorted(out)


@pytest.mark.parametrize("path", _committed_pampl(), ids=lambda p: p.name)
def test_committed_files_pass_limits(path: Path) -> None:
    text, issues = check_bytes(path.read_bytes())
    assert text is not None and not issues
    assert not find_limit_issues(text, DEFAULT_LIMITS, ELEMENT_TYPES)
