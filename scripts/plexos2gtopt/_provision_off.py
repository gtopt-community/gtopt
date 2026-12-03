# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS "provision off" rows as native provision caps.

A PLEXOS model can forbid a unit from offering one reserve with a
constraint whose only terms are that unit's provision, e.g.

``-1 · Replacement Reserve Provision(G) >= 0``   (``r ≤ 0``)

After the converter has split multi-family provisions
(:mod:`._provision_split`), such a row reads
``-1 * reserve_provision("provision_G__F").up >= 0``.  Since a provision
column is non-negative, the row is exactly ``urmax = 0`` (``drmax = 0`` for
``.dn``) on that provision.  With ``--plexos-provision-off native``
(default) :func:`apply_provision_off_caps` sets that cap (a per-hour zero
``urmax_profile`` / ``drmax_profile``, which the writer emits as an explicit
0) and keeps the row as an inactive provenance stub; ``uc`` keeps the row
as a user constraint (the old behaviour).

A row is converted only when it is an exact zero cap:

* active, hard (no penalty, no directive), one row per block (no scope,
  no daily sum, no energy weighting), RHS 0 (scalar, or an all-zero
  per-hour profile);
* every non-zero term is a ``reserve_provision(...)`` term on the same
  side (``.up`` or ``.dn``), all with the same sign, and the sense forces
  their sum to ``<= 0`` (``Σ c·r <= 0`` with ``c > 0``, ``Σ c·r >= 0``
  with ``c < 0``, or ``= 0``).  Zero-coefficient terms of other elements
  are ignored.

Each such column is then 0 in every block, which is what the cap states.
"""

from __future__ import annotations

import logging
from dataclasses import replace

from ._native_reserve import parse_expression
from .entities import PlexosCase, ReserveProvisionSpec, UserConstraintSpec

logger = logging.getLogger(__name__)

#: ``--plexos-provision-off`` values (first = default).
PROVISION_OFF_MODES = ("native", "uc")

_NOTE = "--plexos-provision-off native"
_ATTR_FIELD = {"up": "urmax_profile", "dn": "drmax_profile"}


def zero_cap_targets(uc: UserConstraintSpec) -> tuple[tuple[str, str], ...]:
    """``((provision, "up" | "dn"), ...)`` a row caps at 0, else ``()``."""
    exact = (
        uc.active is not False
        and not uc.penalty
        and uc.directive is None
        and not (uc.daily_sum or uc.scope or uc.constraint_type)
    )
    if not exact or any(v != 0.0 for v in uc.rhs_profile):
        return ()
    parsed = parse_expression(uc.expression)
    if parsed is None:
        return ()
    terms, sense, rhs = parsed
    if rhs != 0.0:
        return ()
    live = [t for t in terms if t.coef != 0.0]
    if not live or any(t.kind != "reserve_provision" for t in live):
        return ()
    attrs = {t.attr for t in live}
    signs = {t.coef > 0.0 for t in live}
    if len(attrs) != 1 or not attrs <= set(_ATTR_FIELD) or len(signs) != 1:
        return ()
    positive = signs.pop()
    if not (sense == "=" or (sense == "<=") == positive):
        return ()
    attr = attrs.pop()
    return tuple(dict.fromkeys((t.ref, attr) for t in live))


def _provision_name(rp: ReserveProvisionSpec) -> str:
    return rp.name or f"provision_{rp.generator_name}"


def apply_provision_off_caps(
    case: PlexosCase, mode: str = PROVISION_OFF_MODES[0]
) -> PlexosCase:
    """Turn zero-cap provision rows into ``urmax`` / ``drmax`` = 0.

    ``mode == "uc"`` returns ``case`` unchanged.  Rows whose provision is
    not in the case are left alone.
    """
    if mode not in PROVISION_OFF_MODES:
        raise ValueError(
            f"invalid --plexos-provision-off {mode!r}; "
            f"expected one of {', '.join(PROVISION_OFF_MODES)}"
        )
    if mode == "uc":
        return case
    known = {_provision_name(rp) for rp in case.reserve_provisions}
    caps: dict[str, set[str]] = {}
    replaced: dict[str, str] = {}
    for uc in case.user_constraints:
        targets = zero_cap_targets(uc)
        if not targets or any(ref not in known for ref, _ in targets):
            continue
        for ref, attr in targets:
            caps.setdefault(ref, set()).add(attr)
        replaced[uc.name] = ", ".join(
            f"{'urmax' if attr == 'up' else 'drmax'} = 0 on '{ref}'"
            for ref, attr in targets
        )
    if not replaced:
        return case
    hours = max(1, case.bundle.n_days * case.bundle.step_count)
    provisions = []
    for rp in case.reserve_provisions:
        attrs = caps.get(_provision_name(rp), set())
        if "up" in attrs:
            rp = replace(rp, urmax_profile=(0.0,) * (len(rp.urmax_profile) or hours))
        if "dn" in attrs:
            rp = replace(rp, drmax_profile=(0.0,) * (len(rp.drmax_profile) or hours))
        provisions.append(rp)
    ucs = tuple(
        replace(
            uc,
            active=False,
            description=(
                f"{uc.description} [{_NOTE}: replaced by {replaced[uc.name]}]"
            ).strip(),
        )
        if uc.name in replaced
        else uc
        for uc in case.user_constraints
    )
    logger.info(
        "provision-off rows: %d user constraint(s) replaced by a zero "
        "reserve cap on %d provision(s) (--plexos-provision-off native)",
        len(replaced),
        len(caps),
    )
    return replace(case, reserve_provisions=tuple(provisions), user_constraints=ucs)


__all__ = [
    "PROVISION_OFF_MODES",
    "apply_provision_off_caps",
    "zero_cap_targets",
]
