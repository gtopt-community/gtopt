# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Readers of LEAP data tables, results exports, scenarios and slices.

Inputs (Excel through openpyxl, CSV through pandas; never hand-parsed):

* **Data tables** -- one row per branch x variable x scenario x region,
  values either in year columns (wide) or in ``Year``/``Value`` columns
  (long), or a LEAP ``Expression`` column.  Two header dialects are
  recognised by their column names:

  - LEAP's own Excel import/export layout: ``Branch`` (full path with
    ``\\``), ``Variable``, ``Scenario``, ``Region``, ``Scale``, ``Units``,
    ``Per...``, ``Expression`` and/or year columns;
  - the PELP "Datos LEAP" layout: ``Rama``, ``Rama 1`` ... ``Rama N``,
    ``Combustible``, ``Nombre``, ``Unidades``, ``Escenario``, ``Región``,
    year columns.

* **Results exports** -- see :mod:`leap2gtopt.results`.
* **Scenarios** -- a sheet/CSV with ``Scenario`` + ``Parent`` columns
  (``Escenario`` / ``Padre``).
* **Time slices** -- a sheet/CSV with ``Slice`` + ``Hours`` (or
  ``Fraction`` in % of the year) columns.

Every sheet of a workbook is classified by its header; sheets that match
nothing are skipped (and listed at debug level).
"""

from __future__ import annotations

import logging
import re
from collections.abc import Iterable, Sequence
from pathlib import Path
from typing import Any

from leap2gtopt.model import (
    ALL_SCENARIOS,
    BASE_SCENARIO,
    BASE_SCENARIOS,
    DataRecord,
    LeapData,
    TimeSlice,
    canonical_root,
    canonical_variable,
)
from leap2gtopt.results import as_number, as_year, is_results_sheet, parse_results_rows
from leap2gtopt.units import fold

__all__ = ["read_inputs", "read_rows", "read_table_file"]

logger = logging.getLogger(__name__)

HOURS_PER_YEAR = 8760.0

_COLUMNS: dict[str, tuple[str, ...]] = {
    "branch": ("branch", "rama", "branch path"),
    "fuel": ("fuel", "combustible"),
    "variable": ("variable", "nombre"),
    "unit": ("units", "unit", "unidades", "unidad"),
    "scale": ("scale", "escala"),
    "per": ("per...", "per", "por"),
    "scenario": ("scenario", "escenario"),
    "region": ("region", "region", "región"),
    "expression": ("expression", "expresion", "expresión"),
    "year": ("year", "año", "ano"),
    "value": ("value", "valor"),
    "parent": ("parent", "padre", "parent scenario"),
    "slice": ("slice", "time slice", "bloque", "name"),
    "hours": ("hours", "horas"),
    "fraction": ("fraction", "fraccion", "fracción", "% of year"),
}
_LEVEL = re.compile(r"^(?:rama|level|nivel|branch level)\s*(\d+)$")
_MAX_HEADER_SCAN = 15


def _column_key(cell: Any) -> tuple[str, int] | None:
    """Classify one header cell: (kind, level) or ``None``."""
    if cell is None:
        return None
    key = fold(str(cell))
    match = _LEVEL.match(key)
    if match:
        return ("level", int(match.group(1)))
    for kind, names in _COLUMNS.items():
        if key in {fold(n) for n in names}:
            return (kind, 0)
    return None


class _Header:
    """Column positions of one data-table header row."""

    def __init__(self, row: Sequence[Any]) -> None:
        self.cols: dict[str, int] = {}
        self.levels: list[tuple[int, int]] = []
        self.years: dict[int, int] = {}
        for i, cell in enumerate(row):
            year = as_year(cell)
            if year is not None:
                self.years[i] = year
                continue
            kind = _column_key(cell)
            if kind is None:
                continue
            if kind[0] == "level":
                self.levels.append((kind[1], i))
            elif kind[0] == "branch" and "branch" in self.cols:
                self.levels.append((0, i))
            else:
                self.cols.setdefault(kind[0], i)
        self.levels.sort()

    @property
    def is_data(self) -> bool:
        has_branch = "branch" in self.cols or bool(self.levels)
        has_values = (
            bool(self.years)
            or "expression" in self.cols
            or ("year" in self.cols and "value" in self.cols)
        )
        return has_branch and "variable" in self.cols and has_values

    @property
    def is_scenarios(self) -> bool:
        return "scenario" in self.cols and "parent" in self.cols

    @property
    def is_slices(self) -> bool:
        return "slice" in self.cols and (
            "hours" in self.cols or "fraction" in self.cols
        )


def _cell(row: Sequence[Any], idx: int | None) -> Any:
    if idx is None or idx >= len(row):
        return None
    value = row[idx]
    if isinstance(value, str):
        value = value.strip()
        return value or None
    return value


def _text(row: Sequence[Any], idx: int | None) -> str | None:
    value = _cell(row, idx)
    if value is None:
        return None
    if isinstance(value, float) and value.is_integer():
        value = int(value)
    return str(value)


def _scenario(label: str | None) -> str | None:
    """Scenario label -> ``None`` (every scenario) or the canonical name."""
    if label is None or fold(label) in ALL_SCENARIOS:
        return None
    if fold(label) in BASE_SCENARIOS:
        return BASE_SCENARIO
    return label


def _unit(row: Sequence[Any], hdr: _Header) -> str | None:
    unit = _text(row, hdr.cols.get("unit"))
    scale = _text(row, hdr.cols.get("scale"))
    per = _text(row, hdr.cols.get("per"))
    if unit is not None and fold(unit) in {"0", "#ref!", "none"}:
        unit = None
    if scale and unit and fold(scale) not in {"", "none", "-"}:
        unit = f"{scale} {unit}"
    if per and unit and fold(per) not in {"", "none", "-"}:
        unit = f"{unit}/{per}"
    return unit


def _split_cells(row: Sequence[Any], cells: Sequence[int]) -> list[str]:
    parts: list[str] = []
    for idx in cells:
        text = _text(row, idx)
        if text:
            parts.extend(p.strip() for p in text.split("\\") if p.strip())
    return parts


def _path(row: Sequence[Any], hdr: _Header) -> list[str]:
    """Branch path of a row.

    LEAP's export repeats the full ``Branch Path`` in ``Level 1..8``
    (either one is a prefix of the other: keep the longer); the PELP
    layout puts the root in ``Rama`` and the levels in ``Rama 1..N``
    (concatenate).  The fuel column, when present, is the last element.
    """
    branch = _split_cells(row, [hdr.cols["branch"]] if "branch" in hdr.cols else [])
    levels = _split_cells(row, [i for _, i in hdr.levels])
    if levels[: len(branch)] == branch:
        parts = levels
    elif branch[: len(levels)] == levels:
        parts = branch
    else:
        parts = branch + levels
    fuel = _text(row, hdr.cols.get("fuel"))
    if fuel:
        parts.append(fuel)
    return parts


def _data_records(
    rows: Iterable[Sequence[Any]], hdr: _Header, source: str, data: LeapData
) -> None:
    skipped: dict[str, int] = {}
    long_form: dict[tuple[Any, ...], DataRecord] = {}
    for row in rows:
        if not row or all(c is None for c in row):
            continue
        parts = _path(row, hdr)
        raw_var = _text(row, hdr.cols.get("variable"))
        if not parts or raw_var is None:
            continue
        root = canonical_root(parts[0])
        variable = canonical_variable(raw_var)
        if root is None or variable is None:
            what = f"root {parts[0]!r}" if root is None else f"variable {raw_var!r}"
            skipped[what] = skipped.get(what, 0) + 1
            continue
        rec = DataRecord(
            root=root,
            branch=tuple(parts[1:]),
            variable=variable,
            raw_variable=raw_var,
            unit=_unit(row, hdr),
            scenario=_scenario(_text(row, hdr.cols.get("scenario"))),
            region=_text(row, hdr.cols.get("region")),
            expression=_text(row, hdr.cols.get("expression")),
            source=source,
        )
        if "year" in hdr.cols and "value" in hdr.cols:
            year = as_year(_cell(row, hdr.cols["year"]))
            value = as_number(_cell(row, hdr.cols["value"]))
            if year is None or value is None:
                continue
            key = (
                rec.root,
                rec.branch,
                rec.variable,
                rec.unit,
                rec.scenario,
                rec.region,
            )
            held = long_form.setdefault(key, rec)
            held.values[year] = value
            continue
        for col, year in hdr.years.items():
            value = as_number(_cell(row, col))
            if value is not None:
                rec.values[year] = value
        if rec.values or rec.expression:
            data.records.append(rec)
    data.records.extend(long_form.values())
    for what, n in sorted(skipped.items()):
        logger.debug("%s: skipped %d rows with unknown %s", source, n, what)


def _scenario_rows(rows: Iterable[Sequence[Any]], hdr: _Header, data: LeapData) -> None:
    for row in rows:
        name = _text(row, hdr.cols["scenario"])
        if name is None or fold(name) in BASE_SCENARIOS:
            continue
        parent = _scenario(_text(row, hdr.cols["parent"]))
        data.scenario_parents[name] = parent


def _slice_rows(rows: Iterable[Sequence[Any]], hdr: _Header, data: LeapData) -> None:
    slices: list[TimeSlice] = []
    for row in rows:
        name = _text(row, hdr.cols["slice"])
        if name is None:
            continue
        if "hours" in hdr.cols:
            hours = as_number(_cell(row, hdr.cols["hours"]))
        else:
            frac = as_number(_cell(row, hdr.cols["fraction"]))
            hours = None if frac is None else frac / 100.0 * HOURS_PER_YEAR
        if hours is None or hours <= 0:
            raise ValueError(f"time slice {name!r}: hours must be > 0")
        slices.append(TimeSlice(name, hours))
    data.slices = slices


def read_rows(rows: Sequence[Sequence[Any]], source: str) -> LeapData:
    """Classify one sheet (rows of cell values) and read it."""
    data = LeapData()
    if is_results_sheet(rows):
        data.results.extend(parse_results_rows(rows, source))
        return data
    for i, row in enumerate(rows[:_MAX_HEADER_SCAN]):
        hdr = _Header(row)
        body = rows[i + 1 :]
        if hdr.is_data:
            _data_records(body, hdr, source, data)
            _warn_uncached(body, len(data.records), source)
            return data
        if hdr.is_scenarios:
            _scenario_rows(body, hdr, data)
            return data
        if hdr.is_slices:
            _slice_rows(body, hdr, data)
            return data
    logger.debug("%s: not a LEAP table, skipped", source)
    return data


def _warn_uncached(body: Sequence[Sequence[Any]], records: int, source: str) -> None:
    """Many rows but few records: formula cells saved without results."""
    filled = sum(1 for row in body if any(v is not None for v in row))
    if filled >= 20 and records < filled // 10:
        logger.warning(
            "%s: %d rows but only %d records with values: formula cells "
            "without cached results?  Recalculate and save the workbook "
            "(Excel, or soffice --headless --convert-to xlsx --outdir DIR FILE)",
            source,
            filled,
            records,
        )


def _xlsx_sheets(
    path: Path, sheets: Sequence[str] | None
) -> Iterable[tuple[str, list[Any]]]:
    import openpyxl  # pylint: disable=import-outside-toplevel

    wb = openpyxl.load_workbook(path, read_only=True, data_only=True)
    try:
        for ws in wb.worksheets:
            if sheets and ws.title not in sheets:
                continue
            yield ws.title, [list(r) for r in ws.iter_rows(values_only=True)]
    finally:
        wb.close()


def read_table_file(path: Path, sheets: Sequence[str] | None = None) -> LeapData:
    """Read one ``.xlsx`` / ``.xlsm`` / ``.csv`` file."""
    data = LeapData()
    suffix = path.suffix.lower()
    if suffix in {".xlsx", ".xlsm"}:
        for title, rows in _xlsx_sheets(path, sheets):
            data.extend(read_rows(rows, f"{path.name}[{title}]"))
    elif suffix == ".csv":
        import pandas as pd  # pylint: disable=import-outside-toplevel

        frame = pd.read_csv(path, header=None, dtype=object, keep_default_na=False)
        rows = [
            [None if (v is None or v == "") else v for v in rec]
            for rec in frame.itertuples(index=False, name=None)
        ]
        data.extend(read_rows(rows, path.name))
    else:
        raise ValueError(f"{path}: unsupported table format {suffix!r}")
    return data


def read_inputs(paths: Sequence[Path], sheets: Sequence[str] | None = None) -> LeapData:
    """Read files and directories (recursively; Office lock files skipped)."""
    data = LeapData()
    files: list[Path] = []
    for path in paths:
        if path.is_dir():
            files.extend(
                p
                for p in sorted(path.rglob("*"))
                if p.suffix.lower() in {".xlsx", ".xlsm", ".csv"}
                and not p.name.startswith("~$")
            )
        else:
            files.append(path)
    for path in files:
        part = read_table_file(path, sheets)
        logger.info(
            "%s: %d data records, %d result values",
            path.name,
            len(part.records),
            len(part.results),
        )
        data.extend(part)
    return data
