# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_unit_study — what does one new unit earn, and what does it change?

Starting from a solved base case (e.g. a CEN PLP case converted with
plp2gtopt and solved with SDDP), add one unit at a bus
(:mod:`gtopt_shared.derive_case`: solar / wind / thermal / BESS, or one
per row of a candidate CSV), re-solve with SDDP hot-started from the base
cuts (and cold, for comparison), and report the unit's market statistics
per hydrology and aggregated (mean, P10 / P50 / P90): generation,
capacity factor, bus LMP, discounted revenue, capture price, curtailment,
BESS arbitrage and cycles, cost recovery, NPV / IRR, plus the system
impact (cost delta, LMP changes around the bus, displaced dispatch).

See docs/how-to/new-unit-hot-start.md.
"""

from .convergence import RunSummary, read_run
from .economics import Economics, economics_table
from .stats import UnitStats, compute_unit_stats

__all__ = [
    "Economics",
    "RunSummary",
    "UnitStats",
    "compute_unit_stats",
    "economics_table",
    "read_run",
]
