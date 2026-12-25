# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic stand-ins of the DEP workbooks (``bench_dep``).

The authors' sheet layouts of doi:10.21227/81n1-zp95, written with
openpyxl on a 5-node system: substations 4 (existing) and 5 (new), load
nodes 1-3 (node 3 from stage 2), branches 1: 1-4, 2: 1-2, 3: 2-3,
4: 3-5, 5: 2-5.

* ``style="ids"`` (the 24-node workbook): the existing branches listed
  by id in the "Feeders" sheet, one price column, loads in MW;
* ``style="colours"`` (the 86/138-node workbooks): the branch kinds as
  row fills, one "Existing Branches" conductor, a price per substation,
  infinite substation lives, a switchable list and loads in kW.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

import openpyxl
from openpyxl.styles import PatternFill

BRANCHES = [
    (1, 1, 4, 1.0),
    (2, 1, 2, 2.0),
    (3, 2, 3, 1.5),
    (4, 3, 5, 1.0),
    (5, 2, 5, 2.5),
]
KINDS = {1: "fixed", 2: "replaceable", 3: "new", 4: "new", 5: "new"}
PEAKS = {1: [1.0, 1.2], 2: [0.5, 0.6], 3: [0.0, 0.8]}


def _fill(kind: str) -> PatternFill:
    if kind == "replaceable":
        return PatternFill("solid", fgColor=openpyxl.styles.colors.Color(theme=4))
    rgb = {"fixed": "FFFFFF00", "new": "FF92D050"}[kind]
    return PatternFill("solid", fgColor=rgb)


def write_workbook(path: Path, style: str = "ids") -> Path:
    """Write the synthetic workbook to *path*."""
    wb = openpyxl.Workbook()
    wb.remove(wb.active)
    colours = style == "colours"

    def sheet(name: str, rows: list[list[Any]]) -> Any:
        ws = wb.create_sheet(name)
        for r in rows:
            ws.append(r)
        return ws

    notes = [
        ["Base Voltage", "10 kV"],
        ["Base MVA", 1],
        ["Network Power Factor", 0.9],
        ["Interest Rate", 0.1],
    ]
    if colours:
        notes.append(["Switchable Branches", "1, 3"])
    rows: list[list[Any]] = [
        ["Branch", None, None, "Length (km)"],
        ["Branch ID", "Position"],
        [None, "From", "To"],
    ]
    for i, (bid, a, b, ln) in enumerate(BRANCHES):
        row: list[Any] = [bid, a, b, ln, None, None, None, None]
        row += notes[i] if i < len(notes) else []
        rows.append(row)
    ws = sheet("5-Node Test Network", rows)
    if colours:
        for i, (bid, *_) in enumerate(BRANCHES):
            for col in range(1, 5):
                ws.cell(row=4 + i, column=col).fill = _fill(KINDS[bid])
    hdr = ["Branch ID", "Max Capacity (MVA)", "Impedance (ohm/km)", "Op cost"]
    alt_hdr = ["Alternative", "Max", "Z", "Investment Cost ($ per km)", "Op"]
    feeders: list[list[Any]] = []
    if colours:
        feeders += [["Existing Branches"], hdr, [None, 2.0, 0.5, 400, 0.3, 5], []]
    else:
        feeders += [["Fixed Branches"], hdr, [1, 2.0, 0.5, 400, 0.3, 5], []]
        feeders += [["Reinforcable Feeders (Initial State)"], hdr]
        feeders += [[2, 2.0, 0.5, 400, 0.3, 5], []]
    feeders += [["Alternatives for reinforcing feeders"], alt_hdr]
    feeders += [[1, 4.0, 0.4, 20000, 500, 0.3, 5], []]
    feeders += [["Alternatives for Constructing New Feeders"], alt_hdr]
    feeders += [[1, 2.0, 0.5, 15000, 350, 0.3, 5]]
    feeders += [[2, 4.0, 0.4, 25000, 450, 0.3, 5], []]
    feeders += [[None, "<<Useful life of all feeders are assumed to be 20 years>>"]]
    sheet("Feeders", feeders)
    life = "Inf" if colours else 50
    sheet(
        "Substations",
        [
            ["Substation Node", "Initial Capacity", "Maint", "Expansion Cost", "Life"],
            [4, 1.5, 1000, 100000, life],
            [5, 0, 0, 140000, life],
            [],
            ["Substation Transformer Alternatives"],
            [
                "Alternative",
                "Capacity (MW)",
                "Z",
                "Investment Cost ($)",
                "Maint",
                "Life",
            ],
            [1, 2.0, 0.2, 300000, 1000, 15],
            [2, 3.0, 0.1, 400000, 2000, 15],
        ],
    )
    if colours:
        prices = ["at Substation 4", "at Substation 5"]
        lvl = [[1, 0.7, 2000, 50.0, 52.0], [2, 1.0, 6760, 70.0, 72.0]]
    else:
        prices = ["Energy Price ($/MWh)"]
        lvl = [[1, 0.7, 2000, 50.0], [2, 1.0, 6760, 70.0]]
    scale = 1000.0 if colours else 1.0
    load: list[list[Any]] = [
        ["Nodal Peak Load (MW)", None, None, None, None, None, None, "Load Levels"],
        [None] * 7 + ["load level", "Percentage", "Duration (Hours)", *prices],
    ]
    load += [[None] * 7 + r for r in lvl]
    load += [[], ["Node", "Year"], [None, 1, 2]]
    load += [[n, *(p * scale for p in v)] for n, v in PEAKS.items()]
    load += [[], ["Nodal Customer Number"], ["Node", "Year"], [None, 1, 2], [1, 10, 12]]
    sheet("Load", load)
    path.parent.mkdir(parents=True, exist_ok=True)
    wb.save(path)
    return path
