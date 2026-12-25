# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Extract Tables 1–6 from the CCUC system-data PDFs (``10.21227/1pp0-9032``).

Uses ``pdftotext -layout`` (poppler-utils) and parses the fixed-width
tables of either ``118_based_case_data.pdf`` (54 units, 186 lines, 91
loads + hourly percentage factors) or ``RTS_based_case_data.pdf``
(32 units, 38 lines, hourly system MW + nodal percentage shares).
"""

from __future__ import annotations

import re
import shutil
import subprocess
from dataclasses import dataclass, field
from pathlib import Path


class DatasetError(ValueError):
    """A malformed or incomplete CCUC PDF table extraction."""


@dataclass(frozen=True)
class UnitEcon:
    unit: int
    bus: int
    fixed_cost: float
    var_cost: float
    startup_cost: float
    shutdown_cost: float
    up_cost: float
    dn_cost: float


@dataclass(frozen=True)
class UnitTech:
    unit: int
    bus: int
    pmin: float
    pmax: float
    ramp_up: float
    ramp_dn: float
    su_ramp: float
    sd_ramp: float
    rup_max: float
    rdn_max: float


@dataclass(frozen=True)
class UnitInit:
    unit: int
    bus: int
    p0: float
    hours_off: int
    hours_on: int
    min_up: int
    min_dn: int


@dataclass(frozen=True)
class LineData:
    line: int
    bus_from: int
    bus_to: int
    r: float
    x: float
    fmax: float


@dataclass
class CcucData:
    """All tables of one CCUC system-data PDF."""

    system: str
    n_buses: int
    units_econ: list[UnitEcon] = field(default_factory=list)
    units_tech: list[UnitTech] = field(default_factory=list)
    units_init: list[UnitInit] = field(default_factory=list)
    lines: list[LineData] = field(default_factory=list)
    peak_loads: dict[int, float] = field(default_factory=dict)
    hourly_factors: list[float] = field(default_factory=list)
    system_demand_mw: list[float] = field(default_factory=list)
    load_shares_pct: dict[int, float] = field(default_factory=dict)
    source_sha256: str = ""

    @property
    def n_hours(self) -> int:
        return (
            len(self.hourly_factors)
            if self.hourly_factors
            else len(self.system_demand_mw)
        )

    def load_profile(self, bus: int) -> list[float]:
        """24 hourly MW values of the load at *bus*."""
        if self.hourly_factors:
            peak = self.peak_loads[bus]
            return [peak * f / 100.0 for f in self.hourly_factors]
        share = self.load_shares_pct[bus]
        return [mw * share / 100.0 for mw in self.system_demand_mw]

    @property
    def load_buses(self) -> list[int]:
        return (
            sorted(self.peak_loads) if self.peak_loads else sorted(self.load_shares_pct)
        )


def read_pdf(path: Path | str) -> CcucData:
    """Run ``pdftotext -layout`` on *path* and parse Tables 1–6."""
    import hashlib  # noqa: PLC0415

    p = Path(path)
    if not p.is_file():
        raise DatasetError(f"PDF not found: {p}")
    exe = shutil.which("pdftotext")
    if exe is None:
        raise DatasetError(
            "pdftotext (poppler-utils) is required to read the PDF tables"
        )
    proc = subprocess.run(  # noqa: S603 - argument list, no shell
        [exe, "-layout", str(p), "-"],
        check=False,
        capture_output=True,
    )
    if proc.returncode != 0:
        raise DatasetError(
            f"pdftotext failed on {p.name}: {proc.stderr.decode('utf-8', 'replace')}"
        )
    data = parse_pdf_text(proc.stdout.decode("utf-8", "replace"))
    data.source_sha256 = hashlib.sha256(p.read_bytes()).hexdigest()
    return data


_INT_RE = re.compile(r"^\s*(\d+)\s+(\d+)\s+(.*\S)\s*$")
_FLOAT = r"[-+]?\d+(?:\.\d+)?"


def _section(text: str, table_no: int, next_no: int | None) -> list[str]:
    start = re.search(rf"Table {table_no}:", text)
    if not start:
        raise DatasetError(f"Table {table_no} header not found in PDF text")
    tail = text[start.end() :]
    stops = [
        m
        for m in (
            re.search(rf"Table {next_no}:", tail) if next_no is not None else None,
            re.search(r"\n\s*\d+\s+(?:Transmission Line Data|Demand data)\b", tail),
        )
        if m is not None
    ]
    if next_no is not None and not stops:
        raise DatasetError(f"Table {next_no} header not found after Table {table_no}")
    end = min((m.start() for m in stops), default=len(tail))
    return tail[:end].splitlines()


def _is_noise(line: str) -> bool:
    s = line.strip()
    if not s or "Continued on next page" in s or re.match(r"^Table \d+ continued\.", s):
        return True
    toks = s.split()
    if not toks[0].isdigit():
        return True
    if len(toks) == 1:
        return True
    if re.match(r"^\d+\s+\d+\s*$", s):
        return True
    if "($)" in s or "(MW)" in s or "(p.u.)" in s or "(h)" in s or "(MW/h)" in s:
        return True
    return False


def _parse_unit_rows(lines: list[str], ncols: int, table_no: int) -> list[list[float]]:
    out: list[list[float]] = []
    for raw in lines:
        if _is_noise(raw):
            continue
        toks = raw.split()
        if len(toks) < ncols:
            raise DatasetError(f"Table {table_no}: short data row {raw.strip()!r}")
        try:
            vals = [float(t) for t in toks[:ncols]]
        except ValueError as exc:
            raise DatasetError(
                f"Table {table_no}: bad numeric row {raw.strip()!r}"
            ) from exc
        out.append(vals)
    return out


def _parse_dual_pairs(lines: list[str], table_no: int) -> list[tuple[int, int, float]]:
    """Tables 5/6 of the 118-bus PDF: two ``idx bus value`` groups per line."""
    out: list[tuple[int, int, float]] = []
    for raw in lines:
        if _is_noise(raw):
            continue
        toks = [t for t in raw.split() if t not in ("–", "-", "—")]
        if not toks:
            continue
        if len(toks) == 6 and toks[3].isdigit():
            groups = [(toks[0], toks[1], toks[2]), (toks[3], toks[4], toks[5])]
        elif len(toks) == 4 and toks[2].isdigit():
            groups = [(toks[0], "0", toks[1]), (toks[2], "0", toks[3])]
        elif len(toks) == 3:
            groups = [(toks[0], toks[1], toks[2])]
        elif len(toks) == 2:
            groups = [(toks[0], "0", toks[1])]
        else:
            raise DatasetError(f"Table {table_no}: unrecognised row {raw.strip()!r}")
        for a, b, c in groups:
            try:
                out.append((int(a), int(b), float(c)))
            except ValueError as exc:
                raise DatasetError(
                    f"Table {table_no}: bad numeric row {raw.strip()!r}"
                ) from exc
    return out


def parse_pdf_text(text: str) -> CcucData:
    """Parse the ``pdftotext -layout`` output of a CCUC system-data PDF."""
    is_118 = "118-bus system: Economic data" in text
    is_rts = "24-bus system: Economic data" in text
    if not (is_118 or is_rts):
        raise DatasetError(
            "unrecognised PDF: expected '118-bus system' or '24-bus system' tables"
        )
    system = "ieee118" if is_118 else "rts24"
    n_buses = 118 if is_118 else 24

    econ_rows = _parse_unit_rows(_section(text, 1, 2), 8, 1)
    tech_rows = _parse_unit_rows(_section(text, 2, 3), 10, 2)
    init_rows = _parse_unit_rows(_section(text, 3, 4), 7, 3)

    econ = [
        UnitEcon(int(r[0]), int(r[1]), r[2], r[3], r[4], r[5], r[6], r[7])
        for r in econ_rows
    ]
    tech = {
        int(r[0]): UnitTech(
            int(r[0]), int(r[1]), r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9]
        )
        for r in tech_rows
    }
    init = {
        int(r[0]): UnitInit(
            int(r[0]), int(r[1]), r[2], int(r[3]), int(r[4]), int(r[5]), int(r[6])
        )
        for r in init_rows
    }
    if not econ:
        raise DatasetError("Table 1: no generator rows parsed")
    for e in econ:
        t, i = tech.get(e.unit), init.get(e.unit)
        if t is None or i is None:
            raise DatasetError(f"unit {e.unit} missing from Table 2 or Table 3")
        if t.bus != e.bus or i.bus != e.bus:
            raise DatasetError(f"unit {e.unit} bus mismatch across Tables 1–3")

    line_rows = _parse_unit_rows(_section(text, 4, 5), 6, 4)
    lines = [
        LineData(int(r[0]), int(r[1]), int(r[2]), r[3], r[4], r[5]) for r in line_rows
    ]
    for ln in lines:
        if not (1 <= ln.bus_from <= n_buses and 1 <= ln.bus_to <= n_buses):
            raise DatasetError(f"line {ln.line} references bus outside 1..{n_buses}")
        if ln.x <= 0.0:
            raise DatasetError(f"line {ln.line} has non-positive reactance {ln.x}")

    t5 = _section(text, 5, 6)
    t6 = _section(text, 6, None)
    peak_loads: dict[int, float] = {}
    hourly_factors: list[float] = []
    system_mw: list[float] = []
    shares: dict[int, float] = {}
    if is_118:
        for _, bus, mw in _parse_dual_pairs(t5, 5):
            peak_loads[bus] = mw
        for hour, _, pct in _parse_dual_pairs(t6, 6):
            if not 1 <= hour <= 24:
                raise DatasetError(f"Table 6: hour {hour} outside 1..24")
            while len(hourly_factors) < hour:
                hourly_factors.append(0.0)
            hourly_factors[hour - 1] = pct
        if len(hourly_factors) != 24 or any(f <= 0 for f in hourly_factors):
            raise DatasetError("Table 6: incomplete 24-hour scaling factors")
    else:
        for period, _, mw in _parse_dual_pairs(t5, 5):
            if not 1 <= period <= 24:
                raise DatasetError(f"Table 5: period {period} outside 1..24")
            while len(system_mw) < period:
                system_mw.append(0.0)
            system_mw[period - 1] = mw
        if len(system_mw) != 24 or any(mw <= 0 for mw in system_mw):
            raise DatasetError("Table 5: incomplete 24-period system demand")
        for _, bus, pct in _parse_dual_pairs(t6, 6):
            shares[bus] = pct
        if not shares or abs(sum(shares.values()) - 100.0) > 0.5:
            raise DatasetError(
                f"Table 6: nodal shares sum to {sum(shares.values()):.2f}% (expected ~100%)"
            )

    return CcucData(
        system=system,
        n_buses=n_buses,
        units_econ=econ,
        units_tech=[tech[e.unit] for e in econ],
        units_init=[init[e.unit] for e in econ],
        lines=lines,
        peak_loads=peak_loads,
        hourly_factors=hourly_factors,
        system_demand_mw=system_mw,
        load_shares_pct=shares,
    )
