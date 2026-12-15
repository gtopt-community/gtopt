# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""ose2gtopt -- CNE OSE2000 hydrothermal databases to gtopt cases.

OSE2000 is the multi-node, multi-reservoir hydrothermal model the Chilean
CNE uses for the semestral node-price (PNCP) projections.  Its input
database is a tree of CSV tables (bars, lines, thermal / reservoir /
series / run-of-river / virtual units, inflows per hydrology, industrial
and vegetative demand, the monthly block shares and the hydrology
sequences).  This package reads such a tree -- both the case-map layout
(``OseCasDat.csv`` at the root, one column per input table and one row
per case) and the older flat layout with ``Ope`` / ``Opt`` file variants
-- and writes a gtopt planning (JSON + Parquet), one stage per month and
one scenario per OSE2000 simulation.  ``reference`` turns the published
OSE2000 marginal-cost outputs (``BarSisCMgEta*.csv``) into a long table
for the comparison with gtopt.  See ``docs/scripts/ose2gtopt.md``.
"""

__version__ = "0.1.0"
