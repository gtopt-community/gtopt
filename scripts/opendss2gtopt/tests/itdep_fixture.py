# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic stand-in of the 36-node T&D workbook (``bench_itdep``).

The authors' sheet names and column groups, written with openpyxl:
transmission nodes 1-3 (interface 3), one distribution system 31, 32
with a new node 33.  Used by the unit tests and the CLI smoke case.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

import openpyxl

SEASONS = 2
CONDS = 3


def write_workbook(path: Path, layout: str = "zenodo") -> Path:
    """Write the synthetic workbook to *path*.

    *layout* ``"dataport"`` writes the IEEE DataPort form of the same
    system: no total-cost column in the candidate generation, one group
    of existing feeders and one of candidate feeders (the replacement
    as a second circuit in parallel)."""
    wb = openpyxl.Workbook()
    wb.remove(wb.active)

    def sheet(name: str, rows: list[list[Any]]) -> None:
        ws = wb.create_sheet(name)
        for r in rows:
            ws.append(r)

    hdr = [["Transmission level"], ["head"]]
    sheet(
        "Demands",
        hdr
        + [
            [1, 2, 50.0, 11000, None, 1, 31, 2.0, 11000, 0.9],
            [2, 1, 0.0, 0, None, 2, 32, 1.0, 11000, 0.8],
            [None] * 5 + [3, 33, 1.0, 11000, 0.95],
        ],
    )
    sheet(
        "Existing generation",
        hdr + [[1, 1, 60.0, 60, None, 1, 32, 2.0, 60]],
    )
    if layout == "dataport":
        sheet(
            "Candidate generation",
            [["Transmission level", None, None, None, None, None, "Distribution"]]
            + [["head"], [1, 1, 100.0, 120000, 0, None, 1, 32, 5.0, 118000, 0]],
        )
        sheet(
            "Existing lines",
            hdr
            + [
                [1, 1, 2, 40.0, 0.4, None, 1, 31, 32, 5.0, 0.1, 0.08],
                [2, 2, 3, 40.0, 0.2, None, 2, 3, 31, 5.0, 0.12, 0.09],
            ],
        )
        sheet(
            "Candidate lines",
            hdr
            + [
                [1, 1, 3, 40.0, 0.3, 500000.0, None]
                + [1, 3, 31, 5.0, 0.12, 0.09, 7000.0],
                [2, 1, 3, 40.0, 0.3, 500000.0, None]
                + [2, 32, 33, 5.0, 0.08, 0.06, 5000.0],
            ],
        )
    else:
        sheet(
            "Candidate generation",
            hdr
            + [
                [1, 1, 100.0, 120000, 12e6, 0, None, 1, 32, 5.0, 118000, 590000, 0],
            ],
        )
        sheet(
            "Existing lines",
            hdr
            + [
                [1, 1, 2, 40.0, 0.4, None, 1, 31, 32, 5.0, 0.1, 0.08, None]
                + [2, 3, 31, 5.0, 0.12, 0.09],
                [2, 2, 3, 40.0, 0.2],
            ],
        )
        sheet(
            "Candidate lines",
            hdr
            + [
                [1, 1, 3, 40.0, 0.3, 500000.0, None]
                + [1, 3, 31, 10.0, 0.06, 0.045, 7000.0, None]
                + [11, 32, 33, 5.0, 0.08, 0.06, 5000.0],
                [2, 1, 3, 40.0, 0.3, 500000.0],
            ],
        )
    sheet(
        "LTU_Demand growth factors",
        [["Long-term"], ["Scenario", "g"], [1, 1.1], [2, 0.9]],
    )
    sheet("LTU_Probabilities", [["Long-term"], ["Scenario", "p"], [1, 0.5], [2, 0.5]])
    hours = [[b, k, 100.0 * k] for b in range(1, SEASONS + 1) for k in (1, 2, 3)]
    sheet("STU_Number of hours", [["x"], ["x"], ["b", "s", "h"], [None], *hours])
    lf = [
        [b, k, 0.5, 0.6, 0.4 + 0.1 * k]
        for b in range(1, SEASONS + 1)
        for k in (1, 2, 3)
    ]
    sheet("STU_Nodal Demand Factors", [["x"], ["x"], ["b"], [None, None, 1, 2, 3], *lf])
    wf = [[b, k, 0.2 * k, 0.1, 0.3] for b in range(1, SEASONS + 1) for k in (1, 2, 3)]
    sheet(
        "STU_Nodal Wind Power Factors",
        [["x"], ["x"], ["b"], [None, None, 1, 2, 3], *wf],
    )
    path.parent.mkdir(parents=True, exist_ok=True)
    wb.save(path)
    return path
