# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Readers of the Jooshaki et al. reliability workbooks (IEEE DataPort).

Three layouts, detected from the sheet names and headers:

``tj2p`` (DataPort tj2p-6t88 and qhq1-gp87, IEEE TSG 2020 networks)
    ``Load Nodes`` (or ``Nodes``): Node, Average Load (MW), Number of
    Customers, and a note "Substation nodes: 21-24" in a far column;
    ``Branches``: [Branch No.,] From, to, Length (km), Repair Time (h),
    Switching Time (h), Failure rate [1/yr]; optional ``DG`` (ignored).
``79a7`` (DataPort 79a7-3x76, IEEE TSG 2021)
    ``Branches``: a title row, then Branch, Node 1, Node 2, Length (km),
    Failure rate (failure per year), Repair time (hours); ``Nodes``:
    Node, Average Demand (MW) [, peak], Number of Customer;
    ``Candidate Tie Lines``: Name, Node 1, Node 2.
``bphe`` (DataPort bphe-9e34, IEEE Access 2020 / 2023)
    ``Nodes``: Node, Demand (MW), No. of Customers; ``Lines``: Feeder
    Section, from, to, [index,] Feeder length (km), Failure Rate per km,
    Failure Rate per year (rows "Tie Line" are ties); ``Other``: label /
    value strings ("5 h", "26.7 k$"); ``Reward Penalty scheme``: the
    five-zone parameters of SAIDI and SAIFI (rates in k$).

The workbooks are untrusted input: they are opened read-only with cached
values (``data_only``), never evaluated, and every cell is type-checked.
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

LAYOUTS = ("tj2p", "79a7", "bphe")


class WorkbookError(ValueError):
    """The workbook does not match any supported layout."""


@dataclass
class Node:
    """A load point."""

    name: str
    load_mw: float
    customers: float


@dataclass
class Branch:
    """A feeder section or a tie line."""

    name: str
    bus_a: str
    bus_b: str
    length_km: float | None = None
    failure_rate_yr: float | None = None  # [1/yr], whole section
    repair_h: float | None = None
    switching_h: float | None = None
    tie: bool = False


@dataclass
class Network:
    """One reliability network as read from a workbook."""

    name: str
    layout: str
    nodes: list[Node] = field(default_factory=list)
    branches: list[Branch] = field(default_factory=list)
    substations: list[str] = field(default_factory=list)
    #: Objective weights of the workbook (``EENS``, ``SAIDI``, ``SAIFI``).
    weights: dict[str, float] = field(default_factory=dict)
    #: Five-zone scheme per index (``saidi`` / ``saifi``), rates in $.
    scheme: dict[str, dict[str, float]] = field(default_factory=dict)
    #: Global values of the ``Other`` sheet, in SI-like units (h, $).
    other: dict[str, float] = field(default_factory=dict)


def _norm(value: Any) -> str:
    return re.sub(r"\s+", " ", str(value)).strip().lower() if value else ""


def _num(value: Any) -> float | None:
    if isinstance(value, bool) or value is None:
        return None
    if isinstance(value, (int, float)):
        return float(value)
    return None


def _node_name(value: Any) -> str:
    """Node ids: integers become ``n<k>``; strings are kept."""
    if isinstance(value, float) and value.is_integer():
        value = int(value)
    if isinstance(value, int):
        return f"n{value}"
    text = str(value).strip()
    return f"n{text}" if text.isdigit() else text


def _rows(sheet: Any) -> list[list[Any]]:
    return [list(r) for r in sheet.iter_rows(values_only=True)]


def _find_header(rows: list[list[Any]], must: str) -> int:
    for i, row in enumerate(rows[:5]):
        if any(must in _norm(v) for v in row):
            return i
    raise WorkbookError(f"no header with {must!r}")


def _column(header: list[Any], *keys: str, required: bool = True) -> int | None:
    """First column whose header contains every key (normalised)."""
    for j, cell in enumerate(header):
        text = _norm(cell)
        if text and all(k in text for k in keys):
            return j
    if required:
        raise WorkbookError(f"no column {' '.join(keys)!r} in {header}")
    return None


def _exact_column(header: list[Any], key: str) -> int:
    """The column whose normalised header is exactly ``key``."""
    for j, cell in enumerate(header):
        if _norm(cell) == key:
            return j
    raise WorkbookError(f"no column {key!r} in {header}")


def _cell(row: list[Any], j: int | None) -> Any:
    return row[j] if j is not None and j < len(row) else None


def parse_ranges(text: str) -> list[int]:
    """``" 21-24"`` / ``"136"`` / ``"50-54, 60"`` -> node numbers."""
    out: list[int] = []
    for part in re.split(r"[,;]", text):
        m = re.fullmatch(r"\s*(\d+)\s*(?:-\s*(\d+))?\s*", part)
        if not m:
            continue
        lo = int(m.group(1))
        hi = int(m.group(2) or lo)
        out.extend(range(lo, hi + 1))
    return out


def _notes(rows: list[list[Any]]) -> dict[str, Any]:
    """Label / value notes beside the node table (``"Substation nodes"``)."""
    notes: dict[str, Any] = {}
    for row in rows:
        for j, cell in enumerate(row):
            if not isinstance(cell, str) or j < 3:
                continue
            label, sep, rest = cell.partition(":")
            key = _norm(label)
            if sep:
                notes[key] = rest
            elif j + 1 < len(row) and row[j + 1] is not None:
                notes[key] = row[j + 1]
    return notes


def _read_nodes(rows: list[list[Any]]) -> list[Node]:
    h = _find_header(rows, "node")
    header = rows[h]
    c_node = _column(header, "node")
    c_load = _column(header, "mw")
    c_cust = _column(header, "customer")
    nodes: list[Node] = []
    for row in rows[h + 1 :]:
        node = _cell(row, c_node)
        load = _num(_cell(row, c_load))
        if node is None or load is None:
            continue
        nodes.append(
            Node(
                name=_node_name(node),
                load_mw=load,
                customers=_num(_cell(row, c_cust)) or 0.0,
            )
        )
    return nodes


def _missing_substations(nodes: list[Node], branches: list[Branch]) -> list[str]:
    """Branch ends absent from the node table: the substations."""
    known = {n.name for n in nodes}
    subs: list[str] = []
    for b in branches:
        for bus in (b.bus_a, b.bus_b):
            if bus not in known and bus not in subs:
                subs.append(bus)
    return subs


def _read_tj2p(wb: Any, name: str) -> Network:
    node_sheet = wb["Load Nodes"] if "Load Nodes" in wb.sheetnames else wb["Nodes"]
    node_rows = _rows(node_sheet)
    net = Network(name=name, layout="tj2p", nodes=_read_nodes(node_rows))
    rows = _rows(wb["Branches"])
    h = _find_header(rows, "from")
    header = rows[h]
    c_no = _column(header, "branch", required=False)
    c_from = _column(header, "from")
    c_to = _exact_column(header, "to")
    c_len = _column(header, "length")
    c_rep = _column(header, "repair")
    c_sw = _column(header, "switching")
    c_rate = _column(header, "failure")
    for k, row in enumerate(rows[h + 1 :], start=1):
        a, b = _cell(row, c_from), _cell(row, c_to)
        if a is None or b is None:
            continue
        no = _cell(row, c_no)
        net.branches.append(
            Branch(
                name=f"l{int(no) if _num(no) is not None else k}",
                bus_a=_node_name(a),
                bus_b=_node_name(b),
                length_km=_num(_cell(row, c_len)),
                failure_rate_yr=_num(_cell(row, c_rate)),
                repair_h=_num(_cell(row, c_rep)),
                switching_h=_num(_cell(row, c_sw)),
            )
        )
    notes = _notes(node_rows)
    subs_note = next(
        (v for k, v in notes.items() if k.startswith("substation node")), None
    )
    if subs_note is not None:
        net.substations = [f"n{k}" for k in parse_ranges(str(subs_note))]
    else:
        net.substations = _missing_substations(net.nodes, net.branches)
    for index in ("eens", "saidi", "saifi"):
        w = _num(notes.get(f"weighting factor for {index}"))
        if w is not None:
            net.weights[index] = w
    return net


def _read_79a7(wb: Any, name: str) -> Network:
    # "Nodes" (37..145-node workbooks) or "Load Nodes" (230-node)
    node_sheet = wb["Load Nodes"] if "Load Nodes" in wb.sheetnames else wb["Nodes"]
    net = Network(name=name, layout="79a7", nodes=_read_nodes(_rows(node_sheet)))
    rows = _rows(wb["Branches"])
    h = _find_header(rows, "node 1")
    header = rows[h]
    c_name = _column(header, "branch")
    c_a = _column(header, "node 1")
    c_b = _column(header, "node 2")
    c_len = _column(header, "length")
    c_rate = _column(header, "failure")
    c_rep = _column(header, "repair")
    c_sw = _column(header, "switching", required=False)
    for row in rows[h + 1 :]:
        a, b = _cell(row, c_a), _cell(row, c_b)
        if a is None or b is None:
            continue
        label = _cell(row, c_name)
        # the 230-node workbook leaves the branch names empty: l<row>
        net.branches.append(
            Branch(
                name=str(label) if label is not None else f"l{len(net.branches) + 1}",
                bus_a=_node_name(a),
                bus_b=_node_name(b),
                length_km=_num(_cell(row, c_len)),
                failure_rate_yr=_num(_cell(row, c_rate)),
                repair_h=_num(_cell(row, c_rep)),
                switching_h=_num(_cell(row, c_sw)),
            )
        )
    if "Candidate Tie Lines" in wb.sheetnames:
        ties = _rows(wb["Candidate Tie Lines"])
        th = _find_header(ties, "node 1")
        # "Name" (37-node workbook) or "Tie Line" (85/137/145/230-node)
        c_n = _column(ties[th], "name", required=False)
        if c_n is None:
            c_n = _column(ties[th], "tie")
        c_ta = _column(ties[th], "node 1")
        c_tb = _column(ties[th], "node 2")
        for row in ties[th + 1 :]:
            a, b = _cell(row, c_ta), _cell(row, c_tb)
            if a is None or b is None:
                continue
            net.branches.append(
                Branch(
                    name=str(_cell(row, c_n)),
                    bus_a=_node_name(a),
                    bus_b=_node_name(b),
                    tie=True,
                )
            )
    net.substations = _missing_substations(net.nodes, net.branches)
    return net


_UNIT_FACTORS = {"h": 1.0, "k$": 1000.0, "k$/mwh": 1000.0, "$": 1.0, "years": 1.0}


def parse_quantity(value: Any) -> float | None:
    """``"5 h"`` -> 5.0, ``"26.7 k$"`` -> 26700.0, ``0.1`` -> 0.1."""
    num = _num(value)
    if num is not None:
        return num
    m = re.fullmatch(r"\s*([-+]?\d+(?:\.\d+)?)\s*(\S*)\s*", str(value or ""))
    if not m:
        return None
    unit = m.group(2).lower()
    if unit and unit not in _UNIT_FACTORS:
        return None
    return float(m.group(1)) * _UNIT_FACTORS.get(unit, 1.0)


_SCHEME_ROWS = {
    "incentive reward rate": "reward_rate",
    "incentive penalty rate": "penalty_rate",
    "penalty point": "penalty_point",
    "penalty cap point": "penalty_cap_point",
    "reward point": "reward_point",
    "reward cap point": "reward_cap_point",
}


def _read_bphe(wb: Any, name: str) -> Network:
    net = Network(name=name, layout="bphe", nodes=_read_nodes(_rows(wb["Nodes"])))
    rows = _rows(wb["Lines"])
    h = _find_header(rows, "from")
    header = rows[h]
    c_name = _column(header, "section")
    c_a = _column(header, "from")
    c_b = _exact_column(header, "to")
    c_len = _column(header, "length")
    c_rate = _column(header, "failure", "year)", required=False)
    for row in rows[h + 1 :]:
        a, b = _cell(row, c_a), _cell(row, c_b)
        if a is None or b is None:
            continue
        tie = any(_norm(v) == "tie line" for v in row)
        net.branches.append(
            Branch(
                name=str(_cell(row, c_name)),
                bus_a=_node_name(a),
                bus_b=_node_name(b),
                length_km=None if tie else _num(_cell(row, c_len)),
                failure_rate_yr=None if tie else _num(_cell(row, c_rate)),
                tie=tie,
            )
        )
    if "Other" in wb.sheetnames:
        for row in _rows(wb["Other"]):
            if len(row) >= 2 and isinstance(row[0], str):
                q = parse_quantity(row[1])
                if q is not None:
                    net.other[_norm(row[0])] = q
    repair = net.other.get("repair time")
    switching = net.other.get("manual switching time")
    for b in net.branches:
        if not b.tie:
            b.repair_h = repair
            b.switching_h = switching
    if "Reward Penalty scheme" in wb.sheetnames:
        srows = _rows(wb["Reward Penalty scheme"])
        sh = _find_header(srows, "saidi")
        c_saidi = _column(srows[sh], "saidi")
        c_saifi = _column(srows[sh], "saifi")
        for row in srows[sh + 1 :]:
            key = _SCHEME_ROWS.get(_norm(_cell(row, 0)).split(" (")[0])
            if key is None:
                continue
            factor = 1000.0 if "rate" in key else 1.0  # rates in k$
            for index, col in (("saidi", c_saidi), ("saifi", c_saifi)):
                v = _num(_cell(row, col))
                if v is not None:
                    net.scheme.setdefault(index, {})[key] = v * factor
    net.substations = _missing_substations(net.nodes, net.branches)
    return net


def detect_layout(sheetnames: list[str], branch_rows: list[list[Any]]) -> str:
    """The layout of a workbook from its sheet names and branch header."""
    if "Lines" in sheetnames:
        return "bphe"
    if "Branches" not in sheetnames:
        raise WorkbookError(f"no 'Branches' or 'Lines' sheet (sheets: {sheetnames})")
    if "Candidate Tie Lines" in sheetnames:
        return "79a7"
    head = [_norm(v) for row in branch_rows[:3] for v in row]
    if any("node 1" in v for v in head):
        return "79a7"
    return "tj2p"


def read_workbook(path: Path, layout: str = "auto") -> Network:
    """Read one workbook; ``layout`` ``auto`` detects it."""
    import openpyxl  # pylint: disable=import-outside-toplevel

    wb = openpyxl.load_workbook(path, read_only=True, data_only=True)
    try:
        if layout == "auto":
            branch_rows = _rows(wb["Branches"]) if "Branches" in wb.sheetnames else []
            layout = detect_layout(wb.sheetnames, branch_rows)
        if layout not in LAYOUTS:
            raise WorkbookError(f"unknown layout {layout!r}")
        name = re.sub(r"[^A-Za-z0-9]+", "_", path.stem).strip("_").lower()
        readers = {"tj2p": _read_tj2p, "79a7": _read_79a7, "bphe": _read_bphe}
        net = readers[layout](wb, name)
    except KeyError as exc:
        raise WorkbookError(f"{path.name}: missing sheet {exc}") from exc
    finally:
        wb.close()
    if not net.nodes or not net.branches:
        raise WorkbookError(f"{path.name}: no nodes or no branches read")
    return net
