# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Range-checked ``argparse`` value types.

``type=int`` / ``type=float`` accept values a tool cannot use (``0``
workers, ``-1`` threads, a ``nan`` or ``inf`` pause, ``1e-400``), which
then fail deep inside the run with a traceback (``ZeroDivisionError``,
``ValueError`` from a pool, an endless ``sleep``).  These types reject
them at parse time, so the tool exits 2 with one ``argument --x: ...``
line naming the option, the argparse convention::

    parser.add_argument("--workers", type=int_at_least(1))
    parser.add_argument("--pause", type=finite_float(minimum=0.0))
"""

from __future__ import annotations

import argparse
import math
from collections.abc import Callable


def int_at_least(minimum: int) -> Callable[[str], int]:
    """An ``int`` type accepting only values ``>= minimum``."""

    def parse(text: str) -> int:
        try:
            value = int(text)
        except ValueError:
            raise argparse.ArgumentTypeError(
                f"invalid integer value: {text!r}"
            ) from None
        if value < minimum:
            raise argparse.ArgumentTypeError(f"must be >= {minimum}, got {value}")
        return value

    parse.__name__ = f"int>={minimum}"
    return parse


def finite_float(
    minimum: float | None = None,
    maximum: float | None = None,
    *,
    exclusive_minimum: bool = False,
) -> Callable[[str], float]:
    """A finite ``float`` type (no ``nan`` / ``inf``; ``1e-400`` and other
    underflows parse as 0) inside ``[minimum, maximum]`` (``(minimum,``
    with *exclusive_minimum*)."""

    def parse(text: str) -> float:
        try:
            value = float(text)
        except ValueError:
            raise argparse.ArgumentTypeError(f"invalid number: {text!r}") from None
        if not math.isfinite(value):
            raise argparse.ArgumentTypeError(f"must be a finite number, got {text!r}")
        if minimum is not None:
            if exclusive_minimum and value <= minimum:
                raise argparse.ArgumentTypeError(
                    f"must be > {minimum:g}, got {value:g}"
                )
            if not exclusive_minimum and value < minimum:
                raise argparse.ArgumentTypeError(
                    f"must be >= {minimum:g}, got {value:g}"
                )
        if maximum is not None and value > maximum:
            raise argparse.ArgumentTypeError(f"must be <= {maximum:g}, got {value:g}")
        return value

    parse.__name__ = "finite float"
    return parse
