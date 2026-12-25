# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Input limits of the PAMPL parser, mirrored from the C++ solver.

PAMPL files can come from third parties (converters, shared cases, the
GUI, the web service), so gtopt bounds every resource a file can make its
parser consume (``include/gtopt/pampl_limits.hpp``).  This module applies
the same limits with the same defaults, so a file the checker passes is
not rejected by gtopt for a limit, and the other way round.
``tests/test_limits.py`` compares :data:`DEFAULT_LIMITS` with the C++
header.

The check is lexical: it tokenises the file (strings, comments,
numbers, identifiers) without building expressions, so the nesting depth
counts brackets and the token count includes every token of a statement.
"""

from __future__ import annotations

import math
import re
from dataclasses import dataclass
from typing import Iterable, Iterator


@dataclass(frozen=True)
class PamplLimits:  # pylint: disable=too-many-instance-attributes
    """Limits of one parse; the defaults are gtopt's (``pampl_limits``)."""

    enable: bool = True
    max_file_bytes: int = 64 * 1024 * 1024
    max_statements: int = 1_000_000
    max_expression_tokens: int = 1_000_000
    max_nesting_depth: int = 256
    max_identifier_length: int = 256
    max_string_length: int = 4096
    max_expansion_size: int = 1_000_000
    max_abs_value: float = 1e15
    reject_reserved_names: bool = True
    reject_trivial_constraints: bool = True
    require_utf8: bool = True


#: gtopt's defaults (``sanity_options.pampl_limits`` unset).
DEFAULT_LIMITS = PamplLimits()

#: Hard cap of the nesting depth (kept even when ``enable`` is false).
HARD_MAX_NESTING_DEPTH = 1024

#: Hard cap of a range / set expansion (kept even when ``enable`` is false).
HARD_MAX_EXPANSION_SIZE = 10_000_000

#: PAMPL statement keywords (``is_pampl_keyword`` in pampl_parser.cpp).
PAMPL_KEYWORDS = frozenset(
    {
        "param",
        "set",
        "var",
        "constraint",
        "inactive",
        "within",
        "default",
        "penalty",
        "hard",
        "soft",
        "rhs",
        "scope",
        "table",
        "read",
    }
)

#: Expression keywords (``ConstraintParser::is_reserved_name``).
EXPRESSION_KEYWORDS = frozenset(
    {
        "sum",
        "abs",
        "state",
        "prev",
        "max",
        "min",
        "if",
        "then",
        "else",
        "for",
        "in",
        "all",
        "and",
        "dur",
        "day",
        "scenario",
        "month",
    }
)

#: Singleton classes (``is_singleton_class_name``).
SINGLETON_CLASSES = frozenset({"options", "system", "stage", "block"})

#: Names a param / set / var may not take, besides the element types.
RESERVED_WORDS = PAMPL_KEYWORDS | EXPRESSION_KEYWORDS | SINGLETON_CLASSES

_UTF8_BOM = "﻿"
_RE_NUMBER = re.compile(r"(?:\d+(?:\.(?!\.)\d*)?|\.\d+)(?:[eE][+-]?\d+)?")
_RE_IDENT = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
_RE_TEMPLATE = re.compile(r"\{\{.*?\}\}|\{%.*?%\}|\{#.*?#\}", re.DOTALL)


@dataclass(frozen=True)
class LimitIssue:
    """One limit violation: message, 1-based line (None = whole file)."""

    message: str
    line: int | None
    action: str


@dataclass(frozen=True)
class _Token:
    kind: str  # "num", "ident", "str", "op", ";"
    text: str
    line: int
    value: float = 0.0


def _blank_templates(source: str) -> str:
    """Replace Jinja2 blocks by a neutral literal of the same line count."""

    def repl(match: re.Match[str]) -> str:
        return "0" + "\n" * match.group(0).count("\n")

    return _RE_TEMPLATE.sub(repl, source)


def _tokens(  # pylint: disable=too-many-branches
    source: str, limits: PamplLimits, findings: list[LimitIssue]
) -> Iterator[_Token]:
    """Tokenise like the C++ scanner; string / comment aware."""
    i = 0
    n = len(source)
    line = 1
    while i < n:
        c = source[i]
        if c == "\n":
            line += 1
            i += 1
            continue
        if c.isspace():
            i += 1
            continue
        if c == "#" or source.startswith("//", i):
            j = source.find("\n", i)
            i = n if j < 0 else j
            continue
        if c in "\"'":
            start_line = line
            j = i + 1
            text: list[str] = []
            bad_ctrl = False
            while j < n and source[j] != c:
                if source[j] == "\\" and j + 1 < n:
                    j += 1
                ch = source[j]
                if ch == "\n":
                    line += 1
                if (ord(ch) < 0x20 and ch != "\t") or ord(ch) == 0x7F:
                    bad_ctrl = True
                text.append(ch)
                j += 1
            if j >= n:
                findings.append(
                    _finding(
                        "unterminated string literal",
                        start_line,
                        "close the string with a matching quote",
                    )
                )
                return
            literal = "".join(text)
            if bad_ctrl:
                findings.append(
                    _finding(
                        "control character inside a string literal",
                        start_line,
                        "names and descriptions are printable text on one line",
                    )
                )
            if len(literal.encode("utf-8")) > limits.max_string_length:
                findings.append(
                    _finding(
                        f"string literal longer than the limit of "
                        f"{limits.max_string_length} bytes",
                        start_line,
                        "pampl_limits.max_string_length",
                    )
                )
            yield _Token("str", literal, start_line)
            i = j + 1
            continue
        m = _RE_NUMBER.match(source, i)
        if m:
            text_num = m.group(0)
            try:
                value = float(text_num)
            except ValueError:  # pragma: no cover - the regex is a float
                value = math.nan
            yield _Token("num", text_num, line, value)
            i = m.end()
            continue
        m = _RE_IDENT.match(source, i)
        if m:
            yield _Token("ident", m.group(0), line)
            i = m.end()
            continue
        if c == ";":
            yield _Token(";", c, line)
        elif source.startswith("..", i):
            yield _Token("op", "..", line)
            i += 2
            continue
        else:
            yield _Token("op", c, line)
        i += 1


def _finding(message: str, line: int | None, action: str) -> LimitIssue:
    return LimitIssue(message=message, line=line, action=action)


def _declared_kind(prev: list[_Token]) -> str | None:
    """Kind of declaration whose name the next token is, else None.

    ``param NAME``, ``set NAME`` and every name of ``var A, B, ...``.
    """
    if not prev or prev[0].kind != "ident":
        return None
    head = prev[0].text
    if head in ("param", "set") and len(prev) == 1:
        return head
    if head == "var" and (len(prev) == 1 or prev[-1].text == ","):
        return head
    return None


def check_bytes(
    data: bytes, limits: PamplLimits = DEFAULT_LIMITS
) -> tuple[str | None, list[LimitIssue]]:
    """File-level checks (size, UTF-8); return the decoded text and issues.

    The text is ``None`` when the file is rejected.
    """
    findings: list[LimitIssue] = []
    if limits.enable and len(data) > limits.max_file_bytes:
        findings.append(
            _finding(
                f"file of {len(data)} bytes exceeds the limit of "
                f"{limits.max_file_bytes} bytes",
                None,
                "pampl_limits.max_file_bytes",
            )
        )
        return None, findings
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError as exc:
        if limits.enable and limits.require_utf8:
            line = data[: exc.start].count(b"\n") + 1
            findings.append(
                _finding(
                    "invalid UTF-8 byte sequence",
                    line,
                    "save the file as UTF-8 (pampl_limits.require_utf8)",
                )
            )
            return None, findings
        text = data.decode("latin-1")
    return text.removeprefix(_UTF8_BOM), findings


def find_limit_issues(  # pylint: disable=too-many-branches,too-many-statements
    source: str,
    limits: PamplLimits = DEFAULT_LIMITS,
    element_types: Iterable[str] = (),
) -> list[LimitIssue]:
    """Apply gtopt's PAMPL input limits to *source*.

    *element_types* are reserved too (``gtopt_check_pampl._checks``
    passes its ``ELEMENT_TYPES``).
    """
    reserved = RESERVED_WORDS | frozenset(element_types)
    findings: list[LimitIssue] = []
    source = source.removeprefix(_UTF8_BOM)
    if not limits.enable:
        return findings
    if len(source.encode("utf-8", "surrogatepass")) > limits.max_file_bytes:
        findings.append(
            _finding(
                f"input exceeds the limit of {limits.max_file_bytes} bytes",
                None,
                "pampl_limits.max_file_bytes",
            )
        )
        return findings

    max_depth = max(1, min(limits.max_nesting_depth, HARD_MAX_NESTING_DEPTH))
    statements = 0
    stmt_tokens = 0
    depth = 0
    prev: list[_Token] = []  # tokens of the current statement
    reported_depth = False

    for tok in _tokens(_blank_templates(source), limits, findings):
        if tok.kind == ";":
            if prev:
                statements += 1
            if statements > limits.max_statements:
                findings.append(
                    _finding(
                        f"more than {limits.max_statements} statements",
                        tok.line,
                        "pampl_limits.max_statements",
                    )
                )
                return findings
            prev = []
            stmt_tokens = 0
            depth = 0
            reported_depth = False
            continue
        stmt_tokens += 1
        if stmt_tokens == limits.max_expression_tokens + 1:
            findings.append(
                _finding(
                    f"statement has more than {limits.max_expression_tokens} tokens",
                    tok.line,
                    "pampl_limits.max_expression_tokens",
                )
            )
        if tok.kind == "op" and tok.text in "([":
            depth += 1
            if depth > max_depth and not reported_depth:
                reported_depth = True
                findings.append(
                    _finding(
                        f"nested too deeply (more than {max_depth} levels)",
                        tok.line,
                        "pampl_limits.max_nesting_depth",
                    )
                )
        elif tok.kind == "op" and tok.text in ")]":
            depth = max(0, depth - 1)
        elif tok.kind == "ident":
            if len(tok.text) > limits.max_identifier_length:
                findings.append(
                    _finding(
                        f"identifier longer than the limit of "
                        f"{limits.max_identifier_length} characters",
                        tok.line,
                        "pampl_limits.max_identifier_length",
                    )
                )
            kind = _declared_kind(prev)
            if limits.reject_reserved_names and kind and tok.text in reserved:
                findings.append(
                    _finding(
                        f"'{tok.text}' is a reserved word and cannot name a {kind}",
                        tok.line,
                        "rename it (pampl_limits.reject_reserved_names)",
                    )
                )
        elif tok.kind == "num":
            if not math.isfinite(tok.value) or abs(tok.value) > limits.max_abs_value:
                findings.append(
                    _finding(
                        f"numeric literal {tok.text} exceeds the magnitude "
                        f"limit {limits.max_abs_value:g}",
                        tok.line,
                        "rescale (pampl_limits.max_abs_value)",
                    )
                )
            # `a..b` range expansion.
            if (
                len(prev) >= 2
                and prev[-1].kind == "op"
                and prev[-1].text == ".."
                and prev[-2].kind == "num"
            ):
                count = int(tok.value) - int(prev[-2].value) + 1
                if count > min(limits.max_expansion_size, HARD_MAX_EXPANSION_SIZE):
                    findings.append(
                        _finding(
                            f"range {prev[-2].text}..{tok.text} expands past "
                            "the limit of "
                            f"{min(limits.max_expansion_size, HARD_MAX_EXPANSION_SIZE)}"
                            " values",
                            tok.line,
                            "pampl_limits.max_expansion_size",
                        )
                    )
        prev.append(tok)
    return findings
