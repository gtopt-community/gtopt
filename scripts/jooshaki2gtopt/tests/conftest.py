# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic 5-node workbooks, one per layout, written with openpyxl.

Every fixture is the same network: substation S feeds 1-2-3 and 4, the
tie 3-4 closes the loop.  Loads 1, 2, 3, 4 MW; customers 10, 20, 30, 40;
1 km sections with 0.1 failures/(km·yr) (section 1-2: 2 km), repair
4 h, switching 1 h.
"""

from __future__ import annotations

from pathlib import Path

import openpyxl
import pytest

from jooshaki2gtopt.tests._synthetic import NODES, SECTIONS, write_tj2p


def _save(wb: openpyxl.Workbook, path: Path) -> Path:
    wb.save(path)
    return path


@pytest.fixture
def tj2p_xlsx(tmp_path: Path) -> Path:
    """TSG 2020 layout (qhq1-gp87 flavour: with ``Branch No.``)."""
    return write_tj2p(tmp_path / "5-Node.xlsx")


@pytest.fixture
def tj2p_plain_xlsx(tmp_path: Path) -> Path:
    """TSG 2020 layout (tj2p-6t88 flavour: no ``Branch No.``, ``Nodes``)."""
    wb = openpyxl.Workbook()
    ws = wb.active
    assert ws is not None
    ws.title = "Nodes"
    ws.append(["Node", "Average Load (MW)", "Number of Customers"])
    for row in NODES:
        ws.append(list(row))
    ws["J8"] = "Substation node: 5"
    br = wb.create_sheet("Branches")
    br.append(
        [
            "From",
            "to ",
            "Length (km)",
            "Repair Time (h)",
            "Switching Time (h)",
            "Failure rate",
        ]
    )
    for _, a, b, length in SECTIONS:
        br.append([a, b, length, 4.0, 1.0, 0.1 * length])
    return _save(wb, tmp_path / "plain.xlsx")


@pytest.fixture
def x79a7_xlsx(tmp_path: Path) -> Path:
    """TSG 2021 layout (79a7-3x76): string node names, no switching time."""
    wb = openpyxl.Workbook()
    ws = wb.active
    assert ws is not None
    ws.title = "Branches"
    ws.append(["Branches"])
    ws.append(
        [
            "Branch",
            "Node 1",
            "Node 2",
            "Length (km)",
            "Failure rate (failure per year)",
            "Repair time (hours)",
        ]
    )
    for no, a, b, length in SECTIONS:
        ws.append([f"l{no}", f"n{a}", f"n{b}", length, 0.1 * length, 4.0])
    ties = wb.create_sheet("Candidate Tie Lines")
    ties.append(["Name", "Node 1", "Node 2"])
    ties.append(["r1", "n3", "n4"])
    ties.append([None, None, None])
    nodes = wb.create_sheet("Nodes")
    nodes.append(["Node", "Average Demand (MW)", "Number of Customer "])
    for n, p, c in NODES:
        nodes.append([f"n{n}", p, c])
    return _save(wb, tmp_path / "5 Node Network.xlsx")


@pytest.fixture
def bphe_xlsx(tmp_path: Path) -> Path:
    """Access 2020 / 2023 layout (bphe-9e34): ``Substation`` node, ties."""
    wb = openpyxl.Workbook()
    ws = wb.active
    assert ws is not None
    ws.title = "Nodes"
    ws.append(["Node", "Demand (MW)", "No. of Customers"])
    for n, p, c in NODES:
        ws.append([f"n{n}", p, c])
    lines = wb.create_sheet("Lines")
    lines.append(
        [
            "Feeder Section",
            "from",
            "to",
            "Feeder length (km)",
            "Failure Rate (failure/year/km) ",
            "Failure Rate (failure/year) ",
        ]
    )
    for no, a, b, length in SECTIONS:
        a_name = "Substation" if a == 5 else f"n{a}"
        lines.append([f"l{no}", a_name, f"n{b}", length, 0.1, 0.1 * length])
    lines.append(["r1", "n3", "n4", "Tie Line"])
    other = wb.create_sheet("Other")
    other.append([])
    other.append(["Repair time", "4 h"])
    other.append(["Manual Switching Time", "1 h"])
    other.append(["FCB Inv Cost", "26.7 k$"])
    other.append(
        ["Revenue for delivering one unit of energy to the customers", "0.120 k$/MWh"]
    )
    other.append(["Interest rate", 0.03])
    other.append(["load growth time T", "20 years"])
    other.append(["Odd", "x y"])
    rp = wb.create_sheet("Reward Penalty scheme")
    rp.append([None, "SAIDI (h/cust/year)", "SAIFI (int./cust./year)"])
    rp.append(["Incentive reward rate (k$)", 30, 60])
    rp.append(["Incentive penalty rate (k$)", 50, 70])
    rp.append(["Penalty point", 0.5, 0.2])
    rp.append(["penalty cap point", 0.9, 0.4])
    rp.append(["Reward point", 0.45, 0.17])
    rp.append(["Reward cap point", 0.05, 0.07])
    rp.append(["Something else", 1, 1])
    return _save(wb, tmp_path / "RBTS-5.xlsx")
