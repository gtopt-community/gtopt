# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Independent reference solution of an energy-and-reserve case.

Solves the case with :func:`gtopt_shared.dc_reference.solve_dc_reference`
(the textbook DC OPF with zonal reserves on SciPy's HiGHS, no gtopt code)
and writes one long CSV of the quantities gtopt must reproduce: unit
energy and reserve schedules [MW], nodal energy prices [$/MWh] and zone
reserve prices [$/MW·h] per hour, plus the total cost [$].  An element
whose value is the same in every hour gets one row with block 0.
"""

from __future__ import annotations

import csv
from pathlib import Path
from typing import Any

from gtopt_shared.dc_reference import DcReference, solve_dc_reference

#: Columns of the reference CSV.
COLUMNS: tuple[str, ...] = ("quantity", "element", "block", "value")


def reference_rows(ref: DcReference) -> list[tuple[str, str, int, float]]:
    """``(quantity, element, block, value)`` rows of *ref*."""
    rows: list[tuple[str, str, int, float]] = [
        ("total_cost", "system", 0, ref.objective)
    ]
    groups = (
        ("generation_mw", ref.generation),
        ("up_reserve_mw", ref.up_reserve),
        ("down_reserve_mw", ref.down_reserve),
        ("lmp", ref.lmp),
        ("up_reserve_price", ref.up_price),
        ("down_reserve_price", ref.down_price),
        ("shed_mw", ref.shed),
        ("flow_mw", ref.flow),
    )
    for quantity, table in groups:
        for name, values in table.items():
            if len(values) > 1 and max(values) - min(values) <= 1e-9:
                rows.append((quantity, name, 0, round(values[0], 9)))
                continue
            for t, v in enumerate(values, start=1):
                rows.append((quantity, name, t, round(v, 9)))
    return rows


def write_reference(case: dict[str, Any], out_dir: Path) -> Path:
    """Solve *case* with the reference LP; write ``<name>_reference.csv``."""
    ref = solve_dc_reference(case)
    path = Path(out_dir) / f"{case['system']['name']}_reference.csv"
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(COLUMNS)
        w.writerows(reference_rows(ref))
    return path
