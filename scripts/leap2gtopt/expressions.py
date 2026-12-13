# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Evaluator for the common subset of LEAP expressions.

LEAP's Analysis-view export ("Export to Excel") carries expressions, not
yearly values.  This module evaluates the subset that national models
use for demand drivers; anything else raises :class:`ExpressionError`
and the record is reported as unconverted (the fix is a LEAP export with
yearly values, see ``docs/scripts/leap2gtopt.md``).

Supported::

    numbers (``2%`` = 0.02), + - * / ^, parentheses, unary minus
    Interp(y1, v1, ..., yn, vn [, r])  linear between points, flat before,
                                       flat (or growing at r) after
    Data(y1, v1, ...)                  same as Interp
    Step(y1, v1, ...)                  each value holds until the next year
    Growth(r)                          previous-year value x (1 + r)
    GrowthAs(<ref>, e)                 previous x (1 + e (X_t / X_t-1 - 1))
    Remainder(x)                       x minus the sibling shares (the
                                       demand walk resolves it)
    <ref>                              another branch's value in the year:
                                       ``Key\\GDP``, ``Key\\Pop[Million]``,
                                       ``Demand\\Ind:Activity Level[t]``

Names are case-insensitive; arguments are separated by ``,`` or ``;``
(LEAP's export writes ``;``).  A reference is resolved by the caller's
``ref`` callback (path, variable or ``None``, year) -> value; the unit in
brackets is ignored (the referenced value is used as stored).
"""

from __future__ import annotations

import math
import re
from collections.abc import Callable, Sequence
from dataclasses import dataclass

__all__ = [
    "Evaluation",
    "ExpressionError",
    "RefFn",
    "evaluate",
    "is_remainder",
    "remainder_total",
]

#: (path, variable or None, year) -> value of a referenced branch.
RefFn = Callable[[str, "str | None", int], float]


class ExpressionError(ValueError):
    """An expression outside the supported subset."""


_TOKEN = re.compile(r"\s*(?:(\d+(?:\.\d*)?(?:[eE][-+]?\d+)?%?)|([A-Za-z_]\w*)|(.))")
_ROOTS = r"(?:Key|Key Assumptions|Demand|Transformation|Resources|Indicators)"
_REF = re.compile(
    _ROOTS + r"\\[^\[\];,()+*/^]+?(?::[^\[\];,()+*/^]+?)?(?:\[[^\]]*\])?"
    r"(?=\s*(?:$|[;,)+*/^-]))",
    re.IGNORECASE,
)


@dataclass(frozen=True)
class Evaluation:
    """Context of one evaluation."""

    year: int
    base_year: int
    previous: float | None = None
    ref: RefFn | None = None
    #: The branch's base-year (Current Accounts) value: the implicit first
    #: point of ``Interp`` / ``Step`` when their first year is later.
    base_value: float | None = None


def _tokens(text: str) -> list[str]:
    out: list[str] = []
    pos = 0
    while pos < len(text):
        match = _TOKEN.match(text, pos)
        if match is None:
            break
        tok = match.group(1) or match.group(2) or match.group(3)
        if tok and not tok.isspace():
            out.append(tok)
        pos = match.end()
    return out


def _split_ref(ref: str) -> tuple[str, str | None]:
    """``Key\\A\\B:Var[unit]`` -> (``Key\\A\\B``, ``Var``)."""
    ref = re.sub(r"\[[^\]]*\]\s*$", "", ref).strip()
    if ":" in ref:
        path, var = ref.split(":", 1)
        return path.strip(), var.strip()
    return ref, None


def _with_base(args: Sequence[float], ctx: Evaluation) -> list[float]:
    """Prepend (base year, base value) when the first point is later (LEAP)."""
    out = list(args)
    if (
        ctx.base_value is not None
        and len(out) >= 2
        and min(out[0 : len(out) - len(out) % 2 : 2]) > ctx.base_year
    ):
        out[0:0] = [float(ctx.base_year), ctx.base_value]
    return out


def _interp(args: Sequence[float], year: int) -> float:
    if len(args) < 2:
        raise ExpressionError("Interp needs year/value pairs")
    if len(args) % 2:
        rate, args = args[-1], args[:-1]
        last_year, last_value = max(
            (args[i], args[i + 1]) for i in range(0, len(args), 2)
        )
        if year > last_year:
            return last_value * math.pow(1.0 + rate, year - last_year)
    pairs = sorted((args[i], args[i + 1]) for i in range(0, len(args), 2))
    if year <= pairs[0][0]:
        return pairs[0][1]
    for (y0, v0), (y1, v1) in zip(pairs, pairs[1:]):
        if y0 <= year <= y1:
            return v0 + (v1 - v0) * (year - y0) / (y1 - y0)
    return pairs[-1][1]


def _step(args: Sequence[float], year: int) -> float:
    if len(args) < 2 or len(args) % 2:
        raise ExpressionError("Step needs year/value pairs")
    value = args[1]
    for i in range(0, len(args), 2):
        if year >= args[i]:
            value = args[i + 1]
    return value


class _Parser:
    def __init__(self, text: str, ctx: Evaluation) -> None:
        self.refs: list[str] = []
        self.text = text
        self.ctx = ctx

        def stash(match: re.Match[str]) -> str:
            self.refs.append(match.group(0))
            return f" __ref{len(self.refs) - 1} "

        self.toks = _tokens(_REF.sub(stash, text.strip()))
        self.pos = 0

    def peek(self) -> str | None:
        return self.toks[self.pos] if self.pos < len(self.toks) else None

    def take(self, expected: str | None = None) -> str:
        tok = self.peek()
        if tok is None or (expected is not None and tok != expected):
            raise ExpressionError(f"expected {expected or 'more'} in {self.text!r}")
        self.pos += 1
        return tok

    def parse(self) -> float:
        value = self.expr()
        if self.peek() is not None:
            raise ExpressionError(f"unexpected {self.peek()!r} in {self.text!r}")
        return value

    def expr(self) -> float:
        value = self.term()
        while self.peek() in {"+", "-"}:
            if self.take() == "+":
                value += self.term()
            else:
                value -= self.term()
        return value

    def term(self) -> float:
        value = self.power()
        while self.peek() in {"*", "/"}:
            if self.take() == "*":
                value *= self.power()
            else:
                value /= self.power()
        return value

    def power(self) -> float:
        value = self.unary()
        if self.peek() == "^":
            self.take()
            value = value ** self.power()
        return value

    def unary(self) -> float:
        if self.peek() in {"-", "+"}:
            sign = -1.0 if self.take() == "-" else 1.0
            return sign * self.unary()
        return self.atom()

    def atom(self) -> float:
        tok = self.take()
        if tok == "(":
            value = self.expr()
            self.take(")")
            return value
        if tok[0].isdigit():
            return float(tok[:-1]) / 100.0 if tok.endswith("%") else float(tok)
        if tok.startswith("__ref"):
            return self.ref_value(int(tok[5:]), self.ctx.year)
        if tok[0].isalpha() or tok[0] == "_":
            return self.call(tok)
        raise ExpressionError(f"unsupported token {tok!r} in {self.text!r}")

    def ref_value(self, idx: int, year: int) -> float:
        if self.ctx.ref is None:
            raise ExpressionError(f"reference {self.refs[idx]!r} without resolver")
        path, var = _split_ref(self.refs[idx])
        return self.ctx.ref(path, var, year)

    def args(self) -> list[float]:
        self.take("(")
        out: list[float] = []
        if self.peek() == ")":
            self.take()
            return out
        out.append(self.expr())
        while self.peek() in {",", ";"}:
            self.take()
            out.append(self.expr())
        self.take(")")
        return out

    def call(self, name: str) -> float:
        key = name.lower()
        if self.peek() != "(":
            raise ExpressionError(f"unsupported name {name!r} in {self.text!r}")
        if key == "growthas":
            return self.growth_as()
        args = self.args()
        if key in {"interp", "data"}:
            return _interp(_with_base(args, self.ctx), self.ctx.year)
        if key == "step":
            return _step(_with_base(args, self.ctx), self.ctx.year)
        if key == "growth":
            if len(args) != 1:
                raise ExpressionError("Growth takes one rate")
            return self.previous() * (1.0 + args[0])
        raise ExpressionError(f"unsupported function {name!r}")

    def previous(self) -> float:
        if self.ctx.previous is None:
            raise ExpressionError(f"{self.text!r} needs a previous-year value")
        return self.ctx.previous

    def growth_as(self) -> float:
        self.take("(")
        tok = self.take()
        if not tok.startswith("__ref"):
            raise ExpressionError(f"GrowthAs needs a branch reference: {self.text!r}")
        idx = int(tok[5:])
        elasticity = 1.0
        if self.peek() in {",", ";"}:
            self.take()
            elasticity = self.expr()
        self.take(")")
        now = self.ref_value(idx, self.ctx.year)
        before = self.ref_value(idx, self.ctx.year - 1)
        rate = (now / before - 1.0) if before else 0.0
        return self.previous() * (1.0 + elasticity * rate)


def is_remainder(text: str) -> bool:
    """True for ``Remainder(x)`` (resolved against siblings by the caller)."""
    return bool(re.fullmatch(r"\s*remainder\s*\(.*\)\s*", text, re.IGNORECASE))


def evaluate(text: str, ctx: Evaluation) -> float:
    """Value of ``text`` in ``ctx.year``; raises :class:`ExpressionError`."""
    if is_remainder(text):
        raise ExpressionError("Remainder() is resolved against sibling shares")
    try:
        return _Parser(text, ctx).parse()
    except (ZeroDivisionError, OverflowError) as err:
        raise ExpressionError(f"{text!r}: {err}") from err


def remainder_total(text: str) -> float:
    """The ``x`` of ``Remainder(x)``."""
    match = re.fullmatch(r"\s*remainder\s*\((.*)\)\s*", text, re.IGNORECASE)
    if match is None:
        raise ExpressionError(f"not a Remainder(): {text!r}")
    return _Parser(match.group(1), Evaluation(0, 0)).parse()
