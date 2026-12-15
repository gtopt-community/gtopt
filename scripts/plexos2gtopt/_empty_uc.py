# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Drop user constraints whose LHS has no element terms.

The parser keeps a PLEXOS Constraint whose every LHS term was filtered
out (offline units, shadow lines, a gas max-op with nothing linked, the
no-limit line-security sentinels) as a constant stub such as ``0 <= 0``,
so the name stays visible for audits.  gtopt rejects constant-only
constraints (PAMPL ``reject_trivial_constraints``, default on: "constraint
has no element terms"), so every fresh conversion failed to load.

:func:`drop_empty_user_constraints` removes those rows before they reach
the JSON or the ``.pampl`` files, logs one warning per dropped row (name
+ reason) and reports a row that is INFEASIBLE as a constant (``0 >= 5``)
as an error: the PLEXOS constraint cannot hold as written.  Its limits
are never changed.  ``--no-plexos-drop-empty-uc`` keeps the old emission.
"""

from __future__ import annotations

import ast
import logging
import math
import operator
import re
from collections.abc import Callable, Iterable
from dataclasses import dataclass

from .entities import UserConstraintSpec

logger = logging.getLogger(__name__)

#: Comparison operators of the gtopt constraint grammar, longest first.
_CMP_SPLIT_RE = re.compile(r"(<=|>=|==|=)")

_BIN_OPS: dict[type, Callable[[float, float], float]] = {
    ast.Add: operator.add,
    ast.Sub: operator.sub,
    ast.Mult: operator.mul,
    ast.Div: operator.truediv,
}

_CMP_OPS: dict[str, Callable[[float, float], bool]] = {
    "<=": lambda a, b: a <= b + _tol(a, b),
    ">=": lambda a, b: a >= b - _tol(a, b),
    "=": lambda a, b: abs(a - b) <= _tol(a, b),
    "==": lambda a, b: abs(a - b) <= _tol(a, b),
}


def _tol(a: float, b: float) -> float:
    return 1e-9 * max(1.0, abs(a), abs(b))


@dataclass(frozen=True)
class EmptyUcDrop:
    """One user constraint dropped for having no element terms."""

    name: str
    expression: str
    reason: str
    infeasible: bool


def _eval_node(node: ast.AST) -> float:
    if isinstance(node, ast.Expression):
        return _eval_node(node.body)
    if isinstance(node, ast.Constant) and not isinstance(node.value, bool):
        if isinstance(node.value, (int, float)):
            return float(node.value)
    if isinstance(node, ast.UnaryOp) and isinstance(node.op, (ast.USub, ast.UAdd)):
        val = _eval_node(node.operand)
        return -val if isinstance(node.op, ast.USub) else val
    if isinstance(node, ast.BinOp) and type(node.op) in _BIN_OPS:
        return _BIN_OPS[type(node.op)](_eval_node(node.left), _eval_node(node.right))
    raise ValueError("not a numeric constant")


def constant_value(text: str) -> float | None:
    """Value of a purely numeric operand (``0``, ``-2.5``, ``1000/24``);
    ``None`` when it references anything (an element term, a param)."""
    try:
        value = _eval_node(ast.parse(text.strip(), mode="eval"))
    except (SyntaxError, ValueError, ZeroDivisionError, RecursionError):
        return None
    return value if math.isfinite(value) else None


def constant_operands(expression: str) -> tuple[list[float], list[str]] | None:
    """``(operand values, operators)`` when every side of ``expression`` is
    a numeric constant (no element terms); ``None`` otherwise."""
    parts = _CMP_SPLIT_RE.split(expression)
    if len(parts) < 3:
        return None
    values: list[float] = []
    for text in parts[0::2]:
        value = constant_value(text)
        if value is None:
            return None
        values.append(value)
    return values, parts[1::2]


def constant_feasible(
    values: list[float], ops: list[str], rhs_profile: Iterable[float] = ()
) -> bool:
    """True when the constant relation holds; with a per-block
    ``rhs_profile`` (which overrides the trailing RHS) it must hold for
    every block value."""
    rhs_values = list(rhs_profile) or [values[-1]]
    for rhs in rhs_values:
        vals = [*values[:-1], rhs]
        for i, op in enumerate(ops):
            if not _CMP_OPS[op](vals[i], vals[i + 1]):
                return False
    return True


#: ``(description marker, cause)``: why the parser left a row with no
#: element terms, read from the markers its description carries.
_EMPTY_CAUSES: tuple[tuple[str, str], ...] = (
    ("sentinel", "RHS at the no-limit sentinel (contingency off today)"),
    (
        "excluded from PLEXOS ST schedule",
        "excluded from the PLEXOS ST schedule (inactive scenario / date window)",
    ),
    (
        "subsumed by gtopt's element model",
        "every member filtered out (offline units, shadow lines, always-on "
        "renewables, or fuel without consuming units)",
    ),
)


def empty_cause(uc: UserConstraintSpec) -> str:
    """Why ``uc`` has no element terms, from its description markers."""
    desc = uc.description or ""
    causes = [cause for marker, cause in _EMPTY_CAUSES if marker in desc]
    if causes:
        return "; ".join(causes)
    if uc.active is False:
        return "inactive stub with no element terms"
    return "no element terms (every LHS term was filtered out)"


def drop_empty_user_constraints(
    constraints: Iterable[UserConstraintSpec],
) -> tuple[tuple[UserConstraintSpec, ...], list[EmptyUcDrop]]:
    """Split ``constraints`` into (kept, dropped) by "LHS has element terms".

    A dropped row is logged as a warning (name + reason); a dropped row
    that is infeasible as a constant is logged as an error, since the
    PLEXOS constraint cannot be satisfied as written.
    """
    kept: list[UserConstraintSpec] = []
    dropped: list[EmptyUcDrop] = []
    for uc in constraints:
        parsed = constant_operands(uc.expression)
        if parsed is None:
            kept.append(uc)
            continue
        values, ops = parsed
        feasible = constant_feasible(values, ops, uc.rhs_profile)
        inactive = uc.active is False
        reason = empty_cause(uc)
        drop = EmptyUcDrop(
            name=uc.name,
            expression=uc.expression,
            reason=reason,
            infeasible=not feasible,
        )
        dropped.append(drop)
        if feasible:
            logger.warning(
                "user constraint %s dropped: %s (`%s`)",
                uc.name,
                reason,
                uc.expression,
            )
        else:
            logger.error(
                "PLEXOS constraint %s is INFEASIBLE as written: its LHS has "
                "no element terms and `%s`%s does not hold; dropped (gtopt "
                "rejects constant rows), limits left unchanged%s",
                uc.name,
                uc.expression,
                " with its per-block RHS" if uc.rhs_profile else "",
                " (the row was inactive)" if inactive else "",
            )
    if dropped:
        n_infeasible = sum(d.infeasible for d in dropped)
        logger.warning(
            "dropped %d user constraint(s) with no element terms "
            "(%d infeasible as written); --no-plexos-drop-empty-uc keeps them",
            len(dropped),
            n_infeasible,
        )
    return tuple(kept), dropped


__all__ = [
    "EmptyUcDrop",
    "constant_feasible",
    "constant_operands",
    "constant_value",
    "drop_empty_user_constraints",
    "empty_cause",
]
