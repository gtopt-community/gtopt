# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic 5-node Jooshaki workbook shared by the unit tests and the
public-CLI e2e case: substation S (node 5) feeds 1-2-3 and 4, the tie
3-4 closes the loop.  Loads 1, 2, 3, 4 MW; customers 10, 20, 30, 40;
1 km sections with 0.1 failures/(km·yr) (section 1-2: 2 km), repair
4 h, switching 1 h.
"""

from __future__ import annotations

from pathlib import Path

import openpyxl

NODES = [(1, 1.0, 10), (2, 2.0, 20), (3, 3.0, 30), (4, 4.0, 40)]
# (no, from, to, length km)
SECTIONS = [(1, 5, 1, 1.0), (2, 1, 2, 2.0), (3, 2, 3, 1.0), (4, 5, 4, 1.0)]
TIE = (5, 3, 4, 1.0)


def write_tj2p(path: Path) -> Path:
    """TSG 2020 layout (qhq1-gp87 flavour: with ``Branch No.``) at *path*."""
    wb = openpyxl.Workbook()
    ws = wb.active
    assert ws is not None
    ws.title = "Load Nodes"
    ws.append(["Node", "Average Load (MW)", "Number of Customers"])
    for row in NODES:
        ws.append(list(row))
    ws["J3"] = "Substation nodes"
    ws["K3"] = " 5"
    ws["J4"] = "Weighting factor for SAIFI"
    ws["K4"] = 3
    ws["J5"] = "Weighting factor for SAIDI"
    ws["K5"] = 2
    ws["J6"] = "Weighting factor for EENS"
    ws["K6"] = 1
    br = wb.create_sheet("Branches")
    br.append(
        [
            "Branch No.",
            "From",
            "to ",
            "Length (km)",
            "Repair Time (h)",
            "Switching Time (h)",
            "Failure rate",
        ]
    )
    for no, a, b, length in [*SECTIONS, TIE]:
        br.append([no, a, b, length, 4.0, 1.0, 0.1 * length])
    br.append([None, None, None])
    dg = wb.create_sheet("DG")
    dg.append(["Node", "Capacity (MW)"])
    dg.append([3, 1])
    wb.save(path)
    return path
