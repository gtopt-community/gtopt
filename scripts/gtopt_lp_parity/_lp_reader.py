# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Structured reader for CPLEX-LP-format files (no solver dependency).

Reads the objective, the constraints, the bounds and the integrality
sections of an LP file into an :class:`LpModel`.  It targets the files
CPLEX, HiGHS, CLP/CBC and gtopt write: one ``name: expr sense rhs``
statement per constraint (free line layout), linear terms only.

Sections that a continuous LP must not have (``General``, ``Binary``,
``Semi-continuous``, ``SOS``, indicator rows) are recorded, never
dropped, so a caller can report them.
"""

from __future__ import annotations

import math
import re
from dataclasses import dataclass, field
from pathlib import Path

from gtopt_check_lp._compress import read_lp_text

INF = math.inf
# Solvers write "no bound" as 1e20 (CLP, HiGHS) or 1e30 (CPLEX, MPS habit).
INFINITY_THRESHOLD = 1e20

# Characters CPLEX accepts in a name besides letters and digits.
_NAME_EXTRA = r"_!\"#$%&()/,.;?@`'{}|~\[\]"
_TOKEN_RE = re.compile(
    r"(?P<num>(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?)(?![A-Za-z_])"
    rf"|(?P<name>[A-Za-z{_NAME_EXTRA}][A-Za-z0-9{_NAME_EXTRA}]*)"
    r"|(?P<op>->|<=|>=|=<|=>|<|>|=|\+|-|:|\^|\*)"
)

# Section headers, matched on a whole (comment-stripped, lower-cased) line.
_SECTION_RE = re.compile(
    r"^(?:(?P<objective>minimi[sz]e|maximi[sz]e|minimum|maximum|min|max)"
    r"|(?P<rows>subject\s+to|such\s+that|st|s\.t\.|st\.)"
    r"|(?P<lazy>lazy\s+constraints?|user\s+cuts?)"
    r"|(?P<bounds>bounds?)"
    r"|(?P<general>generals?|gen|integers?)"
    r"|(?P<binary>binary|binaries|bin)"
    r"|(?P<semi>semi-continuous|semis?)"
    r"|(?P<sos>sos)"
    r"|(?P<pwl>pwl)"
    r"|(?P<end>end))$"
)

_SENSES = {"<=": "L", "=<": "L", "<": "L", ">=": "G", "=>": "G", ">": "G", "=": "E"}
_INF_WORDS = frozenset({"inf", "infinity"})


class LpFormatError(ValueError):
    """The file is not a readable CPLEX-LP-format model."""


@dataclass
class Column:
    """One variable: bounds, objective coefficient and matrix nonzeros."""

    name: str
    lb: float = 0.0
    ub: float = INF
    obj: float = 0.0
    nnz: int = 0
    in_bounds: bool = False


@dataclass
class Row:
    """One constraint ``sum(coef * column) sense rhs``.

    *sense* is ``E``, ``L``, ``G`` or ``R`` (ranged: ``rhs <= row <=
    rhs_upper``).  A column appears once in *terms*, never with a zero
    coefficient.
    """

    name: str
    sense: str
    rhs: float
    terms: list[tuple[str, float]]
    indicator: bool = False
    rhs_upper: float | None = None  # sense ``R`` only


@dataclass
class LpModel:
    """A parsed LP: columns by name (file order), rows, special sections."""

    path: str = ""
    name: str = ""
    maximize: bool = False
    obj_name: str = ""
    obj_constant: float = 0.0
    columns: dict[str, Column] = field(default_factory=dict)
    rows: list[Row] = field(default_factory=list)
    generals: list[str] = field(default_factory=list)
    binaries: list[str] = field(default_factory=list)
    semis: list[str] = field(default_factory=list)
    sos_sets: int = 0
    pwl_terms: int = 0
    quadratic: bool = False

    def column(self, name: str) -> Column:
        """Return the column called *name*, creating it on first use."""
        col = self.columns.get(name)
        if col is None:
            col = self.columns[name] = Column(name)
        return col

    @property
    def nnz(self) -> int:
        """Number of matrix nonzeros (terms of all rows)."""
        return sum(len(row.terms) for row in self.rows)

    @property
    def n_indicators(self) -> int:
        """Number of indicator constraints."""
        return sum(1 for row in self.rows if row.indicator)


Token = tuple[str, str]  # (kind, text): kind in {"num", "name", "op"}


def _tokenize(text: str, where: str) -> list[Token]:
    tokens: list[Token] = []
    pos = 0
    for match in _TOKEN_RE.finditer(text):
        if text[pos : match.start()].strip():
            bad = text[pos : match.start()].strip()
            raise LpFormatError(f"{where}: unexpected text {bad[:40]!r}")
        pos = match.end()
        kind = match.lastgroup or "op"
        tokens.append((kind, match.group()))
    if text[pos:].strip():
        raise LpFormatError(f"{where}: unexpected text {text[pos:].strip()[:40]!r}")
    return tokens


def _split_sections(text: str) -> tuple[str, list[tuple[str, str, str]]]:
    """Return (problem name, [(section kind, header word, body)])."""
    name = ""
    sections: list[tuple[str, str, str]] = []
    kind = ""
    header = ""
    body: list[str] = []
    for raw in text.splitlines():
        cut = raw.find("\\")
        if cut >= 0:
            comment = raw[cut + 1 :].strip()
            if comment.lower().startswith("problem name:"):
                name = comment.split(":", 1)[1].strip()
            raw = raw[:cut]
        line = raw.strip()
        if not line:
            continue
        match = _SECTION_RE.match(line.lower())
        if match:
            if kind:
                sections.append((kind, header, "\n".join(body)))
            kind = match.lastgroup or ""
            header = line.lower()
            body = []
            if kind == "end":
                break
        elif kind:
            body.append(line)
        else:
            raise LpFormatError(f"text before the objective section: {line[:40]!r}")
    if kind:
        sections.append((kind, header, "\n".join(body)))
    return name, sections


def _number(tokens: list[Token], i: int, where: str) -> tuple[float, int]:
    """Read ``[sign] number|inf`` at *i*; return (value, next index)."""
    sign = 1.0
    while i < len(tokens) and tokens[i] in (("op", "+"), ("op", "-")):
        if tokens[i][1] == "-":
            sign = -sign
        i += 1
    if i < len(tokens):
        kind, text = tokens[i]
        if kind == "num":
            return sign * float(text), i + 1
        if kind == "name" and text.lower() in _INF_WORDS:
            return sign * INF, i + 1
    raise LpFormatError(f"{where}: number expected")


def _linear_terms(
    tokens: list[Token],
    i: int,
    where: str,
    line_starts: frozenset[int] | None = None,
) -> tuple[list[tuple[str, float]], float, int]:
    """Read ``[sign] [coef] name ...`` up to a sense operator or the end.

    Returns (terms, constant, next index).  A bare number is a constant;
    ``inf`` / ``infinity`` is a number.

    With *line_starts* (token indices that begin a line) the expression
    is a right-hand side: it also ends where the next statement starts
    without a label, i.e. at a number or name that follows a complete
    operand with no operator in between (a name right after a number is
    its term, unless it begins a new line).
    """
    terms: list[tuple[str, float]] = []
    constant = 0.0
    sign = 1.0
    coef: float | None = None
    last = "start"  # "start", "op", "num" or "term"
    n = len(tokens)
    while i < n:
        kind, text = tokens[i]
        if kind == "op":
            if text in _SENSES or text == "->":
                break
            if text not in "+-":
                raise LpFormatError(f"{where}: unsupported operator {text!r}")
            if coef is not None:
                constant += sign * coef
                coef, sign = None, 1.0
            if text == "-":
                sign = -sign
            last = "op"
        elif kind == "num" or text.lower() in _INF_WORDS:
            if last in ("num", "term") and line_starts is not None:
                break
            if coef is not None:
                raise LpFormatError(f"{where}: two numbers in a row near {text}")
            coef = float(text) if kind == "num" else INF
            last = "num"
        else:
            if i + 1 < n and tokens[i + 1] == ("op", ":"):
                break  # the label of the next statement
            if line_starts is not None and (
                last == "term" or (last == "num" and i in line_starts)
            ):
                break
            terms.append((text, sign * (1.0 if coef is None else coef)))
            coef, sign = None, 1.0
            last = "term"
        i += 1
    if last == "op":
        raise LpFormatError(f"{where}: number or name expected after an operator")
    if line_starts is not None and last == "start":
        raise LpFormatError(f"{where}: number expected")
    if coef is not None:
        constant += sign * coef
    return terms, constant, i


def _parse_objective(model: LpModel, header: str, body: str) -> None:
    model.maximize = header.startswith("max")
    if "[" in body:
        model.quadratic = True
        body = re.sub(r"[+-]?\s*\[[^\]]*\]\s*(/\s*2)?", " ", body)
    tokens = _tokenize(body, "objective")
    i = 0
    if len(tokens) > 1 and tokens[0][0] == "name" and tokens[1] == ("op", ":"):
        model.obj_name = tokens[0][1]
        i = 2
    terms, constant, i = _linear_terms(tokens, i, "objective")
    if i != len(tokens):
        raise LpFormatError(f"objective: unexpected token {tokens[i][1]!r}")
    model.obj_constant = constant
    for name, coef in terms:
        model.column(name).obj += coef


def _clip_inf(value: float) -> float:
    """Return *value*, or +-inf when it is a solver "infinity" (>= 1e20)."""
    if abs(value) >= INFINITY_THRESHOLD:
        return math.copysign(INF, value)
    return value


def _merge_terms(*parts: tuple[float, list[tuple[str, float]]]) -> dict[str, float]:
    """Sum ``factor * terms`` per column, in order of first appearance."""
    merged: dict[str, float] = {}
    for factor, terms in parts:
        for name, coef in terms:
            merged[name] = merged.get(name, 0.0) + factor * coef
    return merged


def _row_limits(
    where: str,
    senses: list[str],
    exprs: list[tuple[list[tuple[str, float]], float]],
) -> tuple[dict[str, float], str, float, float | None]:
    """Return (terms, sense, rhs, upper RHS) of a parsed row statement.

    One sense: ``expr sense expr``; the columns of the right side move to
    the left with the sign flipped.  Two senses: the ranged row
    ``number <= expr <= number`` (or both ``>=``), returned with sense
    ``R``, the lower limit as RHS and the upper limit apart; a ranged row
    with one infinite limit is the plain ``L`` / ``G`` row, with equal
    limits the ``E`` row.
    """
    if len(senses) == 1:
        (left, left_const), (right, right_const) = exprs
        merged = _merge_terms((1.0, left), (-1.0, right))
        return merged, senses[0], _clip_inf(right_const - left_const), None
    (left, low), (middle, shift), (right, high) = exprs
    if left or right or senses[0] != senses[1] or senses[0] == "E":
        raise LpFormatError(
            f"{where}: a ranged row is 'number <= expression <= number'"
        )
    if senses[0] == "G":
        low, high = high, low
    low, high = _clip_inf(low - shift), _clip_inf(high - shift)
    merged = _merge_terms((1.0, middle))
    if low == high:
        return merged, "E", low, None
    if math.isinf(low) and not math.isinf(high):
        return merged, "L", high, None
    if math.isinf(high) and not math.isinf(low):
        return merged, "G", low, None
    return merged, "R", low, high


def _parse_rows(model: LpModel, body: str, section: str) -> None:
    tokens: list[Token] = []
    starts: set[int] = set()
    for line in body.splitlines():
        starts.add(len(tokens))
        tokens.extend(_tokenize(line, section))
    line_starts = frozenset(starts)
    n = len(tokens)
    i = 0
    while i < n:
        name = ""
        if i + 1 < n and tokens[i][0] == "name" and tokens[i + 1] == ("op", ":"):
            name = tokens[i][1]
            i += 2
        where = f"{section} row {name or len(model.rows) + 1}"
        exprs = [_linear_terms(tokens, i, where)]
        i = exprs[0][2]
        indicator = False
        if i + 2 < n and tokens[i] == ("op", "=") and tokens[i + 2] == ("op", "->"):
            # ``name: bin = 0|1 -> linear constraint``: keep the binary column
            indicator = True
            for col_name, _coef in exprs[0][0]:
                model.column(col_name)
            exprs = [_linear_terms(tokens, i + 3, where)]
            i = exprs[0][2]
        senses: list[str] = []
        while i < n and tokens[i][1] in _SENSES and len(senses) < 2:
            senses.append(_SENSES[tokens[i][1]])
            exprs.append(_linear_terms(tokens, i + 1, where, line_starts))
            i = exprs[-1][2]
        if not senses:
            raise LpFormatError(f"{where}: sense (<=, >=, =) expected")
        merged, sense, rhs, upper = _row_limits(
            where, senses, [(terms, constant) for terms, constant, _i in exprs]
        )
        terms = []
        for col_name, coef in merged.items():
            col = model.column(col_name)
            if coef:  # a zero coefficient is not a matrix nonzero
                col.nnz += 1
                terms.append((col_name, coef))
        name = name or f"_row{len(model.rows) + 1}"
        model.rows.append(Row(name, sense, rhs, terms, indicator, upper))


def _parse_bounds(model: LpModel, body: str) -> None:
    for line in body.splitlines():
        tokens = _tokenize(line, "bounds")
        where = f"bounds line {line[:40]!r}"
        names = [
            k
            for k, (kind, text) in enumerate(tokens)
            if kind == "name" and text.lower() not in _INF_WORDS | {"free"}
        ]
        if len(names) != 1:
            raise LpFormatError(f"{where}: exactly one variable expected")
        k = names[0]
        col = model.column(tokens[k][1])
        col.in_bounds = True
        rest = tokens[k + 1 :]
        if len(rest) == 1 and rest[0][0] == "name":
            if rest[0][1].lower() != "free":
                raise LpFormatError(f"{where}: operator expected after the name")
            col.lb, col.ub = -INF, INF
            continue
        if k:
            if tokens[k - 1][1] not in _SENSES:
                raise LpFormatError(f"{where}: operator expected before the name")
            value, end = _number(tokens, 0, where)
            if end != k - 1:
                raise LpFormatError(f"{where}: malformed left bound")
            _apply_bound(col, _flip(_SENSES[tokens[k - 1][1]]), value)
        if rest:
            if rest[0][1] not in _SENSES:
                raise LpFormatError(f"{where}: operator expected after the name")
            value, end = _number(rest, 1, where)
            if end != len(rest):
                raise LpFormatError(f"{where}: malformed right bound")
            _apply_bound(col, _SENSES[rest[0][1]], value)
        elif not k:
            raise LpFormatError(f"{where}: no bound given")


def _flip(sense: str) -> str:
    return {"L": "G", "G": "L"}.get(sense, sense)


def _apply_bound(col: Column, sense: str, value: float) -> None:
    """Apply ``col sense value`` (``L``: upper, ``G``: lower, ``E``: fix)."""
    value = _clip_inf(value)
    if sense in "LE":
        col.ub = value
    if sense in "GE":
        col.lb = value


def _parse_names(model: LpModel, body: str, target: list[str]) -> None:
    for kind, text in _tokenize(body, "integrality section"):
        if kind == "name":
            model.column(text)
            target.append(text)


def parse_lp_text(text: str, path: str = "") -> LpModel:
    """Parse LP-format *text* into an :class:`LpModel`."""
    model = LpModel(path=path)
    model.name, sections = _split_sections(text)
    if not sections or sections[0][0] != "objective":
        raise LpFormatError(f"{path or 'LP text'}: no objective section")
    for kind, header, body in sections:
        if kind == "objective":
            _parse_objective(model, header, body)
        elif kind in ("rows", "lazy"):
            _parse_rows(model, body, header)
        elif kind == "bounds":
            _parse_bounds(model, body)
        elif kind == "general":
            _parse_names(model, body, model.generals)
        elif kind == "binary":
            _parse_names(model, body, model.binaries)
        elif kind == "semi":
            _parse_names(model, body, model.semis)
        elif kind == "sos":
            model.sos_sets += sum(1 for line in body.splitlines() if "::" in line)
        elif kind == "pwl":
            model.pwl_terms += sum(1 for line in body.splitlines() if ":" in line)
    for name in model.binaries:
        col = model.columns[name]
        if not col.in_bounds:
            col.lb, col.ub = 0.0, 1.0
    return model


def read_lp(path: str | Path) -> LpModel:
    """Read an LP file (plain, ``.gz`` or ``.zst``) into an :class:`LpModel`."""
    lp_path = Path(path)
    return parse_lp_text(read_lp_text(lp_path), str(lp_path))
