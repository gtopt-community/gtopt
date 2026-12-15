# -*- coding: utf-8 -*-
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared helpers for the PAMPL ``rhs`` encoding.

A :class:`UserConstraint`'s ``rhs`` field accepts several JSON shapes —
scalar, per-stage list, per-stage-per-block matrix, file ref, etc.  The
PAMPL ``rhs`` clause encodes the TB matrix (``rhs [v0, v1, …]`` for a
single row, ``rhs [[stage 1 blocks], [stage 2 blocks], …]`` for several
stages) and the field reference (``rhs "name"``); a per-stage list
``[v1, v2, …]`` has no PAMPL form.  This module centralises the recognition
rule so every converter that emits ``.pampl`` files (plexos2gtopt today,
and per issue #507 Phase 1 the future ``gtopt_expand`` / ``plp2gtopt``
PAMPL emitters) agrees byte-for-byte on which shapes get inlined vs.
written out.

Symmetric to :mod:`gtopt_shared.pampl_ident` (identifier sanitisation)
and :mod:`gtopt_shared.emissions` (per-fuel CO2 factors).
"""

from __future__ import annotations

import math
from collections.abc import Callable
from typing import Any


def pampl_rhs_vector(rhs: Any) -> list[float] | None:
    """Return the per-block RHS vector if ``rhs`` is a TB-matrix profile.

    ``UserConstraint.rhs`` accepts several shapes; only the single-row
    TB-matrix form ``[[v0, v1, ...]]`` (what plexos2gtopt's
    ``build_user_constraint_array`` emits for a per-block profile) has a
    PAMPL ``rhs [v0, v1, ...]`` encoding.

    Returns the inner block vector for that shape, or ``None`` for
    scalar / per-stage / string / multi-stage forms that must stay
    inline in the JSON.
    """
    if (
        isinstance(rhs, list)
        and len(rhs) == 1
        and isinstance(rhs[0], list)
        and rhs[0]
        and all(isinstance(v, (int, float)) for v in rhs[0])
    ):
        return [float(v) for v in rhs[0]]
    return None


def _numeric_row(row: Any) -> bool:
    """True for a non-empty list of finite numbers (PAMPL has no inf/nan)."""
    return (
        isinstance(row, list)
        and bool(row)
        and all(
            isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(v)
            for v in row
        )
    )


def pampl_rhs_clause(rhs: Any, fmt: Callable[[float], str] = repr) -> str | None:
    """Return the PAMPL ``rhs`` clause value for ``rhs``, or ``None``.

    - single-row TB matrix ``[[v0, ...]]`` -> ``[v0, ...]``
    - multi-row TB matrix ``[[...], [...]]`` -> ``[[...], [...]]`` (one row
      per stage, one value per block of that stage)
    - non-empty field name ``"name"`` -> ``"name"`` (a FileSched reference;
      names carrying quotes, backslashes or control characters stay inline)

    Scalars, per-stage lists and anything else return ``None``: they stay
    inline in the JSON.  ``fmt`` renders one value (``fmt_exact`` in the
    converters, so the text round-trips bit-exactly).
    """
    if isinstance(rhs, str):
        if rhs and all(c >= " " and c not in '"\\\x7f' for c in rhs):
            return f'"{rhs}"'
        return None
    if not isinstance(rhs, list) or not rhs or not all(_numeric_row(r) for r in rhs):
        return None
    rows = ["[" + ", ".join(fmt(float(v)) for v in row) + "]" for row in rhs]
    if len(rows) == 1:
        return rows[0]
    return "[" + ", ".join(rows) + "]"
