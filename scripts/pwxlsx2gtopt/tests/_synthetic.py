# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic 4-bus PowerWorld workbook and GAMS data for the tests.

Buses 1-4 are the record set (380 kV; bus 4 is an export equivalent whose
unit produces -50 MW in the records); bus 9 is an outside bus tied to
bus 3 in the Pout report only.  The Pout angles and flows are a DC power
flow of the injections, so the power-flow check must reproduce them.
Bus 3 also has a record-only line to bus 1 (circuit 9) that is not in
the Pout report.
"""

from __future__ import annotations

import math
from pathlib import Path
from typing import Any

import numpy as np

S_BASE = 100.0

#: ``(from, to, circuit, x p.u., Lim A MVA)`` of the Pout network.
POUT_LINES: list[tuple[int, int, str, float, float]] = [
    (1, 2, "1", 0.02, 0.0),
    (1, 2, "2", 0.04, 0.0),
    (2, 3, "1", 0.05, 300.0),
    (1, 3, "1", 0.10, 0.0),
    (3, 4, "1", 0.03, 0.0),
]
#: Tie to the outside bus 9 (Pout only).
TIE = (3, 9, "1", 0.05)
#: Record-only line (absent from the Pout report).
EXTRA_LINE = (3, 1, "9", 0.08, 0.0)

#: Bus → (gen MW, load MW) of the Pout base case.
POUT_INJ: dict[int, tuple[float, float]] = {
    1: (500.0, 0.0),
    2: (100.0, 250.0),
    3: (0.0, 200.0),
    4: (0.0, 50.0),
    9: (0.0, 150.0),
}


def _dc_angles() -> dict[int, float]:
    """DC angles [deg] of the 4-bus Pout network, bus 1 at 10 deg."""
    buses = [1, 2, 3, 4, 9]
    idx = {b: i for i, b in enumerate(buses)}
    bmat = np.zeros((5, 5))
    for a, b, _c, x, _l in [*POUT_LINES, (*TIE, 0.0)]:
        y = 1.0 / x
        i, j = idx[a], idx[b]
        bmat[i, i] += y
        bmat[j, j] += y
        bmat[i, j] -= y
        bmat[j, i] -= y
    p = np.array([(POUT_INJ[b][0] - POUT_INJ[b][1]) / S_BASE for b in buses])
    th = np.zeros(5)
    th[1:] = np.linalg.solve(bmat[1:, 1:], p[1:])
    return {b: round(math.degrees(th[idx[b]]) + 10.0, 6) for b in buses}


def pout_text() -> list[str]:
    """Pout report lines of the synthetic base case."""
    ang = _dc_angles()
    names = {1: "S-1", 2: "S-2", 3: "S-3", 4: "Border", 9: "Far Away"}
    area = {1: "S", 2: "S", 3: "S", 4: "X", 9: "Outer Land"}
    out = ["Pout Records", "Bus Flows"]
    allbr = [*POUT_LINES, (*TIE, 0.0), (9, 2, "7", 0.1, 0.0)]
    for b in (1, 2, 3, 4, 9):
        out.append(
            f"BUS {b:6d} {names[b]:<12} 380.0   MW   % 1.0000 {ang[b]:7.2f}   1 {area[b]}"
        )
        gen, load = POUT_INJ[b]
        if gen:
            out.append(f"GENERATOR 1 {gen:20.2f}")
        if load:
            out.append(f"LOAD 1 {load:25.2f}")
        for fb, tb, ckt, x, _l in allbr:
            if b not in (fb, tb):
                continue
            other = tb if b == fb else fb
            if ckt == "7":  # an OPEN branch of the outside network
                out.append(f"TO {other:6d} {names[other]:<12} {ckt}  0.00   0   (OPEN)")
                continue
            mw = math.radians(ang[b] - ang[other]) / x * S_BASE
            out.append(f"TO {other:6d} {names[other]:<12} {ckt} {mw:9.4f} 10")
        out.append('""')
    return out


def sheets() -> dict[str, list[tuple[Any, ...]]]:
    """``{title: rows}`` of the synthetic workbook."""
    ang = _dc_angles()
    bus_hdr = (
        "Zone Name",
        "Zone Num",
        "Number",
        "Name",
        "Nom kV",
        "Area Name",
        "Area Num",
        "PU Volt",
        "Volt (kV)",
        "Angle (Deg)",
        "Load MW",
        "Load Mvar",
        "Gen MW",
        "Gen Mvar",
    )
    bus_rows = [
        ("z", 1, 1, "S-1", 380, "S", 1, 1, 380, ang[1], None, None, 500, 0),
        ("z", 1, 2, "S-2", 380, "S", 1, 1, 380, ang[2], 250, 0, 100, 0),
        ("z", 1, 3, "S-3", 380, "S", 1, 1, 380, ang[3], 200, 0, None, None),
        ("z", 1, 4, "Border", 380, "X", 2, 1, 380, ang[4], None, None, -50, 0),
    ]
    line_hdr = (
        "dummy",
        "From Number",
        "From Name",
        "To Number",
        "To Name",
        "Circuit",
        "Status",
        "Branch Device Type",
        "Xfrmr",
        "R",
        "X",
        "B",
        "Lim A MVA",
    )
    line_rows = [
        ("a", a, "", b, "", c, "Closed", "Line", "NO", 0, x, 0, lim)
        for a, b, c, x, lim in POUT_LINES
    ]
    ea, eb, ec, ex, _el = EXTRA_LINE
    line_rows.append(
        ("a", ea, "", eb, "", ec, "Closed", "Line", "NO", 0.001, ex, 0.02, 0)
    )
    line_rows.append(("a", 2, "", 4, "", "1", "Open", "Line", "NO", 0, 0.03, 0, 0))
    gen_hdr = (
        "Labels All",
        "Status",
        "Zone Num of Gen",
        "Fuel Type",
        "Number of Bus",
        "Name of Bus",
        "Area Name of Gen",
        "ID",
        "Status",
        "Gen MW",
        "Gen Mvar",
        "Set Volt",
        "Min MW",
        "Max MW",
        "Min Mvar",
        "Max Mvar",
        "cost(€MWh)",
        "genfactor",
    )
    gen_rows = [
        (
            "Big",
            "Closed",
            1,
            "Coal",
            1,
            "S-1",
            "S",
            "1",
            "Closed",
            500,
            0,
            1.04,
            0,
            800,
            -300,
            300,
            40,
            1,
        ),
        (
            "Windy",
            "Closed",
            1,
            "Wind",
            2,
            "S-2",
            "S",
            "1",
            "Closed",
            100,
            0,
            1.0,
            0,
            400,
            None,
            None,
            0.1,
            0.25,
        ),
        (
            "Peaker",
            "Closed",
            1,
            "Natural Gas",
            3,
            "S-3",
            "S",
            "2",
            "Closed",
            0,
            0,
            1.0,
            10,
            200,
            -50,
            50,
            None,
            1,
        ),
        (
            "Export",
            "Closed",
            2,
            "Coal",
            4,
            "Border",
            "X",
            "1",
            "Closed",
            -50,
            0,
            1.0,
            0,
            100,
            -50,
            50,
            66,
            1,
        ),
        (
            "Off",
            "Open",
            1,
            "Hydro",
            2,
            "S-2",
            "S",
            "1",
            "Open",
            0,
            0,
            1.0,
            0,
            50,
            -5,
            5,
            30,
            0.3,
        ),
    ]
    load_hdr = (
        "Status",
        "Zone Num of Load",
        "Number of Bus",
        "Name of Bus",
        "Area Name of Load",
        "ID",
        "Status",
        "MW",
        "Mvar",
    )
    load_rows = [
        ("Closed", 1, 2, "S-2", "S", "1", "Closed", 250, 0),
        ("Closed", 1, 3, "S-3", "S", "1", "Closed", 200, 20),
        ("Open", 1, 3, "S-3", "S", "2", "Open", 30, 0),
        ("Closed", 1, 1, "S-1", "S", "1", "Closed", 0, 0),
    ]
    area_hdr = (
        "Area Num",
        "Area Name",
        "AGC Status",
        "Gen MW",
        "Load MW",
        "Tot Sched MW",
        "Int MW",
    )
    area_rows = [(1, "S", "Off AGC", 600, 450, 0, 150)]
    return {
        "Bus records": [("Bus Records",), bus_hdr, *bus_rows],
        "Line Records": [("Line Records",), line_hdr, *line_rows, (None,) * 13],
        "Gen records": [("Gen Records",), gen_hdr, *gen_rows],
        "Load records": [("Load Records",), load_hdr, *load_rows],
        "Area records": [("Area Records",), area_hdr, *area_rows],
        "power flows": [(t,) for t in pout_text()],
    }


def make_workbook(path: Path, drop: str | None = None) -> Path:
    """Write the synthetic workbook (*drop*: a sheet title to leave out)."""
    # pylint: disable-next=import-outside-toplevel
    import openpyxl

    wb = openpyxl.Workbook()
    wb.remove(wb.active)
    for title, rows in sheets().items():
        if title == drop:
            continue
        ws = wb.create_sheet(title)
        for row in rows:
            ws.append(list(row))
    wb.save(path)
    return path


GAMS_TEXT = """\
*simulation time in [s] = 2
*clearing time in [s] = 0.2
*fault bus = 3
Scalars
    Sb Base MVA /100/
    Dt Integration time step in [s] /0.025/
    angle_limit  max angle deviation in [deg] /110/
Sets
    b buses /1, 2, 3, 4/
    g(b) generators /1, 2, 3, 4/
Parameters
    cost(g) /1 40, 2 0.1, 3 90, 4 66/
    Pl(b) /1 0, 2 2.5, 3 0, 4 0/
    Ql(b) /1 0, 2 0.8217, 3 0, 4 0/
    H(g) /1 26.4, 3 6.6, 4 3.3/
    D(g) /1 17.6, 3 4.4, 4 2.2/
    xd_p(g) /1 0.005682, 3 0.022727, 4 0.045454/

Table Y(b,b)
                           1             2             3             4
     1       87.5000       75.0000       12.5000        0.0000
     2       75.0000       95.0000       20.0000        0.0000
     3       12.5000       20.0000       64.1000       33.3333
     4        0.0000        0.0000       33.3333       33.3333
;
Table theta(b,b)
                           1             2             3             4
     1       -1.5708        1.5708        1.5708        0.0000
     2        1.5708       -1.5708        1.5708        0.0000
     3        1.5708        1.5708       -1.5708        1.5708
     4        0.0000        0.0000        1.5708       -1.5708 ;
Table Y_f(b,b)
                           1             2             3             4
     1       87.5000       75.0000       12.5000        0.0000
     2       75.0000       95.0000       20.0000        0.0000
     3       12.5000       20.0000  1000064.1000       33.3333
     4        0.0000        0.0000       33.3333       33.3333
;
Table theta_f(b,b)
                           1             2             3             4
     1       -1.5708        1.5708        1.5708        0.0000
     2        1.5708       -1.5708        1.5708        0.0000
     3        1.5708        1.5708       -1.5708        1.5708
     4        0.0000        0.0000        1.5708       -1.5708
;
Table Y_pf(b,b)
                           1             2             3             4
     1       75.0000       75.0000        0.0000        0.0000
     2       75.0000       95.0000       20.0000        0.0000
     3        0.0000       20.0000       51.6000       33.3333
     4        0.0000        0.0000       33.3333       33.3333
;
Table theta_pf(b,b)
                           1             2             3             4
     1       -1.5708        1.5708        0.0000        0.0000
     2        1.5708       -1.5708        1.5708        0.0000
     3        0.0000        1.5708       -1.5708        1.5708
     4        0.0000        0.0000        1.5708       -1.5708
;
Variables
    z;
 Equations
    total_cost;
    total_cost .. z =e= 0;
"""
