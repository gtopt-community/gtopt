# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Price of the loss above a line's ``loss_envelope`` (its overflow tier).

gtopt models a line's losses on ``[0, loss_envelope]`` and, when the flow
may go past it (no flow cap, or ``tmax`` above the envelope), prices the
loss of that overflow tier at ``Line.loss_overflow_cost``, whose default
is the case's ``demand_fail_cost`` (VOLL).

The converters give such an envelope to lines whose flow is *not* limited
there: OSE2000 lines without an enforced limit (envelope = rating) and the
equivalents of a network reduction (corridors, Kron fill-ins, proxy-sized
envelopes).  Their loss above the envelope is physical loss of a real
flow, not a limit violation, so pricing it at the VOLL adds fictitious
cost that moves with ``demand_fail_cost`` and distorts the LMPs.  They get
:data:`LOSS_OVERFLOW_EPS` instead: the size of gtopt's ``loss_thermal_cost``,
a guard against a fictitious loss sink under negative bus prices.

The CLI value ``gtopt`` (:func:`parse_loss_overflow_cost` -> ``None``)
leaves the field unset, so gtopt's default applies (the old behaviour).
"""

from __future__ import annotations

import argparse
from collections.abc import Iterable
from typing import Any

__all__ = [
    "GTOPT_DEFAULT_KEYWORD",
    "LOSS_OVERFLOW_EPS",
    "has_overflow_tier",
    "parse_loss_overflow_cost",
    "price_loss_overflow",
]

#: Default ``loss_overflow_cost`` [$/MWh] of the converters' lines whose
#: flow may exceed their ``loss_envelope`` (gtopt's ``loss_thermal_cost``).
LOSS_OVERFLOW_EPS = 0.1

#: CLI word that keeps gtopt's own default (``demand_fail_cost``).
GTOPT_DEFAULT_KEYWORD = "gtopt"


def parse_loss_overflow_cost(text: str) -> float | None:
    """CLI value of a loss-overflow-cost option: ``gtopt`` or a cost >= 0.

    ``gtopt`` -> ``None`` (gtopt's default, the ``demand_fail_cost``).
    Raises :class:`argparse.ArgumentTypeError` on anything else.
    """
    if text.strip().lower() == GTOPT_DEFAULT_KEYWORD:
        return None
    try:
        value = float(text)
    except ValueError:
        value = -1.0
    if not value >= 0.0:  # also rejects NaN
        raise argparse.ArgumentTypeError(
            f"expected a cost >= 0 [$/MWh] or '{GTOPT_DEFAULT_KEYWORD}', got {text!r}"
        )
    return value


def _peak(value: Any) -> float | None:
    """A numeric field as a float; ``None`` for unset / schedules / names."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return float(value)


def has_overflow_tier(line: dict[str, Any]) -> bool:
    """Whether @p line's flow may exceed its numeric ``loss_envelope``.

    True when the envelope is > 0 and a direction has no flow cap, a
    scheduled one (not known here: assumed open) or a numeric cap above
    the envelope.  gtopt ignores ``loss_overflow_cost`` otherwise.
    """
    env = _peak(line.get("loss_envelope"))
    if env is None or env <= 0.0:
        return False
    for key in ("tmax_ab", "tmax_ba"):
        if key not in line or line[key] is None:
            return True
        cap = _peak(line[key])
        if cap is None or cap > env:
            return True
    return False


def price_loss_overflow(lines: Iterable[dict[str, Any]], cost: float | None) -> int:
    """Set ``loss_overflow_cost = cost`` on the lines with an overflow tier.

    Only lines with losses (``use_line_losses``), an overflow tier
    (:func:`has_overflow_tier`) and no ``loss_overflow_cost`` of their own
    are touched.  ``cost = None`` (``gtopt``) touches nothing.  Returns
    the number of lines priced.
    """
    if cost is None:
        return 0
    if cost < 0.0:
        raise ValueError(f"the loss overflow cost must be >= 0, got {cost}")
    count = 0
    for line in lines:
        if (
            line.get("use_line_losses")
            and "loss_overflow_cost" not in line
            and has_overflow_tier(line)
        ):
            line["loss_overflow_cost"] = cost
            count += 1
    return count
