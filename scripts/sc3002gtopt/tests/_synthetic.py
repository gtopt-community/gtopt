# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic 3-bus pricing workbook + MATPOWER ``case300.m`` stand-in."""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

MPC_TEXT = """function mpc = case300
mpc.version = '2';
mpc.baseMVA = 100;
mpc.bus = [
  1 3 0 0 0 0 1 1.0 0 230 1 1.1 0.9;
  2 2 0 0 0 0 1 1.0 0 230 1 1.1 0.9;
  3 1 0 0 0 0 1 1.0 0 230 1 1.1 0.9;
];
mpc.gen = [
  1 100 0 100 -100 1.0 100 1 100 0;
  2 50 0 100 -100 1.0 100 1 100 0;
];
mpc.branch = [
  1 2 0.01 0.10 0 0 0 80 0 0 1 -360 360;
  2 3 0.02 0.20 0 0 0 80 1.02 0 1 -360 360;
  3 1 0.01 0.15 0 0 0 80 0 0 1 -360 360;
  1 3 0.01 0.05 0 0 0 80 0 0 0 -360 360;
];
mpc.gencost = [
  2 0 0 2 0.01 10 0;
  2 0 0 2 0.02 20 0;
];
"""


def _put(ws: Any, row: int, col: int, values: list[Any]) -> None:
    for k, value in enumerate(values):
        if value is not None:
            ws.cell(row=row, column=col + k, value=value)


def make_workbook(path: Path, *, include_series_comp: bool = False) -> Path:
    """Write a synthetic 3-bus ``300_case_results.xlsx`` stand-in."""
    import openpyxl  # noqa: PLC0415

    wb = openpyxl.Workbook()
    ws = wb.active
    ws.title = "summary"
    _put(ws, 4, 1, ["", "CP", "RT_G", "Transmission Revenue", "Total"])
    _put(ws, 5, 1, ["Arroyo", 1000.0, 800.0, 200.0, 0.0])
    _put(ws, 6, 1, ["Proposed", 990.0, 790.0, 200.0, 0.0])

    ws = wb.create_sheet("gen_dispatch")
    hdr = [
        "Gen",
        "bus",
        "Pmax",
        "Rupmax",
        "Rdnmax",
        "c_g",
        "q_g_up",
        "q_g_dn",
        "g",
        "r_gup",
        "r_gdn",
        "gk1",
        "gk2",
    ]
    _put(ws, 1, 1, hdr)
    _put(ws, 2, 1, [1, 1, 100, 50, 50, 20, 6, 6, 80, 10, 0, 0, 80])
    _put(ws, 3, 1, [2, 2, 100, 50, 50, 40, 12, 12, 50, 20, 5, 50, 0])

    ws = wb.create_sheet("dem_dispatch")
    hdr = [
        "bus",
        "D_max",
        "Rdupmax",
        "Rddnmax",
        "w",
        "q_dup",
        "q_ddn",
        "d",
        "r_dup",
        "rd_dn",
        "x1",
        "x2",
    ]
    _put(ws, 1, 1, hdr)
    _put(ws, 2, 1, [1, 80, 80, 80, 500, 50, 50, 80, 0, 0, 70, 80])
    _put(ws, 3, 1, [2, 50, 50, 50, 500, 50, 50, 50, 0, 0, 50, 50])
    _put(ws, 4, 1, [3, 20, 20, 20, 500, 50, 50, 0, 0, 0, 0, 0])

    ws = wb.create_sheet("flow_dispatch")
    _put(ws, 1, 1, ["line", "fbus", "tbus", "rateA", "f", "x2", "x3"])
    arcs = [
        (1, 1, 2, 80, 50),
        (2, 2, 3, 80, 20),
        (3, 3, 1, 80, -30),
        (None, 1, 2, 80, 50),
        (None, 2, 3, 80, 20),
        (None, 3, 1, 80, -30),
    ]
    if include_series_comp:
        arcs.append((None, 2, 1, 80, 0))
    for k, a in enumerate(arcs):
        _put(ws, 2 + k, 1, list(a))

    ws = wb.create_sheet("precos")
    _put(ws, 1, 1, ["barra", "p_e", "p_rgup", "p_rgdn", "p_s", "igual"])
    _put(ws, 2, 1, [1, 25.0, 6.0, 0.0, 6.0, False])
    _put(ws, 3, 1, [2, 40.0, 12.0, 0.0, 12.0, False])
    _put(ws, 4, 1, [3, 30.0, 0.0, 0.0, 0.0, True])
    wb.save(path)
    return path


def make_matpower(path: Path, *, include_series_comp: bool = False) -> Path:
    """Write the synthetic MATPOWER ``.m`` file.

    Reading it needs the ``matpower`` extra (pandapower reads ``.m``
    files through matpowercaseframes): the caller skips without it."""
    pytest.importorskip("matpowercaseframes")
    text = MPC_TEXT
    if include_series_comp:
        text = text.replace(
            "  1 3 0.01 0.05 0 0 0 80 0 0 0 -360 360;",
            "  1 3 0.01 0.05 0 0 0 80 0 0 0 -360 360;\n  2 1 0.01 -0.05 0 0 0 80 0 0 1 -360 360;",
        )
    path.write_text(text, encoding="utf-8")
    return path
