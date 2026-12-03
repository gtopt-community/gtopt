# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--reserves off``: convert a case with every reserve element removed.

Diagnostic switch for cases that must at least solve (e.g. as an LP
relaxation) while the reserve formulation is under review.  On the built
planning dict it

* removes the reserve and inertia zones and provisions
  (``reserve_zone_array``, ``reserve_provision_array``,
  ``inertia_zone_array``, ``inertia_provision_array``);
* removes the battery reserve fields (``Battery.reserve_*``, the native
  BESS headroom / SoC-sufficiency rows);
* strips every ``reserve_provision(..)`` / ``inertia_provision(..)`` /
  ``reserve_zone(..)`` / ``inertia_zone(..)`` term from the user
  constraints, which is the same as fixing those provisions at 0: a
  ``generation + provision <= cap`` headroom row keeps its generation
  limit;
* propagates the zero: a decision variable whose defining row becomes
  ``k * dv = 0`` once its reserve terms are gone (e.g. a requirement
  variable ``dv = sum provision``) is a reserve quantity too, pinned at
  0, so its terms are stripped as well and the variable is removed;
  repeated until nothing changes;
* drops the user constraints left with no element term (the reserve
  requirement rows such as ``sum provision >= requirement``), reporting
  each one, with a warning for those infeasible as a constant (a row
  that needs a positive reserve cannot hold once reserves are off).

The default (``--reserves keep``) leaves the planning untouched.
"""

from __future__ import annotations

import logging
import re
from dataclasses import dataclass, field
from typing import Any

from ._empty_uc import constant_feasible, constant_operands, constant_value

logger = logging.getLogger(__name__)

#: ``--reserves`` choices: ``keep`` (default) and ``off``.
RESERVES_CHOICES = ("keep", "off")

#: ``--reserves-degenerate`` choices (first = default): what to do with a
#: row that, once its reserve terms are gone, only pins columns at zero.
DEGENERATE_CHOICES = ("drop", "keep")

#: Element attributes whose LP column is non-negative.
_NONNEG_ATTRS = frozenset(
    {"charge", "discharge", "generation", "energy", "status", "startup", "shutdown"}
)

#: ``[coef *] element("name").attribute`` (one term body).
_ELEMENT_TERM_RE = re.compile(
    r"^(?:([-+]?[0-9.]+(?:[eE][-+]?[0-9]+)?)\s*\*\s*)?"
    r'[a-z_]+\s*\(\s*"[^"]*"\s*\)\s*\.([a-z_]+)$'
)

#: System arrays removed by ``--reserves off``.
RESERVE_ARRAYS = (
    "reserve_zone_array",
    "reserve_provision_array",
    "inertia_zone_array",
    "inertia_provision_array",
)

#: Element references of a user-constraint term that carry reserve.
_RESERVE_REF_RE = re.compile(
    r"\b(?:reserve_provision|inertia_provision|reserve_zone|inertia_zone)\s*\("
)

#: Decision-variable references of a term (the name is group 1).
_DV_REF_RE = re.compile(r'\bdecision_variable\s*\(\s*"([^"]*)"\s*\)')

#: Quoted element names, blanked before looking for references.
_QUOTED_RE = re.compile(r'"[^"]*"')

#: Comparison operators of the gtopt constraint grammar, longest first.
_CMP_RE = re.compile(r"<=|>=|==|=")


@dataclass
class ReserveDropReport:
    """What ``--reserves off`` removed."""

    elements: dict[str, int] = field(default_factory=dict)
    battery_fields: int = 0
    stripped_terms: int = 0
    rewritten_constraints: list[str] = field(default_factory=list)
    dropped_constraints: list[str] = field(default_factory=list)
    infeasible_dropped: list[str] = field(default_factory=list)
    zeroed_decision_variables: list[str] = field(default_factory=list)
    degenerate_dropped: list[str] = field(default_factory=list)

    def as_dict(self) -> dict[str, Any]:
        """JSON-ready form for the provenance sidecar."""
        return {
            "mode": "off",
            "elements": dict(self.elements),
            "battery_fields": self.battery_fields,
            "stripped_terms": self.stripped_terms,
            "rewritten_constraints": len(self.rewritten_constraints),
            "dropped_constraints": list(self.dropped_constraints),
            "infeasible_dropped": list(self.infeasible_dropped),
            "zeroed_decision_variables": list(self.zeroed_decision_variables),
            "degenerate_dropped": list(self.degenerate_dropped),
        }


def _has_reserve_ref(text: str, zero_dvs: frozenset[str] = frozenset()) -> bool:
    """True when ``text`` references a reserve element (outside quotes) or
    one of the decision variables in ``zero_dvs``."""
    if _RESERVE_REF_RE.search(_QUOTED_RE.sub('""', text)):
        return True
    return bool(zero_dvs) and any(
        m.group(1) in zero_dvs for m in _DV_REF_RE.finditer(text)
    )


def _split_outside_quotes(text: str, pattern: re.Pattern[str]) -> list[str]:
    """``pattern.split`` that ignores matches inside double quotes; the
    separators are kept (odd positions), as ``re.split`` with a group."""
    out: list[str] = []
    start = 0
    pos = 0
    in_quote = False
    while pos < len(text):
        ch = text[pos]
        if ch == '"':
            in_quote = not in_quote
            pos += 1
            continue
        if not in_quote:
            m = pattern.match(text, pos)
            if m:
                out.extend((text[start:pos], m.group(0)))
                pos = start = m.end()
                continue
        pos += 1
    out.append(text[start:])
    return out


def _terms(side: str) -> list[tuple[str, str]]:
    """Split one side of a constraint into signed terms ``(sign, body)``.

    A ``+`` / ``-`` is a term separator only at the top level, outside
    quotes, and either at the start of the side or after whitespace, so
    exponents (``1e-05``), products (``2 * -x``) and element names
    (``"A->B"``, ``"SD 220 (-)"``) never split a term.
    """
    terms: list[tuple[str, str]] = []
    sign = "+"
    buf: list[str] = []
    depth = 0
    in_quote = False
    text = side.strip()
    for i, ch in enumerate(text):
        if ch == '"':
            in_quote = not in_quote
        elif not in_quote:
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
            elif ch in "+-" and depth == 0 and (i == 0 or text[i - 1].isspace()):
                body = "".join(buf).strip()
                if body:
                    terms.append((sign, body))
                    sign = ch
                else:  # unary sign of the next term
                    sign = "+" if sign == ch else "-"
                buf = []
                continue
        buf.append(ch)
    if "".join(buf).strip():
        terms.append((sign, "".join(buf).strip()))
    return terms


def _join(terms: list[tuple[str, str]]) -> str:
    if not terms:
        return "0"
    first_sign, first = terms[0]
    out = f"-{first}" if first_sign == "-" else first
    for sign, body in terms[1:]:
        out += f" {sign} {body}"
    return out


def strip_reserve_terms(
    expression: str, zero_dvs: frozenset[str] = frozenset()
) -> tuple[str, int]:
    """``expression`` without its reserve terms (and the terms of the
    decision variables in ``zero_dvs``) and the number removed."""
    parts = _split_outside_quotes(expression, _CMP_RE)
    removed = 0
    for k in range(0, len(parts), 2):
        if not _has_reserve_ref(parts[k], zero_dvs):
            continue
        terms = _terms(parts[k])
        kept = [t for t in terms if not _has_reserve_ref(t[1], zero_dvs)]
        removed += len(terms) - len(kept)
        lead = " " if k > 0 else ""
        tail = " " if k < len(parts) - 1 else ""
        parts[k] = f"{lead}{_join(kept)}{tail}"
    return "".join(parts), removed


def _pinned_dv(expression: str, rhs_profile: Any) -> str | None:
    """Name of ``dv`` when ``expression`` reads ``k * dv = 0`` (a lone
    decision variable pinned at zero), else ``None``."""
    parts = _split_outside_quotes(expression, _CMP_RE)
    if len(parts) != 3 or parts[1] not in ("=", "=="):
        return None
    if constant_value(parts[2]) != 0.0:
        return None
    if rhs_profile and any(float(v) != 0.0 for v in _flatten(rhs_profile)):
        return None
    terms = _terms(parts[0])
    if len(terms) != 1:
        return None
    m = _DV_REF_RE.search(terms[0][1])
    return m.group(1) if m else None


def zero_sign_kind(expression: str, rhs_profile: Any = None) -> str | None:
    """How ``expression`` constrains its columns when it reads
    ``sum of same-sign non-negative columns <op> 0``.

    ``"pins"``: every column is forced to 0 (``= 0``, or ``<= 0`` with
    positive coefficients, or ``>= 0`` with negative ones);
    ``"trivial"``: the row always holds (``<= 0`` with negative
    coefficients, ``>= 0`` with positive ones); ``None``: anything else
    (a non-zero right-hand side, a signed or unknown column, mixed signs).
    """
    parts = _split_outside_quotes(expression, _CMP_RE)
    if len(parts) != 3 or constant_value(parts[2]) != 0.0:
        return None
    if rhs_profile and any(
        v is not None and float(v) != 0.0 for v in _flatten(rhs_profile)
    ):
        return None
    signs: set[int] = set()
    for sign, body in _terms(parts[0]):
        m = _ELEMENT_TERM_RE.match(body.strip())
        if m is None or m.group(2) not in _NONNEG_ATTRS:
            return None
        coef = float(m.group(1)) if m.group(1) else 1.0
        if coef == 0.0:
            continue
        signs.add((1 if coef > 0 else -1) * (1 if sign == "+" else -1))
    if len(signs) != 1:
        return None
    s = signs.pop()
    op = parts[1]
    if op in ("=", "==") or (op == "<=" and s > 0) or (op == ">=" and s < 0):
        return "pins"
    return "trivial"


def _flatten(value: Any) -> list[Any]:
    if isinstance(value, list):
        return [x for v in value for x in _flatten(v)]
    return [value]


def _zero_decision_variables(ucs: list[dict[str, Any]]) -> frozenset[str]:
    """Decision variables pinned at 0 once reserve terms are gone (fixpoint)."""
    zero: frozenset[str] = frozenset()
    while True:
        found = set(zero)
        for uc in ucs:
            expr = str(uc.get("expression", ""))
            if not _has_reserve_ref(expr, zero):
                continue
            new_expr, _ = strip_reserve_terms(expr, zero)
            name = _pinned_dv(new_expr, uc.get("rhs"))
            if name is not None:
                found.add(name)
        if found == zero:
            return zero
        zero = frozenset(found)


def drop_reserves(
    planning: dict[str, Any], degenerate: str = DEGENERATE_CHOICES[0]
) -> ReserveDropReport:
    """Remove every reserve element from ``planning`` in place.

    ``degenerate`` (``--reserves-degenerate``): ``drop`` (default) removes,
    with a warning, a row whose reserve-free remainder only pins
    non-negative columns at 0 (e.g. ``-discharge - charge + 0.3 *
    provision = 0`` becomes ``discharge + charge = 0``, which would idle
    the battery); ``keep`` keeps it (the old behaviour).
    """
    if degenerate not in DEGENERATE_CHOICES:
        raise ValueError(
            f"invalid --reserves-degenerate {degenerate!r}; expected one of "
            f"{', '.join(DEGENERATE_CHOICES)}"
        )
    report = ReserveDropReport()
    sys_d = planning.get("system", {})
    for key in RESERVE_ARRAYS:
        arr = sys_d.pop(key, None)
        if arr:
            report.elements[key] = len(arr)
    for bat in sys_d.get("battery_array", []) or []:
        for key in [k for k in bat if k.startswith("reserve_")]:
            del bat[key]
            report.battery_fields += 1
    ucs = list(sys_d.get("user_constraint_array", []) or [])
    zero_dvs = _zero_decision_variables(ucs)
    kept: list[dict[str, Any]] = []
    for uc in ucs:
        expr = str(uc.get("expression", ""))
        if not _has_reserve_ref(expr, zero_dvs):
            kept.append(uc)
            continue
        new_expr, removed = strip_reserve_terms(expr, zero_dvs)
        report.stripped_terms += removed
        name = str(uc.get("name", uc.get("uid", "?")))
        parsed = constant_operands(new_expr)
        if parsed is not None:
            report.dropped_constraints.append(name)
            rhs = [float(v) for v in _flatten(uc.get("rhs") or [])]
            shown = expr if len(expr) < 200 else expr[:200] + "..."
            if constant_feasible(*parsed, rhs):
                logger.info(
                    "--reserves off: user constraint %s dropped (only "
                    "reserve terms: `%s`)",
                    name,
                    shown,
                )
            else:
                report.infeasible_dropped.append(name)
                logger.warning(
                    "--reserves off: user constraint %s dropped; it cannot "
                    "hold with every reserve at 0 (`%s` -> `%s`)",
                    name,
                    shown,
                    new_expr,
                )
            continue
        if _pinned_dv(new_expr, uc.get("rhs")) in zero_dvs:
            report.dropped_constraints.append(name)
            continue
        if degenerate == "drop" and zero_sign_kind(new_expr, uc.get("rhs")) == "pins":
            report.dropped_constraints.append(name)
            report.degenerate_dropped.append(name)
            logger.warning(
                "--reserves off: user constraint %s dropped; without its "
                "reserve terms it would pin its columns at 0 (`%s`; "
                "--reserves-degenerate keep keeps it)",
                name,
                new_expr,
            )
            continue
        report.rewritten_constraints.append(name)
        kept.append({**uc, "expression": new_expr})
    if "user_constraint_array" in sys_d:
        sys_d["user_constraint_array"] = kept
    if zero_dvs and sys_d.get("decision_variable_array"):
        dvs = sys_d["decision_variable_array"]
        sys_d["decision_variable_array"] = [
            d for d in dvs if d.get("name") not in zero_dvs
        ]
        report.zeroed_decision_variables = sorted(
            d["name"] for d in dvs if d.get("name") in zero_dvs
        )
    logger.warning(
        "--reserves off: removed %s, %d battery reserve field(s), %d "
        "reserve decision variable(s) pinned at 0; stripped %d reserve "
        "term(s) from %d user constraint(s) (provisions fixed at 0) and "
        "dropped %d reserve-only constraint(s) (%d infeasible with "
        "reserves at 0, %d that would pin their columns at 0)",
        ", ".join(f"{n} {k}" for k, n in report.elements.items()) or "no elements",
        report.battery_fields,
        len(report.zeroed_decision_variables),
        report.stripped_terms,
        len(report.rewritten_constraints),
        len(report.dropped_constraints),
        len(report.infeasible_dropped),
        len(report.degenerate_dropped),
    )
    return report


def has_reserve_ref(text: str, zero_dvs: frozenset[str] = frozenset()) -> bool:
    """Public alias of the reserve-reference test (quotes ignored)."""
    return _has_reserve_ref(text, zero_dvs)


def dv_refs(text: str) -> set[str]:
    """Names of the decision variables ``text`` references."""
    return {m.group(1) for m in _DV_REF_RE.finditer(text)}


__all__ = [
    "DEGENERATE_CHOICES",
    "RESERVES_CHOICES",
    "RESERVE_ARRAYS",
    "ReserveDropReport",
    "drop_reserves",
    "dv_refs",
    "has_reserve_ref",
    "strip_reserve_terms",
    "zero_sign_kind",
]
