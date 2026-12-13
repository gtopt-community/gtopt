# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The one "unrated branch" rule of the converters.
MATPOWER marks an unrated branch with ``RATE_A = 0``; many published
cases (case30 / case57 / case118 style, and pandapower's networks built
from them) use ``9900``, PSS/E / PLP data ``9999``, and pandapower's
``from_ppc`` writes ``RATE_A = 0`` as ``max_i_ka`` / ``sn_mva = 99999``.
None of these is a physical rating: a converter writes such a branch
WITHOUT ``tmax_ab`` / ``tmax_ba`` (gtopt's "unlimited", whose loss range
gtopt derives from the system), never a placeholder number.

The rule is sentinel-based: unrated = 0, not finite, or EXACTLY one of
:data:`PLACEHOLDERS_MW` (relative tolerance :data:`PLACEHOLDER_RTOL`).
Any other rating is kept, even a large one (reduced or aggregated
corridors can exceed 9.9 GW); ratings ``>= LARGE_MW`` are only counted
and reported once per case by :func:`log_ratings`.
"""

from __future__ import annotations

import logging
import math
from collections.abc import Iterable

#: The known "unrated" placeholders [MW].
PLACEHOLDERS_MW: tuple[float, ...] = (9900.0, 9999.0, 99999.0)
#: Relative tolerance of the placeholder match.
PLACEHOLDER_RTOL: float = 1e-6
#: A kept rating at or above this is reported as suspiciously large.
LARGE_MW: float = 9900.0


def is_placeholder(rating: float) -> bool:
    """Whether ``rating`` is one of :data:`PLACEHOLDERS_MW`."""
    return any(
        math.isclose(rating, p, rel_tol=PLACEHOLDER_RTOL, abs_tol=0.0)
        for p in PLACEHOLDERS_MW
    )


def is_unrated(rating_mw: float | None) -> bool:
    """Whether ``rating_mw`` means "no rating": missing, not finite,
    ``<= 0`` or a known placeholder."""
    return (
        rating_mw is None
        or not math.isfinite(rating_mw)
        or rating_mw <= 0.0
        or is_placeholder(rating_mw)
    )


def rating_mw(rating: float | None) -> float | None:
    """``rating`` [MW] as a gtopt ``tmax``, or ``None`` when unrated."""
    if rating is None or is_unrated(rating):
        return None
    return float(rating)


def log_ratings(
    logger: logging.Logger, source: str, tmax: Iterable[float | None]
) -> tuple[int, int]:
    """Report the ratings of a case once: an info line with the number of
    unrated branches, a warning with the number of kept ratings
    ``>= LARGE_MW``.  Returns ``(unrated, large)``."""
    values = list(tmax)
    unrated = sum(1 for v in values if v is None)
    large = sum(1 for v in values if v is not None and v >= LARGE_MW)
    if unrated:
        logger.info(
            "%s: %d of %d branch(es) unrated (rating 0 or a placeholder %s MW): "
            "written without tmax",
            source,
            unrated,
            len(values),
            "/".join(f"{p:.0f}" for p in PLACEHOLDERS_MW),
        )
    if large:
        logger.warning(
            "%s: %d branch(es) with a suspiciously large rating kept "
            "(>= %.0f MW, not a known placeholder)",
            source,
            large,
            LARGE_MW,
        )
    return unrated, large
