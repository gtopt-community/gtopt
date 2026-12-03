# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic stand-in of the Moradi-Sepahvand archive (tests only).

Same sheet names and layouts as the authors' three workbooks
(``24bus.xlsx``, ``33bus.xlsx``, ``All_Data_NL_2019.xlsx``); every number
is invented.  Used by ``test_bench_tsodso.py`` and the public-CLI e2e
case of ``opendss2gtopt-bench-tsodso``.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

import openpyxl


def _inc(names: list[str], rows: list[tuple[Any, str, str]]) -> list[list[Any]]:
    out: list[list[Any]] = [[None, *names]]
    for rid, a, b in rows:
        out.append([rid, *[1 if n == a else -1 if n == b else 0 for n in names]])
    out.append([None] * (len(names) + 1))  # blank row (as in the archive)
    return out


T_BUSES = [str(b) for b in range(1, 27)]
D_NODES = [f"d{n}" for n in range(1, 36)]


def t_sheets() -> dict[str, list[list[Any]]]:
    lines: list[list[Any]] = [[None, "BL", "Pmax", "inv_cost", "line_length "]]
    for lid in range(1, 6):
        lines.append([lid, 10.0 + lid, 100.0, 50.0, 50.0])
    loads: list[list[Any]] = [
        [None, "Pg_min", "Pg_max", "Pd", "RampRate", "Pwmax", "pwmin"]
    ]
    for b in T_BUSES:
        pg = 500.0 if b in ("1", "13") else 0.0
        pd = 12.0 if b in ("11", "12", "17", "22") else (100.0 if b == "3" else 0.0)
        loads.append([int(b), 0, pg, pd, 100, 0, 0])
    return {
        "A": _inc(T_BUSES, [(1, "1", "3"), (2, "3", "13")]),
        "K": _inc(T_BUSES, [(3, "1", "3"), (4, "25", "3"), (5, "13", "22")]),
        "All lines data": lines,
        "Load and Generation units data": loads,
        "Generators operation Cost": [
            [None, 1, 2, 3],
            [1, 20, 25, 30],
            [13, 30, 40, 50],
        ],
        "BES data": [
            ["Bus", None, "Type", "Pbes_max", "Ebesmax"],
            [6, ".", 1, 50, 300],
            [None, None, None, None, None],
        ],
    }


def d_sheets() -> dict[str, list[list[Any]]]:
    feeders: list[list[Any]] = [
        [None, "BL", "GL", "Pmax", "Qmax", "inv_cost", "line_length ", "YL"]
    ]
    for fid in (1, 2, "n1"):
        feeders.append([fid, 30.0, 15.0, 5, 3, 0.001, 0.05, 30.0])
    nodes: list[list[Any]] = [
        [None, "Pg_min", "Pg_max", "Qg_min", "Qg_max", "Pd", "qd", "Sd", "Pwmax"]
    ]
    for n in D_NODES:
        pd = {"d2": 0.6, "d3": 0.4}.get(n, 0.0)
        nodes.append([n, 0, 4 if n == "d1" else 0, 0, 0, pd, pd / 2, 0, 0])
    return {
        "Ad": _inc(D_NODES, [(1, "d1", "d2"), (2, "d2", "d3")]),
        "Kd": _inc(D_NODES, [("n1", "d1", "d34")]),
        "All Feeders data": feeders,
        "Node data": nodes,
        "Operation cost of TDG": [[None, 1, 2, 3], ["d3", 40, 45, 50]],
    }


HOURS = [(0.6, 0.5, 0.5), (0.9, 0.2, 0.5)]


def write_book(path: Path, sheets: dict[str, list[list[Any]]]) -> None:
    wb = openpyxl.Workbook()
    wb.remove(wb.active)
    for name, rows in sheets.items():
        ws = wb.create_sheet(name)
        for r in rows:
            ws.append(list(r))
    wb.save(path)


def write_archive(root: Path) -> Path:
    """Write the three synthetic workbooks into *root*; returns *root*."""
    root.mkdir(parents=True, exist_ok=True)
    write_book(root / "24bus.xlsx", t_sheets())
    write_book(root / "33bus.xlsx", d_sheets())
    rep: list[list[Any]] = [[None, "LF", "WF", "EVT", "duration"]]
    rep += [[i + 1, lf, wf, 0, rho] for i, (lf, wf, rho) in enumerate(HOURS)]
    write_book(root / "All_Data_NL_2019.xlsx", {"96_Rep.": rep, "Other": [[1]]})
    return root
