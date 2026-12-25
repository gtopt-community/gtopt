# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_energy_balance — energy balance of a gtopt run (IRES / IEA / BNE).

Reads a planning JSON and its output directory and writes the balance
per product (carrier) and period: supply (production, imports, stock
changes), transformation (power plants, refineries, converters), own
use, losses, final consumption by sector, unmet requirements and the
statistical difference as a check.  Physical units per carrier and an
energy unit (TJ / Tcal / ktoe) on an NCV (IEA / IPCC) or GCV (BNE)
basis.  See an internal design note.

Public API:
    main          — argparse entry point
    CaseBalance   — collects balance entries of one case
    aggregate     — sums entries into balance rows (+ TES, STATDIFF)
    detail_rows   — per-element, per-node detail (terminals, tanks, nodes)
    energy_pivot  — flows × products table for one scenario and period
"""

from __future__ import annotations

from gtopt_energy_balance.balance import CaseBalance, aggregate, detail_rows
from gtopt_energy_balance.main import energy_pivot, main

__all__ = ["CaseBalance", "aggregate", "detail_rows", "energy_pivot", "main"]
