# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared helpers of the gtopt_lng_econ tests."""

from __future__ import annotations

from pathlib import Path
from typing import Any

from gtopt_lng_econ.lp_ref import Result

#: Repository ``cases/`` directory (absent in a wheel install).
CASES_DIR = Path(__file__).resolve().parents[3] / "cases"


def get(res: Result, key: str) -> Any:
    """``objective`` / ``status`` / ``<field>.<name>`` of a Result."""
    if key in ("objective", "status"):
        return getattr(res, key)
    field, name = key.split(".", 1)
    return getattr(res, field)[name]


def close(a: Any, b: Any, rel: float = 1e-4, abs_: float = 1e-3) -> bool:
    """Element-wise closeness of scalars / lists (None matches None)."""
    if isinstance(a, list):
        return len(a) == len(b) and all(close(x, y, rel, abs_) for x, y in zip(a, b))
    if a is None or b is None:
        return a is None and b is None
    if isinstance(a, str):
        return a == b
    return abs(float(a) - float(b)) <= max(abs_, rel * abs(float(b)))
