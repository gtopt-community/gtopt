# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PowerWorld base-case reference tables and the DC power-flow check.

The workbook's base case is a lossless DC solution (|V| = 1.0 p.u. at
every bus, no MVAr, area losses 0 MW): the reference is the Pout bus
angles and branch MW.  :func:`dc_power_flow` solves ``B θ = P`` on the
record network with the Pout injections, an independent check of the
network data that does not use gtopt; :func:`compare_gtopt` checks a
gtopt run of the ``powerworld`` operating point against the same tables.
"""

from __future__ import annotations

import csv
import math
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np

from pwxlsx2gtopt._case import line_name, pout_branch_keys, pout_injections
from pwxlsx2gtopt._reader import PwLine, PwWorkbook

BUS_FILE = "powerworld_buses.csv"
FLOW_FILE = "powerworld_flows.csv"


@dataclass(frozen=True)
class Deviation:
    """Largest deviations from the PowerWorld base case."""

    angle_deg: float
    angle_bus: int
    flow_mw: float
    flow_line: str


def _pout_lines(book: PwWorkbook) -> list[PwLine]:
    keys = pout_branch_keys(book)
    return [
        ln
        for ln in book.lines
        if ln.closed
        and (min(ln.from_bus, ln.to_bus), max(ln.from_bus, ln.to_bus), ln.circuit)
        in keys
    ]


def pout_flow(book: PwWorkbook, ln: PwLine) -> float:
    """Pout MW of *ln* from its from-bus."""
    for to, ckt, mw in book.require_pout()[ln.from_bus].branches:
        if to == ln.to_bus and ckt == ln.circuit:
            return mw
    raise KeyError(line_name(ln))


def write_reference(book: PwWorkbook, out_dir: Path) -> tuple[Path, Path]:
    """Write the Pout angles / flows of the record buses and lines."""
    pout = book.require_pout()
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    bus_path, flow_path = out_dir / BUS_FILE, out_dir / FLOW_FILE
    with bus_path.open("w", encoding="utf-8", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["bus", "pw_name", "area", "vm_pu", "va_deg", "injection_mw"])
        inj = pout_injections(book)
        for n in sorted(book.bus_numbers()):
            pb = pout[n]
            w.writerow([n, pb.name, pb.area, pb.vm, pb.va_deg, round(inj[n], 4)])
    with flow_path.open("w", encoding="utf-8", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["line", "from_bus", "to_bus", "circuit", "p_mw"])
        for ln in _pout_lines(book):
            w.writerow(
                [line_name(ln), ln.from_bus, ln.to_bus, ln.circuit, pout_flow(book, ln)]
            )
    return bus_path, flow_path


def dc_power_flow(
    book: PwWorkbook, slack: int, s_base: float = 100.0
) -> tuple[dict[int, float], dict[str, float]]:
    """DC power flow of the Pout injections: ``(angle deg, line MW)``.

    The slack angle is the Pout one, so the result is directly comparable
    with the PowerWorld angles.
    """
    pout = book.require_pout()
    inj = pout_injections(book)
    buses = sorted(inj)
    idx = {b: i for i, b in enumerate(buses)}
    n = len(buses)
    bmat = np.zeros((n, n))
    lines = _pout_lines(book)
    for ln in lines:
        a, b, y = idx[ln.from_bus], idx[ln.to_bus], 1.0 / ln.x
        bmat[a, a] += y
        bmat[b, b] += y
        bmat[a, b] -= y
        bmat[b, a] -= y
    ref = idx[slack]
    keep = [i for i in range(n) if i != ref]
    p = np.array([inj[b] / s_base for b in buses])
    theta = np.zeros(n)
    theta[keep] = np.linalg.solve(bmat[np.ix_(keep, keep)], p[keep])
    theta += math.radians(pout[slack].va_deg)
    angles = {b: math.degrees(theta[idx[b]]) for b in buses}
    flows = {
        line_name(ln): (theta[idx[ln.from_bus]] - theta[idx[ln.to_bus]]) / ln.x * s_base
        for ln in lines
    }
    return angles, flows


def deviation(
    book: PwWorkbook, angles: dict[int, float], flows: dict[str, float]
) -> Deviation:
    """Largest |angle| and |flow| deviation from the Pout base case."""
    pout = book.require_pout()
    da = {b: abs(a - pout[b].va_deg) for b, a in angles.items()}
    ab = max(da, key=lambda b: da[b])
    by_name = {line_name(ln): ln for ln in _pout_lines(book)}
    df = {k: abs(v - pout_flow(book, by_name[k])) for k, v in flows.items()}
    fl = max(df, key=lambda k: df[k])
    return Deviation(da[ab], ab, df[fl], fl)


def _read_long(directory: Path, stem: str) -> dict[int, float]:
    """``uid -> value`` of ``<stem>.csv`` or a per-scene ``<stem>_s<k>.csv``."""
    hits = sorted(directory.glob(f"{stem}*.csv"))
    if not hits:
        raise FileNotFoundError(f"{directory}: no {stem}*.csv")
    out: dict[int, float] = {}
    with hits[0].open(encoding="utf-8", newline="") as fh:
        for row in csv.DictReader(fh):
            out[int(row["uid"])] = float(row["value"])
    return out


def compare_gtopt(
    book: PwWorkbook, case: dict[str, Any], output_dir: Path
) -> Deviation:
    """Deviation of a gtopt ``powerworld`` run from the Pout base case.

    Reads ``Bus/theta_sol*.csv`` [rad] and ``Line/flow_sol*.csv`` [MW]
    (the per-scene ``_s<k>`` files of a run, or plain goldens).
    """
    out = Path(output_dir)
    theta = _read_long(out / "Bus", "theta_sol")
    flow = _read_long(out / "Line", "flow_sol")
    bus_of = {b["uid"]: int(b["name"][1:]) for b in case["system"]["bus_array"]}
    angles = {bus_of[u]: math.degrees(v) for u, v in theta.items() if u in bus_of}
    names = {ln["uid"]: ln["name"] for ln in case["system"]["line_array"]}
    flows = {names[u]: v for u, v in flow.items() if u in names}
    return deviation(book, angles, flows)
