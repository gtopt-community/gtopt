# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gilda2gtopt: convert a gilda-opts HEMS case JSON to a gtopt planning JSON.

Minimal subset (issue #1050, phase 1 "none"-gap rows): buses, demands,
grids (energy buy/sell), local_sources (PV/wind profiled generation) and
besss (home batteries).  One scenario, one stage, blocks = gilda
``blocks`` durations.

Out of scope (rejected with :class:`GildaUnsupported`): TSSA, CESA,
electric cars, SRTS, thermal units, lines; and, unless
``drop_unsupported_costs``, the grid ``power_tariff`` and bess
``efin_price`` cost terms.
"""

from __future__ import annotations

from ._convert import UNSUPPORTED_ELEMENTS, GildaUnsupported, convert_case

__all__ = ["UNSUPPORTED_ELEMENTS", "GildaUnsupported", "convert_case"]
