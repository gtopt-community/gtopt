"""Mock PLP parser carrying one FALLA central (the case VOLL).

``GTOptWriter.process_options`` derives ``demand_fail_cost`` from the
cheapest FALLA central and refuses a case without one, so option-only
tests build their writer on this parser instead of a bare ``MagicMock``.
"""

from __future__ import annotations

from typing import Any
from unittest.mock import MagicMock

#: FALLA cost of :func:`falla_case_parser` ($/MWh).
FALLA_COST = 1000.0


def falla_case_parser(cost: float = FALLA_COST, **parsed: Any) -> MagicMock:
    """A parser whose ``parsed_data`` has one FALLA central at *cost*."""
    central_parser = MagicMock()
    central_parser.centrals = [
        {"type": "falla", "bus": 1, "name": "FALLA_1", "gcost": cost}
    ]
    plp = MagicMock()
    plp.parsed_data = {"central_parser": central_parser, **parsed}
    return plp
