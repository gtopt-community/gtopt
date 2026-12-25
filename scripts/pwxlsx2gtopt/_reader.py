# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read a PowerWorld record-dump workbook (``*.xlsx``).

The workbook holds one sheet per PowerWorld record type, as exported by
the Simulator case-information displays:

* ``Bus Records``, ``Line Records``, ``Gen Records``, ``Load Records``,
  ``Area Records``: a title row (the record type), a header row, then
  one row per record;
* optionally ``Power Flows``: the "Pout" text report of the solved case,
  one line per cell (``BUS``, ``GENERATOR``, ``LOAD`` and ``TO`` lines).

Sheets are found by title (case-insensitive) and columns by their header
label, so the column order does not matter.  Values are returned raw
(MW, MVAr, p.u. on the system base, degrees); the gtopt mapping lives in
:mod:`pwxlsx2gtopt._case`.
"""

from __future__ import annotations

import logging
import re
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

logger = logging.getLogger(__name__)

#: Sheet title (lower case, single spaces) of each record type.
SHEETS: dict[str, str] = {
    "bus": "bus records",
    "line": "line records",
    "gen": "gen records",
    "load": "load records",
    "area": "area records",
    "pout": "power flows",
}


class WorkbookError(ValueError):
    """The workbook does not have the PowerWorld record layout."""


@dataclass(frozen=True)
class PwBus:
    """One ``Bus Records`` row (solved voltage of the base case)."""

    number: int
    name: str
    area: str
    nom_kv: float
    vm: float
    va_deg: float
    load_mw: float
    gen_mw: float


@dataclass(frozen=True)
class PwLine:
    """One ``Line Records`` row (impedances in p.u. on the system base)."""

    from_bus: int
    to_bus: int
    circuit: str
    closed: bool
    transformer: bool
    r: float
    x: float
    b: float
    lim_a: float


@dataclass(frozen=True)
class PwGen:
    """One ``Gen Records`` row."""

    bus: int
    gen_id: str
    label: str
    fuel: str
    area: str
    closed: bool
    gen_mw: float
    gen_mvar: float
    vset: float | None
    pmin: float
    pmax: float
    qmin: float | None
    qmax: float | None
    cost: float | None
    genfactor: float | None


@dataclass(frozen=True)
class PwLoad:
    """One ``Load Records`` row."""

    bus: int
    load_id: str
    closed: bool
    mw: float
    mvar: float


@dataclass(frozen=True)
class PwArea:
    """One ``Area Records`` row (base-case totals)."""

    number: int
    name: str
    gen_mw: float
    load_mw: float
    int_mw: float


@dataclass
class PoutBus:
    """One bus block of the "Pout" power-flow report."""

    number: int
    name: str
    nom_kv: float
    vm: float
    va_deg: float
    area: str
    gens: list[tuple[str, float]] = field(default_factory=list)
    loads: list[tuple[str, float]] = field(default_factory=list)
    #: ``(to bus, circuit, MW leaving this bus)``.
    branches: list[tuple[int, str, float]] = field(default_factory=list)

    @property
    def gen_mw(self) -> float:
        """Total generation at the bus [MW]."""
        return sum(mw for _, mw in self.gens)

    @property
    def load_mw(self) -> float:
        """Total load at the bus [MW]."""
        return sum(mw for _, mw in self.loads)


@dataclass
class PwWorkbook:
    """Every record of the workbook."""

    buses: list[PwBus]
    lines: list[PwLine]
    gens: list[PwGen]
    loads: list[PwLoad]
    areas: list[PwArea] = field(default_factory=list)
    pout: dict[int, PoutBus] | None = None
    source: str = ""

    def require_pout(self) -> dict[int, PoutBus]:
        """The Pout report; ``ValueError`` when the workbook has none."""
        if not self.pout:
            raise ValueError("the workbook has no 'Power Flows' (Pout) sheet")
        return self.pout

    def bus_numbers(self) -> set[int]:
        """Numbers of the buses of the record set."""
        return {b.number for b in self.buses}


# --------------------------------------------------------------------------
# cell helpers
# --------------------------------------------------------------------------


def _norm(text: Any) -> str:
    """Header / title key: lower case, single spaces, no padding."""
    return " ".join(str(text or "").split()).lower()


def _num(value: Any, default: float = 0.0) -> float:
    """A numeric cell (blank = *default*)."""
    if value is None or (isinstance(value, str) and not value.strip()):
        return default
    return float(value)


def _opt(value: Any) -> float | None:
    """A numeric cell, ``None`` when blank."""
    if value is None or (isinstance(value, str) and not value.strip()):
        return None
    return float(value)


def _int(value: Any) -> int:
    """An integer cell (bus numbers come as int or float)."""
    return int(round(float(value)))


def _text(value: Any) -> str:
    """A text cell; integers keep no ``.0``."""
    if value is None:
        return ""
    if isinstance(value, float) and value.is_integer():
        return str(int(value))
    return str(value).strip()


def _closed(value: Any) -> bool:
    """PowerWorld status: ``Closed`` (in service) or ``Open``."""
    return _norm(value) != "open"


class _Table:
    """The rows of one record sheet, addressed by header label."""

    def __init__(self, sheet: str, rows: Sequence[Sequence[Any]]) -> None:
        if len(rows) < 2:
            raise WorkbookError(f"sheet '{sheet}': no header row")
        self.sheet = sheet
        self.header: dict[str, int] = {}
        for i, label in enumerate(rows[1]):
            key = _norm(label)
            if key and key not in self.header:  # first of duplicates wins
                self.header[key] = i
        self.rows = [r for r in rows[2:] if any(c not in (None, "") for c in r)]

    def col(self, *labels: str, required: bool = True) -> int | None:
        """Index of the first header among *labels*."""
        for label in labels:
            idx = self.header.get(_norm(label))
            if idx is not None:
                return idx
        if required:
            raise WorkbookError(
                f"sheet '{self.sheet}': no column {labels[0]!r} "
                f"(columns: {', '.join(self.header)})"
            )
        return None

    @staticmethod
    def get(row: Sequence[Any], idx: int | None) -> Any:
        """Cell *idx* of *row* (``None`` for a missing column)."""
        if idx is None or idx >= len(row):
            return None
        return row[idx]


# --------------------------------------------------------------------------
# record sheets
# --------------------------------------------------------------------------


def parse_buses(t: _Table) -> list[PwBus]:
    """``Bus Records`` → :class:`PwBus`."""
    c_num, c_name = t.col("Number"), t.col("Name")
    c_area = t.col("Area Name", required=False)
    c_kv = t.col("Nom kV")
    c_vm = t.col("PU Volt", required=False)
    c_va = t.col("Angle (Deg)", "Angle", required=False)
    c_ld = t.col("Load MW", required=False)
    c_gen = t.col("Gen MW", required=False)
    g = t.get
    return [
        PwBus(
            number=_int(g(r, c_num)),
            name=_text(g(r, c_name)),
            area=_text(g(r, c_area)),
            nom_kv=_num(g(r, c_kv)),
            vm=_num(g(r, c_vm), 1.0),
            va_deg=_num(g(r, c_va)),
            load_mw=_num(g(r, c_ld)),
            gen_mw=_num(g(r, c_gen)),
        )
        for r in t.rows
    ]


def parse_lines(t: _Table) -> list[PwLine]:
    """``Line Records`` → :class:`PwLine`."""
    c_from, c_to = t.col("From Number"), t.col("To Number")
    c_ckt = t.col("Circuit", required=False)
    c_st = t.col("Status", required=False)
    c_xf = t.col("Xfrmr", required=False)
    c_r, c_x = t.col("R"), t.col("X")
    c_b = t.col("B", required=False)
    c_lim = t.col("Lim A MVA", required=False)
    g = t.get
    return [
        PwLine(
            from_bus=_int(g(r, c_from)),
            to_bus=_int(g(r, c_to)),
            circuit=_text(g(r, c_ckt)) or "1",
            closed=_closed(g(r, c_st)),
            transformer=_norm(g(r, c_xf)) in {"yes", "true", "1"},
            r=_num(g(r, c_r)),
            x=_num(g(r, c_x)),
            b=_num(g(r, c_b)),
            lim_a=_num(g(r, c_lim)),
        )
        for r in t.rows
    ]


def parse_gens(t: _Table) -> list[PwGen]:
    """``Gen Records`` → :class:`PwGen`."""
    c_bus = t.col("Number of Bus")
    c_id = t.col("ID", required=False)
    c_lab = t.col("Labels All", "Label", required=False)
    c_fuel = t.col("Fuel Type", required=False)
    c_area = t.col("Area Name of Gen", required=False)
    c_st = t.col("Status", required=False)
    c_mw, c_mvar = t.col("Gen MW"), t.col("Gen Mvar", required=False)
    c_vs = t.col("Set Volt", required=False)
    c_pmin, c_pmax = t.col("Min MW"), t.col("Max MW")
    c_qmin = t.col("Min Mvar", required=False)
    c_qmax = t.col("Max Mvar", required=False)
    c_cost = t.col("cost(€MWh)", "cost", "Cost $/MWh", required=False)
    c_gf = t.col("genfactor", required=False)
    g = t.get
    return [
        PwGen(
            bus=_int(g(r, c_bus)),
            gen_id=_text(g(r, c_id)) or "1",
            label=_text(g(r, c_lab)),
            fuel=_text(g(r, c_fuel)),
            area=_text(g(r, c_area)),
            closed=_closed(g(r, c_st)),
            gen_mw=_num(g(r, c_mw)),
            gen_mvar=_num(g(r, c_mvar)),
            vset=_opt(g(r, c_vs)),
            pmin=_num(g(r, c_pmin)),
            pmax=_num(g(r, c_pmax)),
            qmin=_opt(g(r, c_qmin)),
            qmax=_opt(g(r, c_qmax)),
            cost=_opt(g(r, c_cost)),
            genfactor=_opt(g(r, c_gf)),
        )
        for r in t.rows
    ]


def parse_loads(t: _Table) -> list[PwLoad]:
    """``Load Records`` → :class:`PwLoad`."""
    c_bus = t.col("Number of Bus")
    c_id = t.col("ID", required=False)
    c_st = t.col("Status", required=False)
    c_mw, c_mvar = t.col("MW"), t.col("Mvar", required=False)
    g = t.get
    return [
        PwLoad(
            bus=_int(g(r, c_bus)),
            load_id=_text(g(r, c_id)) or "1",
            closed=_closed(g(r, c_st)),
            mw=_num(g(r, c_mw)),
            mvar=_num(g(r, c_mvar)),
        )
        for r in t.rows
    ]


def parse_areas(t: _Table) -> list[PwArea]:
    """``Area Records`` → :class:`PwArea`."""
    c_num, c_name = t.col("Area Num"), t.col("Area Name")
    c_gen, c_load = t.col("Gen MW"), t.col("Load MW")
    c_int = t.col("Int MW", required=False)
    g = t.get
    return [
        PwArea(
            number=_int(g(r, c_num)),
            name=_text(g(r, c_name)),
            gen_mw=_num(g(r, c_gen)),
            load_mw=_num(g(r, c_load)),
            int_mw=_num(g(r, c_int)),
        )
        for r in t.rows
    ]


# --------------------------------------------------------------------------
# "Pout" power-flow text report
# --------------------------------------------------------------------------

_BUS_RE = re.compile(
    r"^BUS\s+(?P<num>\d+)\s+(?P<name>.+?)\s+(?P<kv>[-\d.]+)\s+MW\s+%\s+"
    r"(?P<vm>[-\d.]+)\s+(?P<va>[-\d.]+)\s+\d+\s+(?P<area>.+?)\s*$"
)
_TO_RE = re.compile(
    r"^TO\s+(?P<num>\d+)\s+(?P<name>.+?)\s+(?P<ckt>\S+)\s+(?P<mw>[-\d.]+)\s+"
    r"(?P<pct>-?\d+)(?:\s+\((?P<status>[A-Za-z]+)\))?\s*$"
)
_INJ_RE = re.compile(r"^(?P<kind>GENERATOR|LOAD)\s+(?P<id>\S+)\s+(?P<mw>[-\d.]+)")


def parse_pout(lines: Iterable[str]) -> dict[int, PoutBus]:
    """Parse the "Pout" bus-flow report into bus blocks.

    Lines that are not a ``BUS`` / ``GENERATOR`` / ``LOAD`` / ``TO``
    record (titles, blank separators) are skipped.  A record before the
    first ``BUS`` line, or a malformed ``BUS`` / ``TO`` line, is an error.
    """
    buses: dict[int, PoutBus] = {}
    cur: PoutBus | None = None
    for lineno, raw in enumerate(lines, start=1):
        text = raw.strip().strip('"').strip()
        head = text.split(" ", 1)[0]
        if head == "BUS":
            m = _BUS_RE.match(text)
            if m is None:
                raise WorkbookError(f"Pout line {lineno}: bad BUS line {text!r}")
            cur = PoutBus(
                number=int(m["num"]),
                name=m["name"],
                nom_kv=float(m["kv"]),
                vm=float(m["vm"]),
                va_deg=float(m["va"]),
                area=m["area"],
            )
            buses[cur.number] = cur
        elif head in ("GENERATOR", "LOAD", "TO"):
            if cur is None:
                raise WorkbookError(f"Pout line {lineno}: {head} before any BUS")
            if head == "TO":
                m = _TO_RE.match(text)
                if m is None:
                    raise WorkbookError(f"Pout line {lineno}: bad TO line {text!r}")
                if (m["status"] or "").upper() != "OPEN":
                    cur.branches.append((int(m["num"]), m["ckt"], float(m["mw"])))
            else:
                m = _INJ_RE.match(text)
                if m is None:
                    raise WorkbookError(f"Pout line {lineno}: bad {head} line")
                target = cur.gens if head == "GENERATOR" else cur.loads
                target.append((m["id"], float(m["mw"])))
    return buses


# --------------------------------------------------------------------------
# workbook
# --------------------------------------------------------------------------


def _sheet_rows(sheets: Mapping[str, Sequence[Sequence[Any]]], kind: str) -> Any:
    """Rows of the sheet of record type *kind* (``None`` when absent)."""
    want = SHEETS[kind]
    for title, rows in sheets.items():
        if _norm(title) == want:
            return rows
    return None


def from_sheets(
    sheets: Mapping[str, Sequence[Sequence[Any]]], source: str = ""
) -> PwWorkbook:
    """Build a :class:`PwWorkbook` from ``{sheet title: rows}``."""
    tables: dict[str, _Table] = {}
    for kind in ("bus", "line", "gen", "load", "area"):
        rows = _sheet_rows(sheets, kind)
        if rows is None:
            if kind == "area":
                continue
            raise WorkbookError(
                f"no '{SHEETS[kind]}' sheet (sheets: {', '.join(sheets)})"
            )
        tables[kind] = _Table(SHEETS[kind], rows)
    pout_rows = _sheet_rows(sheets, "pout")
    pout = None
    if pout_rows is not None:
        pout = parse_pout(_text(r[0]) if r else "" for r in pout_rows)
    return PwWorkbook(
        buses=parse_buses(tables["bus"]),
        lines=parse_lines(tables["line"]),
        gens=parse_gens(tables["gen"]),
        loads=parse_loads(tables["load"]),
        areas=parse_areas(tables["area"]) if "area" in tables else [],
        pout=pout,
        source=source,
    )


def read_workbook(path: Path) -> PwWorkbook:
    """Read every record sheet of the PowerWorld workbook at *path*."""
    # pylint: disable-next=import-outside-toplevel
    import openpyxl

    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared.compressed_open import open_binary

    with open_binary(Path(path)) as fh:
        wb = openpyxl.load_workbook(fh, read_only=True, data_only=True)
        try:
            sheets = {
                ws.title: [tuple(r) for r in ws.iter_rows(values_only=True)]
                for ws in wb.worksheets
            }
        finally:
            wb.close()
    book = from_sheets(sheets, source=Path(path).name)
    logger.info(
        "%s: %d buses, %d lines, %d generators, %d loads%s",
        Path(path).name,
        len(book.buses),
        len(book.lines),
        len(book.gens),
        len(book.loads),
        f", Pout report of {len(book.pout)} buses" if book.pout else "",
    )
    return book
