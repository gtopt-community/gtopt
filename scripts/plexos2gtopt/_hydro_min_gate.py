# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Commit-gated hydro per-plant minimum rows (``--hydro-min-gate commit``).

PLEXOS writes the per-plant generation floors of a hydro plant as a
Constraint on the SUM of its units, e.g. ``MACHICURAmin``::

    generator("MACHICURA_U1").generation
      + generator("MACHICURA_U2").generation >= 12

and gates it internally on the units' commitment: when PLEXOS keeps
every unit OFF the floor is relaxed.  Emitted as a plain hard row the
floor forces the plant ON in every block, so a block with too little
water (or a unit held OFF by its own commitment) makes the LP
infeasible.  These rows carry no PLEXOS Penalty Price, so they are
emitted HARD whatever ``--hydro-min-mode`` says (the ``soft`` mode only
keeps them off the audited HARD list; the no-penalty rule still makes
them hard), and they are emitted ungated unless ``--hydro-min-gate
commit`` is given.

The gate reads the units' ``Commitment.status`` (the binary ``u`` of
each unit's ``Commitment``) — never ``Generator.pmin``, which in gtopt
is a must-run bound (``pmin > 0`` forces ``u = 1``).  For a floor row
``L(gen) >= m`` with committed units ``k`` in ``L`` it emits one row
per unit::

    L(gen) >= m · u_k        (constant m)
    L(gen) - M · u_k >= m_t - M,   M = max_t m_t   (per-block m_t)

so the floor holds in every block where at least one unit of the
plant is committed and vanishes when all of them are off — the
conditional plant minimum PLEXOS applies (the plant-level analogue of
``Commitment.pmin · u``).  For a constant ``m`` both forms are the same
row; the big-M form only appears with a per-block RHS (it is exact for
a binary ``u``, and its LP relaxation is the usual big-M one).

Generator terms of units without a ``Commitment`` (always on) keep the
plain row: nothing gates them.  Rows other than plant floors (caps,
ramps, ``eco`` flow floors, daily energy sums) are unchanged.
"""

from __future__ import annotations

import dataclasses
import logging
import re
from typing import Callable, Iterable

from ._numfmt import fmt_exact
from .entities import CommitmentSpec, UserConstraintSpec

logger = logging.getLogger(__name__)

#: ``--hydro-min-gate`` values; ``none`` (default) keeps the rows as
#: they are, so the default LP does not change.
HYDRO_MIN_GATES = ("commit", "none")
DEFAULT_HYDRO_MIN_GATE = "none"

#: Plant floors that are gated: ``<PLANT>min`` (the per-plant minimum
#: generation).  ``eco`` floors are flow obligations (served by spill as
#: well, see ``--eco-flow-mode``) and stay as they are.
_FLOOR_RE = re.compile(r"^(?P<stem>[A-Z][A-Za-z0-9_]*?)min$")
_GEN_TERM_RE = re.compile(r'generator\("(?P<gen>[^"]+)"\)\.generation\b(?!_prev)')
_FLOOR_EXPR_RE = re.compile(
    r"^(?P<lhs>.*?)\s*>=\s*(?P<rhs>[+-]?\d+(?:\.\d+)?(?:[eE][+-]?\d+)?)\s*$",
    re.S,
)


@dataclasses.dataclass
class GateReport:
    """What :func:`gate_hydro_min_rows` changed (logged and tested)."""

    gated: dict[str, list[str]] = dataclasses.field(default_factory=dict)
    ungated: dict[str, str] = dataclasses.field(default_factory=dict)


def _floor_terms(uc: UserConstraintSpec) -> tuple[str, float, list[str]] | None:
    """``(lhs, rhs, generators)`` of a ``>=`` plant floor, else ``None``."""
    m = _FLOOR_EXPR_RE.match(uc.expression.strip().rstrip(";"))
    if m is None:
        return None
    lhs = m["lhs"].strip()
    gens = [g["gen"] for g in _GEN_TERM_RE.finditer(lhs)]
    if not gens:
        return None
    return lhs, float(m["rhs"]), gens


def _gate_rows(
    uc: UserConstraintSpec, lhs: str, rhs: float, units: Iterable[str]
) -> tuple[UserConstraintSpec, ...]:
    """One gated row per committed unit (see the module docstring)."""
    profile = tuple(float(v) for v in uc.rhs_profile)
    big_m = max(profile) if profile else rhs
    rows: list[UserConstraintSpec] = []
    for unit in units:
        status = f'commitment("uc_{unit}").status'
        if profile and min(profile) != max(profile):
            expr = f"{lhs} - {fmt_exact(big_m)} * {status} >= {fmt_exact(rhs - big_m)}"
            new_profile = tuple(v - big_m for v in profile)
        else:
            expr = f"{lhs} - {fmt_exact(big_m)} * {status} >= 0"
            new_profile = ()
        rows.append(
            dataclasses.replace(
                uc,
                name=f"{uc.name}_gate_{unit}",
                expression=expr,
                rhs_profile=new_profile,
                description=(
                    f"{uc.description} — commit-gated on uc_{unit}.status "
                    "(--hydro-min-gate commit)"
                ).strip(" —"),
            )
        )
    return tuple(rows)


def gate_hydro_min_rows(
    ucs: tuple[UserConstraintSpec, ...],
    commitments: Iterable[CommitmentSpec],
    is_hydro_uc: Callable[[str], bool],
) -> tuple[tuple[UserConstraintSpec, ...], GateReport]:
    """Replace every hydro plant floor by its commit-gated rows.

    ``is_hydro_uc(name)`` selects the hydro per-plant rows (the
    ``--hydro-min-mode`` family).  Returns the new UC tuple and a
    report.  A floor whose generators have no ``Commitment`` at all, or
    that is inactive or soft (a penalty > 0), is kept as it is.
    """
    committed = {c.generator_name for c in commitments}
    report = GateReport()
    out: list[UserConstraintSpec] = []
    for uc in ucs:
        if not (is_hydro_uc(uc.name) and _FLOOR_RE.match(uc.name)):
            out.append(uc)
            continue
        if uc.active is False or uc.daily_sum or uc.penalty > 0.0:
            out.append(uc)
            continue
        parsed = _floor_terms(uc)
        if parsed is None:
            report.ungated[uc.name] = "not a generation >= floor"
            out.append(uc)
            continue
        lhs, rhs, gens = parsed
        profile = tuple(float(v) for v in uc.rhs_profile)
        if (max(profile) if profile else rhs) <= 0.0:
            report.ungated[uc.name] = "floor <= 0"
            out.append(uc)
            continue
        units = [g for g in dict.fromkeys(gens) if g in committed]
        if not units:
            report.ungated[uc.name] = "no committed unit"
            out.append(uc)
            continue
        if len(units) < len(set(gens)):
            # A unit without a Commitment is always on: the floor of the
            # plant then holds whenever that unit runs, which no status
            # can express.  Keep the plain row.
            report.ungated[uc.name] = "a unit has no Commitment (always on)"
            out.append(uc)
            continue
        out.extend(_gate_rows(uc, lhs, rhs, units))
        report.gated[uc.name] = units
    if report.gated:
        logger.info(
            "hydro-min-gate=commit: %d plant floor(s) commit-gated on the "
            "units' Commitment.status (floor holds while a unit is on): %s",
            len(report.gated),
            ", ".join(f"{k}[{'/'.join(v)}]" for k, v in sorted(report.gated.items())),
        )
    if report.ungated:
        logger.info(
            "hydro-min-gate=commit: %d plant floor(s) kept ungated: %s",
            len(report.ungated),
            ", ".join(f"{k} ({v})" for k, v in sorted(report.ungated.items())),
        )
    return tuple(out), report


__all__ = [
    "DEFAULT_HYDRO_MIN_GATE",
    "GateReport",
    "HYDRO_MIN_GATES",
    "gate_hydro_min_rows",
]
