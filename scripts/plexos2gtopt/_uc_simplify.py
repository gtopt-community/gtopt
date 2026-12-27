# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Smaller, equivalent user constraints on the assembled gtopt system.

PLEXOS has no expressions between constraints, so operators write helper
``Decision Variable`` objects and guard rows.  Three exact passes, run once
the final bounds are known (line ratings with their overload band, battery
power, decision-variable bounds); none of them changes the feasible set of
the physical variables:

* :func:`eliminate_auxiliary_variables`: a continuous decision variable
  without cost that only hard per-block rows use is projected out
  (substitution through its defining equality, else Fourier-Motzkin).
  ``C >= p_u + L``, ``L + C <= 400``, ``L = p_a + p_b`` becomes
  ``p_u + 2 p_a + 2 p_b <= 400``.
* :func:`drop_redundant_rows`: a row the bounds of its variables satisfy in
  every block goes (``<= 3000`` on lines that add up to 694 MW).
* :func:`tighten_open_hours`: the "no limit" hours of a per-hour RHS
  (10000 / 100000) come down to just above what the row can reach.
"""

from __future__ import annotations

import dataclasses
import json
import logging
import re
from collections.abc import Mapping, Sequence
from typing import Any

from ._uc_native import NativeReport, parse_linear

logger = logging.getLogger(__name__)

#: ``--auxiliary-ucs`` choices; the first is the default.
AUXILIARY_UC_MODES = ("eliminate", "keep")

Profile = tuple[float, ...]  #: one value per block (1-tuple: every block)
Ref = tuple[str, str, str]  #: ``(kind, name, attribute)``
Terms = dict[Ref, float]

#: Relative tolerance of the bound comparisons.
_TOL = 1e-9
#: RHS size [MW] from which an hour counts as "no limit".
_OPEN_HOUR = 1.0e4
#: Fields that let an element grow past its written rating.
_EXPANSION_FIELDS = ("expmod", "expcap", "capmax")
#: UserConstraint fields of a plain per-block row (any other: hands off).
_ROW_FIELDS = frozenset(
    ("uid", "name", "expression", "rhs", "description", "active", "type")
)
_SOFT_FIELDS = frozenset(("penalty", "penalty_mode", "slack_name", "directive"))
#: DecisionVariable fields of a free auxiliary variable.
_AUX_FIELDS = frozenset(
    ("uid", "name", "lower_bound", "upper_bound", "description", "type")
)
_DV_REF_RE = re.compile(r"decision_variable\(\s*[\"']([^\"']+)[\"']\s*\)")


def _profile(value: Any) -> Profile | None:
    """A scalar or one-stage ``[[...]]`` schedule; ``None``: anything else."""
    while isinstance(value, list) and len(value) == 1 and isinstance(value[0], list):
        value = value[0]
    values = value if isinstance(value, list) else [value]
    if not values or any(
        isinstance(v, bool) or not isinstance(v, (int, float)) for v in values
    ):
        return None
    return tuple(float(v) for v in values)


def _combine(a: Profile, ka: float, b: Profile, kb: float) -> Profile | None:
    """``ka a + kb b`` per block; ``None`` when the lengths clash."""
    n = max(len(a), len(b))
    if len(a) not in (1, n) or len(b) not in (1, n):
        return None
    left = a * n if len(a) == 1 else a
    right = b * n if len(b) == 1 else b
    return tuple(ka * x + kb * y for x, y in zip(left, right, strict=True))


@dataclasses.dataclass(frozen=True)
class Row:
    """``Σ terms <= rhs`` (``==`` when ``equality``); ``source``: its entry."""

    terms: Terms
    rhs: Profile
    equality: bool = False
    source: Mapping[str, Any] | None = None


def read_row(uc: Mapping[str, Any], *, soft: bool = False) -> Row | None:
    """``uc`` as a :class:`Row`, or ``None`` when it is not a plain one.

    ``soft``: accept a penalised row too (its penalty is ignored).
    """
    allowed = _ROW_FIELDS | _SOFT_FIELDS if soft else _ROW_FIELDS
    if uc.get("active") is False or not allowed.issuperset(uc):
        return None
    row = parse_linear(str(uc.get("expression", "")))
    if row is None:
        return None
    rhs = _profile(uc["rhs"]) if "rhs" in uc else (row.rhs,)
    if rhs is None:
        return None
    sign = -1.0 if row.op == ">=" else 1.0
    return Row(
        terms={k: sign * c for k, c in row.terms.items() if c != 0.0},
        rhs=tuple(sign * v for v in rhs),
        equality=row.op == "=",
        source=uc,
    )


class SystemBounds:
    """Bounds of the variables a user constraint can name."""

    def __init__(self, system: Mapping[str, Any]) -> None:
        self._by_name = {
            kind: {str(e.get("name")): e for e in system.get(f"{kind}_array") or []}
            for kind in (
                "battery",
                "decision_variable",
                "generator",
                "line",
            )
        }

    def bounds(self, ref: Ref) -> tuple[Profile | None, Profile | None]:
        """``(lower, upper)`` of a variable; ``None``: not known."""
        kind, name, attr = ref
        if (kind, attr) == ("commitment", "status"):
            return (0.0,), (1.0,)
        if kind == "reserve_provision" and attr in ("up", "dn", "down"):
            return (0.0,), None
        elem = self._by_name.get(kind, {}).get(name)
        if elem is None or any(elem.get(f) for f in _EXPANSION_FIELDS):
            return None, None
        if kind == "decision_variable" and attr == "value":
            return _profile(elem.get("lower_bound")), _profile(elem.get("upper_bound"))
        if kind == "battery" and attr in ("charge", "discharge"):
            return (0.0,), _profile(elem.get(f"pmax_{attr}"))
        if (kind, attr) == ("line", "flow"):
            reverse = _profile(elem.get("tmax_ba"))
            lower = None if reverse is None else tuple(-v for v in reverse)
            return lower, _profile(elem.get("tmax_ab"))
        if kind == "generator" and attr in ("generation", "generation_prev"):
            floor = _profile(elem.get("pmin", 0.0))
            lower = None if floor is None else tuple(min(v, 0.0) for v in floor)
            upper = _profile(elem.get("pmax"))
            if attr == "generation_prev":  # one block back: its peak
                start = _profile(elem.get("initial_generation", 0.0))
                lower = None if lower is None else (min(lower),)
                if upper is None or start is None:
                    upper = None
                else:
                    upper = (max(*upper, *start),)
            return lower, upper
        return None, None

    def peak(self, terms: Terms) -> Profile | None:
        """Largest value of ``Σ terms`` per block; ``None``: no limit known."""
        total: Profile | None = (0.0,)
        for ref, coef in terms.items():
            lower, upper = self.bounds(ref)
            side = upper if coef > 0.0 else lower
            if side is None or total is None:
                return None
            total = _combine(total, 1.0, side, coef)
        return total


def _margin(row: Row, known: SystemBounds) -> float | None:
    """Smallest ``rhs − peak`` over the blocks; ``None``: not known."""
    peak = known.peak(row.terms)
    slack = None if peak is None else _combine(row.rhs, 1.0, peak, -1.0)
    return None if slack is None else min(slack)


def _never_binds(row: Row, known: SystemBounds) -> bool:
    if row.equality:
        return False
    margin = _margin(row, known)
    return margin is not None and margin >= -_TOL * max(1.0, *map(abs, row.rhs))


# ── redundant rows ────────────────────────────────────────────────────────


def drop_redundant_rows(
    known: SystemBounds, constraints: Sequence[Any], report: NativeReport
) -> list[Any]:
    """The constraints without the rows their variable bounds satisfy."""
    kept: list[Any] = []
    for uc in constraints:
        row = read_row(uc, soft=True)
        if row is None or not _never_binds(row, known):
            kept.append(uc)
            continue
        margin = _margin(row, known) or 0.0
        report.never_binding.append(
            {
                "name": str(uc.get("name")),
                "reason": "the bounds of its variables satisfy it in every "
                f"block (smallest margin {margin:g})",
            }
        )
    return kept


# ── auxiliary decision variables ──────────────────────────────────────────


def _pair(upper: Row, lower: Row, ref: Ref) -> Row | None:
    """The row left when ``ref`` between ``lower`` and ``upper`` goes.

    ``upper`` holds it with a positive coefficient, ``lower`` with a
    negative one; the result is scaled to ``lower``'s units.
    """
    k = -lower.terms[ref] / upper.terms[ref]
    terms = {r: c for r, c in lower.terms.items() if r != ref}
    for r, c in upper.terms.items():
        if r != ref:
            terms[r] = terms.get(r, 0.0) + k * c
    rhs = _combine(lower.rhs, 1.0, upper.rhs, k)
    if rhs is None:
        return None
    size = max((abs(c) for c in terms.values()), default=0.0)
    terms = {r: c for r, c in terms.items() if abs(c) > 1e-12 * size}
    return Row(terms=terms, rhs=rhs, source=lower.source or upper.source)


def _bound_rows(known: SystemBounds, ref: Ref) -> list[Row]:
    """The bounds of ``ref`` as rows without a source."""
    lower, upper = known.bounds(ref)
    rows = []
    if upper is not None:
        rows.append(Row({ref: 1.0}, upper))
    if lower is not None:
        rows.append(Row({ref: -1.0}, tuple(-v for v in lower)))
    return rows


def project_out(rows: Sequence[Row], ref: Ref, known: SystemBounds) -> list[Row] | None:
    """The rows on the other variables equivalent to ``rows`` with ``ref``."""
    every = [*rows, *_bound_rows(known, ref)]
    define = next((r for r in rows if r.equality), None)
    out: list[Row | None] = []
    if define is not None:
        plus = dataclasses.replace(define, equality=False)
        minus = Row(
            {r: -c for r, c in define.terms.items()},
            tuple(-v for v in define.rhs),
            source=define.source,
        )
        if plus.terms[ref] < 0.0:
            plus, minus = minus, plus
        for row in every:
            if row is define:
                continue
            new = _pair(plus, row, ref) if row.terms[ref] < 0.0 else None
            if new is None and row.terms[ref] > 0.0:
                # Scaled to ``row``'s units, like the other direction.
                k = row.terms[ref] / -minus.terms[ref]
                scaled = Row(
                    {r: k * c for r, c in minus.terms.items()},
                    tuple(k * v for v in minus.rhs),
                )
                new = _pair(row, scaled, ref)
            if new is None:
                return None
            out.append(
                dataclasses.replace(
                    new, equality=row.equality, source=row.source or define.source
                )
            )
    else:
        uppers = [r for r in every if r.terms[ref] > 0.0]
        lowers = [r for r in every if r.terms[ref] < 0.0]
        out = [
            _pair(u, low, ref)
            for low in lowers
            for u in uppers
            if u.source is not None or low.source is not None
        ]
    if any(r is None for r in out):
        return None
    left = [r for r in out if r is not None and not _never_binds(r, known)]
    return _undominated(left, known)


def _undominated(rows: list[Row], known: SystemBounds) -> list[Row]:
    """``rows`` without those another one of them already implies."""
    kept = list(rows)
    for row in rows:
        for other in kept:
            if other is row or row.equality:
                continue
            terms = dict(row.terms)
            for r, c in other.terms.items():
                terms[r] = terms.get(r, 0.0) - c
            terms = {r: c for r, c in terms.items() if abs(c) > 1e-12}
            rhs = _combine(row.rhs, 1.0, other.rhs, -1.0)
            if rhs is not None and _never_binds(Row(terms, rhs), known):
                kept = [r for r in kept if r is not row]
                break
    return kept


def format_terms(terms: Terms) -> str:
    """``Σ terms`` in the user constraint grammar."""
    parts = []
    for (kind, name, attr), coef in terms.items():
        sign = "-" if coef < 0.0 else "+"
        parts.append(f'{sign} {abs(coef):.15g} * {kind}("{name}").{attr}')
    text = " ".join(parts)
    return text[2:] if text.startswith("+ ") else "-" + text[2:]


def _entry(row: Row, name: str, uid: int, aux: str) -> dict[str, Any]:
    """The user constraint of a projected row."""
    source = dict(row.source or {})
    terms, rhs, op = row.terms, row.rhs, "=" if row.equality else "<="
    if not row.equality and all(c < 0.0 for c in terms.values()):
        terms = {r: -c for r, c in terms.items()}
        rhs, op = tuple(-v for v in rhs), ">="
    out: dict[str, Any] = {
        "uid": uid,
        "name": name,
        "expression": f"{format_terms(terms)} {op} {rhs[0] + 0.0:.15g}",
    }
    note = f"auxiliary variable {aux} eliminated"
    text = str(source.get("description") or "")
    out["description"] = f"{text}; {note}" if text else note
    if "active" in source:
        out["active"] = source["active"]
    if len(rhs) > 1:
        out["rhs"] = [list(rhs)]
    return out


def eliminate_auxiliary_variables(
    system: Mapping[str, Any],
    known: SystemBounds,
    constraints: Sequence[Any],
    report: NativeReport,
) -> list[Any]:
    """Project out the auxiliary decision variables of the hard rows.

    A variable qualifies when it is continuous, has no cost, appears
    nowhere else in ``system`` and every active row that uses it is a
    plain hard one.  It stays when the projection would take more rows.
    """
    elsewhere = json.dumps(
        {
            k: v
            for k, v in system.items()
            if k not in ("user_constraint_array", "decision_variable_array")
        }
    )
    ucs = list(constraints)
    pending = [
        str(dv["name"])
        for dv in system.get("decision_variable_array") or []
        if _AUX_FIELDS.issuperset(dv) and json.dumps(str(dv["name"])) not in elsewhere
    ]
    taken = {str(uc.get("name")) for uc in ucs}
    next_uid = max((int(uc.get("uid", 0)) for uc in ucs), default=0) + 1
    progress = True
    while progress:
        progress = False
        for name in list(pending):
            ref = ("decision_variable", name, "value")
            users = [
                uc
                for uc in ucs
                if uc.get("active") is not False
                and name in _DV_REF_RE.findall(str(uc.get("expression", "")))
            ]
            rows = [r for uc in users if (r := read_row(uc)) and ref in r.terms]
            if not users or len(rows) != len(users):
                continue
            new = project_out(rows, ref, known)
            if new is None or len(new) > len(rows) or any(not r.terms for r in new):
                continue
            entries: dict[int, list[Any]] = {}
            used: set[str] = set()
            for row in new:
                source = row.source or {}
                base = str(source.get("name"))
                uid = int(source.get("uid", 0))
                label, n = base, 2
                while label in used or (label != base and label in taken):
                    label, n = f"{base}_{n}", n + 1
                if label != base:
                    uid, next_uid = next_uid, next_uid + 1
                used.add(label)
                taken.add(label)
                entries.setdefault(id(row.source), []).append(
                    _entry(row, label, uid, name)
                )
            gone = {id(uc) for uc in users}
            ucs = [
                item
                for uc in ucs
                for item in (entries.get(id(uc), []) if id(uc) in gone else [uc])
            ]
            report.eliminated.append(
                {
                    "variable": name,
                    "rows_before": [str(uc.get("name")) for uc in users],
                    "rows_after": sorted(used),
                }
            )
            pending.remove(name)
            progress = True
    return ucs


# ── open hours ────────────────────────────────────────────────────────────


def tighten_open_hours(
    known: SystemBounds, constraints: Sequence[Any], report: NativeReport
) -> list[Any]:
    """Per-hour "no limit" values brought down to the row's own size.

    The new value stays 10 % (at least 1) above the largest value the row
    can take, so the hour is as open as before.
    """
    out: list[Any] = []
    for uc in constraints:
        row = read_row(uc, soft=True) if "rhs" in uc else None
        if row is None or row.equality or max(row.rhs) < _OPEN_HOUR:
            out.append(uc)
            continue
        peak = known.peak(row.terms)
        if peak is None or len(peak) not in (1, len(row.rhs)):
            out.append(uc)
            continue
        roof = peak * len(row.rhs) if len(peak) == 1 else peak
        new = tuple(
            min(v, p + max(1.0, 0.1 * abs(p))) if v >= _OPEN_HOUR else v
            for v, p in zip(row.rhs, roof, strict=True)
        )
        changed = sum(a != b for a, b in zip(new, row.rhs, strict=True))
        if not changed:
            out.append(uc)
            continue
        flip = -1.0 if parse_is_ge(uc) else 1.0
        out.append({**uc, "rhs": [[flip * v for v in new]]})
        report.open_hours.append({"name": str(uc.get("name")), "hours": changed})
    return out


def parse_is_ge(uc: Mapping[str, Any]) -> bool:
    """True for a ``>=`` row."""
    return ">=" in str(uc.get("expression", ""))


def simplify_user_constraints(
    system: Mapping[str, Any],
    constraints: Sequence[Any],
    report: NativeReport | None = None,
) -> list[Any]:
    """All three passes; every change goes to ``report``."""
    report = report if report is not None else NativeReport()
    known = SystemBounds(system)
    before = len(constraints)
    n_drop = len(report.never_binding)
    ucs = drop_redundant_rows(known, constraints, report)
    ucs = eliminate_auxiliary_variables(system, known, ucs, report)
    ucs = drop_redundant_rows(known, ucs, report)
    ucs = tighten_open_hours(known, ucs, report)
    logger.info(
        "user constraints: %d -> %d (%d satisfied by the bounds of their "
        "variables, %d auxiliary variable(s) eliminated, open hours resized in %d)",
        before,
        len(ucs),
        len(report.never_binding) - n_drop,
        len(report.eliminated),
        len(report.open_hours),
    )
    return ucs


__all__ = [
    "AUXILIARY_UC_MODES",
    "Row",
    "SystemBounds",
    "drop_redundant_rows",
    "eliminate_auxiliary_variables",
    "format_terms",
    "project_out",
    "read_row",
    "simplify_user_constraints",
    "tighten_open_hours",
]
