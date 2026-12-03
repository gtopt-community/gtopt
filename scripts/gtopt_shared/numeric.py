# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tolerant scalar parsing and finance helpers shared by the converters.

* :func:`float_or` / :func:`int_or` -- parse a CSV cell, falling back to a
  default for ``None``, blanks and unparsable text;
* :func:`csv_cell` -- a stripped cell of a CSV row by column name;
* :func:`capital_recovery_factor` -- the annuity factor
  ``r(1+r)^n / ((1+r)^n - 1)``, with the same edge cases as gtopt's C++
  helper.
"""

from __future__ import annotations

import math
from collections.abc import Mapping, Sequence
from typing import Any


def float_or(value: Any, default: float = 0.0) -> float:
    """``float(value)``; ``default`` for ``None``, blanks or bad text."""
    if value is None:
        return default
    if isinstance(value, str):
        value = value.strip()
        if not value:
            return default
    try:
        return float(value)
    except (TypeError, ValueError):
        return default


def int_or(value: Any, default: int = 0) -> int:
    """``int(float(value))`` (so ``"3.0"`` parses); ``default`` otherwise."""
    parsed = float_or(value, float("nan"))
    if not math.isfinite(parsed):
        return default
    return int(parsed)


def csv_cell(header: Mapping[str, int], row: Sequence[str], column: str) -> str:
    """Stripped cell ``column`` of ``row``; ``""`` when the column is absent."""
    idx = header.get(column)
    if idx is None or idx >= len(row):
        return ""
    return row[idx].strip()


def capital_recovery_factor(rate: float, life: float | None) -> float:
    """CRF(r, n) = r(1+r)^n / ((1+r)^n - 1), mirroring the C++ helper.

    ``life`` unset or ``<= 0`` -> perpetuity (``max(r, 0)``); ``r == 0`` ->
    straight line (``1/n``); ``r <= -1`` -> 0.
    """
    if rate <= -1.0:
        return 0.0
    if life is None or life <= 0.0:
        return max(rate, 0.0)
    if abs(rate) < 1e-12:
        return 1.0 / life
    g = (1.0 + rate) ** life
    return rate * g / (g - 1.0)
