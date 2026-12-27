# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS user constraints on line flows only -> native gtopt ``Flowgate``.

A hard row ``Σ c_l · line(l).flow <= R`` (or ``>= R``) with two or more
lines is a joint limit on a group of lines.  gtopt has an element for it
(``flowgate_array``), with one limit in each direction, so:

* rows on the same lines with the same coefficients, or with all signs
  changed (``X`` / ``X_neg``, ``X_pos`` / ``X_neg``, ``X_I`` ``<=`` /
  ``X_II`` ``>=``), become ONE flowgate with ``min_flow`` and ``max_flow``;
* a per-hour RHS becomes a schedule;
* once the final ratings are known, limits that never bind are dropped and
  open hours (10000 MW or more) come down to what the lines can carry
  (:func:`simplify_flowgates`).

Rows that stay user constraints: soft rows, equalities, rows of one line,
rows with any other term (commitment, reserve, generation) and the N-1 rows
that ``--plexos-sd-limits`` may replace by the native contingencies.

``--line-group-limits uc`` turns the pass off.
"""

from __future__ import annotations

import dataclasses
import logging
import re
from collections.abc import Sequence
from typing import Any

from ._contingency import (
    SECURITY_FAMILY,
    is_scheduled_row,
    resolve_sd_limits,
)
from ._uc_native import LinearRow, parse_linear
from ._uc_simplify import SystemBounds
from .entities import FlowgateSpec, PlexosCase, UserConstraintSpec
from .uc_families import uc_family

logger = logging.getLogger(__name__)

#: ``--line-group-limits`` choices; the first is the default.
LINE_GROUP_LIMIT_MODES = ("flowgate", "uc")

#: A limit [MW] of this size or more is an open hour ("no limit").
OPEN_HOUR = 1.0e4

#: Name endings that only tell the direction of one row of a pair.
_DIRECTION_RE = re.compile(r"_(?:pos|neg|max|min|I|II)$")

Values = tuple[float, ...]
Terms = tuple[tuple[str, float], ...]


@dataclasses.dataclass(frozen=True)
class LineGroupRow:
    """One row in the canonical direction: ``lower <= Σ c·flow <= upper``.

    Exactly one of ``lower`` / ``upper`` [MW] is set; a 1-tuple is a
    constant, else one value per hour.
    """

    name: str
    terms: Terms  # sorted by line name
    lower: Values | None
    upper: Values | None


def _is_hard(uc: UserConstraintSpec) -> bool:
    """A hard, active row per block with no special mode."""
    return (
        uc.active is not False
        and uc.penalty == 0.0
        and not uc.penalty_mode
        and not uc.daily_sum
        and not uc.scope
        and not uc.constraint_type
        and uc.directive is None
    )


def _may_become_contingency(uc: UserConstraintSpec, row: LineGroupRow) -> bool:
    """The native N-1 can replace this security row: always on, one
    monitored line (coefficient 1) and one outaged line (its LODF).  Only
    the final ratings tell, so the row waits as a user constraint."""
    unit = sum(abs(abs(coef) - 1.0) <= 1e-9 for _, coef in row.terms)
    if (len(row.terms), unit) != (2, 1):
        return False
    return not is_scheduled_row({"rhs": list(uc.rhs_profile)})


def classify_line_group(uc: UserConstraintSpec) -> LineGroupRow | None:
    """``uc`` as a limit on the flows of several lines, or ``None``."""
    if not _is_hard(uc):
        return None
    row = parse_linear(uc.expression)
    if row is None or row.op == "=" or len(row.terms) < 2:
        return None
    if any((kind, attr) != ("line", "flow") for kind, _, attr in row.terms):
        return None
    if any(coef == 0.0 for coef in row.terms.values()):
        return None
    return _canonical(uc, row)


def _canonical(uc: UserConstraintSpec, row: LinearRow) -> LineGroupRow:
    """The row with the sign that makes the coefficient sum positive."""
    terms = sorted((name, coef) for (_, name, _), coef in row.terms.items())
    total = sum(coef for _, coef in terms)
    flip = total < 0.0 or (total == 0.0 and terms[0][1] < 0.0)
    sign = -1.0 if flip else 1.0
    rhs = tuple(float(v) for v in uc.rhs_profile) or (row.rhs,)
    # ``+ 0.0`` turns -0.0 into 0.0.
    values = tuple(sign * v + 0.0 for v in rhs)
    if len(set(values)) == 1:
        values = values[:1]
    is_upper = (row.op == "<=") != flip
    return LineGroupRow(
        name=uc.name,
        terms=tuple((name, sign * coef) for name, coef in terms),
        lower=None if is_upper else values,
        upper=values if is_upper else None,
    )


def _tightest(old: Values | None, new: Values | None, pick: Any) -> Values | None:
    """The tightest of two limits, hour by hour (``pick`` = min or max)."""
    if old is None or new is None:
        return new if old is None else old
    n = max(len(old), len(new))
    a = old * n if len(old) == 1 else old
    b = new * n if len(new) == 1 else new
    merged = tuple(pick(x, y) for x, y in zip(a, b, strict=True))
    return merged[:1] if len(set(merged)) == 1 else merged


def _same_length(rows: Sequence[LineGroupRow]) -> bool:
    """All per-hour limits of ``rows`` have one length."""
    sizes = {len(v) for r in rows for v in (r.lower, r.upper) if v is not None}
    return len(sizes - {1}) <= 1


def _group_name(rows: Sequence[LineGroupRow], used: set[str]) -> str:
    """The common name of a pair, else the name of the first row."""
    name = rows[0].name
    stems = {_DIRECTION_RE.sub("", r.name) for r in rows}
    if len(rows) > 1 and len(stems) == 1:
        name = stems.pop()
    base, k = name, 2
    while name in used:
        name = f"{base}_{k}"
        k += 1
    used.add(name)
    return name


def promote_flowgates(
    case: PlexosCase,
    *,
    mode: str = LINE_GROUP_LIMIT_MODES[0],
    uc_mode: str = "hard",
    default_penalty: float | None = None,
    only: frozenset[str] | None = None,
    off: frozenset[str] = frozenset(),
    contingency_mode: str | None = None,
    sd_limits: str | None = None,
) -> tuple[PlexosCase, list[dict[str, Any]]]:
    """Replace the line-group rows of ``case`` by flowgates.

    The options that change or drop user constraints keep their meaning:
    nothing is replaced when every row is made soft or dropped (``uc_mode``,
    ``default_penalty``), nor the rows of a family that ``only`` / ``off`` /
    ``sd_limits`` drop.  Returns the case and one report entry per flowgate.
    """
    if mode not in LINE_GROUP_LIMIT_MODES:
        raise ValueError(
            f"--line-group-limits must be one of {', '.join(LINE_GROUP_LIMIT_MODES)} "
            f"(got {mode!r})"
        )
    if mode == "uc" or uc_mode != "hard" or (default_penalty or 0.0) > 0.0:
        return case, []
    resolved = resolve_sd_limits(contingency_mode or "report", sd_limits)
    lines = {line.name for line in case.lines}

    def eligible(uc: UserConstraintSpec, row: LineGroupRow) -> bool:
        family = uc_family(uc.name, uc.family or None)
        if family not in ("operational", SECURITY_FAMILY):
            return False
        if family in off or (only is not None and family not in only):
            return False
        if family != SECURITY_FAMILY or resolved == "keep":
            return True
        return resolved == "keep-cuts" and not _may_become_contingency(uc, row)

    groups: dict[Terms, list[LineGroupRow]] = {}
    for uc in case.user_constraints:
        row = classify_line_group(uc)
        if row is None or not eligible(uc, row):
            continue
        if any(name not in lines for name, _ in row.terms):
            continue
        rows = groups.setdefault(row.terms, [])
        if _same_length([*rows, row]):
            rows.append(row)
    if not groups:
        return case, []

    used: set[str] = {f.name for f in case.flowgates}
    specs: list[FlowgateSpec] = []
    report: list[dict[str, Any]] = []
    for terms, rows in groups.items():
        lower: Values | None = None
        upper: Values | None = None
        for row in rows:
            lower = _tightest(lower, row.lower, max)
            upper = _tightest(upper, row.upper, min)
        sources = tuple(row.name for row in rows)
        spec = FlowgateSpec(
            name=_group_name(rows, used),
            line_names=tuple(name for name, _ in terms),
            coefficients=tuple(coef for _, coef in terms),
            min_flow=lower or (),
            max_flow=upper or (),
            description="PLEXOS " + ", ".join(sources),
        )
        specs.append(spec)
        report.append(
            {
                "name": spec.name,
                "user_constraints": list(sources),
                "lines": list(spec.line_names),
                "coefficients": list(spec.coefficients),
                "min_flow_mw": _peak_limit(lower, max),
                "max_flow_mw": _peak_limit(upper, min),
            }
        )
        logger.info(
            "user constraint(s) %s -> Flowgate(%s)", ", ".join(sources), spec.name
        )
    replaced = {row.name for rows in groups.values() for row in rows}
    logger.info(
        "line-group limits: %d user constraint(s) -> %d flowgate(s)",
        len(replaced),
        len(specs),
    )
    return (
        dataclasses.replace(
            case,
            flowgates=(*case.flowgates, *specs),
            user_constraints=tuple(
                uc for uc in case.user_constraints if uc.name not in replaced
            ),
        ),
        report,
    )


def _peak_limit(values: Values | None, pick: Any) -> float | None:
    """The tightest hour of a limit [MW] (``None``: no limit)."""
    return None if values is None else float(pick(values))


def _flatten(value: Any) -> list[float]:
    """A scalar or nested-list schedule as a flat list."""
    if isinstance(value, list):
        return [x for v in value for x in _flatten(v)]
    return [float(value)]


def simplify_flowgates(system: dict[str, Any]) -> dict[str, list[Any]]:
    """Drop the limits that the final line ratings already keep.

    The same rules as for the user constraints (:mod:`._uc_simplify`): a
    limit that the lines cannot reach in any hour goes, a flowgate without
    limits goes too, and the open hours (10000 MW or more) of the other
    limits come down to 10 % (at least 1 MW) more than the largest flow.
    The optimum does not change.  Returns the names for the provenance file.
    """
    flowgates = system.get("flowgate_array") or []
    report: dict[str, list[Any]] = {"never_binding": [], "open_hours": []}
    if not flowgates:
        return report
    known = SystemBounds(system)
    kept = []
    for entry in flowgates:
        for key, sign in (("max_flow", 1.0), ("min_flow", -1.0)):
            if key in entry:
                _simplify_limit(entry, key, sign, known, report)
        if "max_flow" in entry or "min_flow" in entry:
            kept.append(entry)
    if kept:
        system["flowgate_array"] = kept
    else:
        del system["flowgate_array"]
    return report


def _simplify_limit(
    entry: dict[str, Any],
    key: str,
    sign: float,
    known: SystemBounds,
    report: dict[str, list[Any]],
) -> None:
    """One limit of :func:`simplify_flowgates` (``sign`` -1: a lower one)."""
    values = [sign * v for v in _flatten(entry[key])]
    coefs = entry.get("coefficients") or [1.0] * len(entry["lines"])
    peak = known.peak(
        {
            ("line", name, "flow"): sign * coef
            for name, coef in zip(entry["lines"], coefs, strict=True)
        }
    )
    never = all(v >= OPEN_HOUR for v in values)
    if peak is not None and len({1, len(peak), len(values)}) <= 2:
        n = max(len(peak), len(values))
        roof = list(peak) * n if len(peak) == 1 else list(peak)
        limit = values * n if len(values) == 1 else values
        never = never or all(p <= v for p, v in zip(roof, limit, strict=True))
        if not never and max(limit) >= OPEN_HOUR:
            entry[key] = [
                [
                    sign * (min(v, p + max(1.0, 0.1 * abs(p))) if v >= OPEN_HOUR else v)
                    for v, p in zip(limit, roof, strict=True)
                ]
            ]
            report["open_hours"].append({"name": entry["name"], "limit": key})
    if never:
        del entry[key]
        report["never_binding"].append({"name": entry["name"], "limit": key})


__all__ = [
    "LINE_GROUP_LIMIT_MODES",
    "LineGroupRow",
    "classify_line_group",
    "promote_flowgates",
    "simplify_flowgates",
]
