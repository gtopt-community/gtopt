# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Reading OSE2000 CSV tables.

OSE2000 tables are comma-separated, one header row, written by Excel on
Windows: Latin-1 (sometimes UTF-8), trailing empty columns, repeated or
empty header names, and ``*`` for "any" / "unchanged".  Column names are
matched without accents and case (``DemIndAñoIni`` == ``demindanoini``),
because the same table changes spelling between processes.

Month columns come in several spellings (``Abr``, ``ABR``, ``MesAbr`` or
``1``..``12``); they are always in hydrological-year order, April first.
Weekly columns are ``Sem01``..``Sem48`` or ``SemAbr01``..``SemMar04``
(four weeks per month).
"""

from __future__ import annotations

import csv
import io
import math
import re
import unicodedata
from functools import lru_cache
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path

__all__ = [
    "MONTHS",
    "OseTable",
    "flag",
    "fold",
    "num",
    "read_table",
]

#: Month abbreviations in hydrological-year order (April first).
MONTHS: tuple[str, ...] = (
    "abr",
    "may",
    "jun",
    "jul",
    "ago",
    "sep",
    "oct",
    "nov",
    "dic",
    "ene",
    "feb",
    "mar",
)

ANY = "*"

#: ``1,234`` / ``-1,234,567``: an English thousands grouping, not a
#: decimal comma (which OSE writes with one or two digits: ``0,75``).
_THOUSANDS_COMMA = re.compile(r"-?\d{1,3}(?:,\d{3})+")


@lru_cache(maxsize=65536)
def fold(text: str) -> str:
    """Accent-free, case-folded, space-trimmed form of a name."""
    norm = unicodedata.normalize("NFKD", text)
    return "".join(c for c in norm if not unicodedata.combining(c)).strip().casefold()


def num(value: str | None) -> float | None:
    """Float of a cell; ``None`` for empty, ``*``, text or non-finite values.

    Thousands separators are accepted: with both ``.``
    and ``,`` present the rightmost mark is the decimal one
    (``1.234,56`` -> ``1,234.56`` -> 1234.56); a lone ``,`` is a decimal
    comma unless it groups thousands (``1,234`` -> 1234); a lone ``.``
    keeps its plain ``float`` meaning.
    """
    if value is None:
        return None
    text = value.strip()
    if not text or text == ANY:
        return None
    if "," in text and "." in text:
        # The rightmost mark is the decimal separator; strip the other.
        if text.rfind(",") > text.rfind("."):
            text = text.replace(".", "").replace(",", ".")
        else:
            text = text.replace(",", "")
    elif "," in text:
        text = (
            text.replace(",", "")
            if _THOUSANDS_COMMA.fullmatch(text)
            else text.replace(",", ".")
        )
    try:
        out = float(text)
    except ValueError:
        return None
    return out if math.isfinite(out) else None


def flag(value: str | None, default: bool = False) -> bool:
    """OSE2000 boolean cell (``T`` / ``F``)."""
    if value is None:
        return default
    text = value.strip().upper()
    if text in ("T", "TRUE", "1", "S", "Y"):
        return True
    if text in ("F", "FALSE", "0", "N"):
        return False
    return default


def _decode(raw: bytes) -> str:
    """UTF-8 when it decodes, else Windows-1252, else Latin-1 (never fails).

    cp1252 decodes the Excel-Windows bytes 0x80-0x9F correctly (Latin-1
    maps them to the C1 control block); its five undefined bytes fall
    back to Latin-1.
    """
    try:
        return raw.decode("utf-8-sig")
    except UnicodeDecodeError:
        pass
    try:
        return raw.decode("cp1252")
    except UnicodeDecodeError:
        return raw.decode("latin-1")


@dataclass
class OseTable:
    """One OSE2000 CSV table: folded column names and rows of strings."""

    path: Path
    columns: list[str]
    rows: list[dict[str, str]] = field(default_factory=list)
    _layout: dict[str, list[str] | None] = field(default_factory=dict, repr=False)

    def has(self, *names: str) -> bool:
        """True when any of ``names`` is a column."""
        return any(fold(n) in self.columns for n in names)

    def month_columns(self) -> list[str] | None:
        """The 12 month columns in hydrological order, or ``None``."""
        if "month" not in self._layout:
            self._layout["month"] = self._month_columns()
        return self._layout["month"]

    def week_columns(self) -> list[str] | None:
        """The 48 week columns (4 per month, April first), or ``None``."""
        if "week" not in self._layout:
            self._layout["week"] = self._week_columns()
        return self._layout["week"]

    def _month_columns(self) -> list[str] | None:
        for pattern in ("{m}", "mes{m}"):
            cols = [pattern.format(m=m) for m in MONTHS]
            if all(c in self.columns for c in cols):
                return cols
        cols = [str(i) for i in range(1, 13)]
        if all(c in self.columns for c in cols):
            return cols
        return None

    def _week_columns(self) -> list[str] | None:
        cols = [f"sem{i:02d}" for i in range(1, 49)]
        if all(c in self.columns for c in cols):
            return cols
        cols = [f"sem{m}{w:02d}" for m in MONTHS for w in range(1, 5)]
        if all(c in self.columns for c in cols):
            return cols
        return None


def get(row: Mapping[str, str], *names: str, default: str = "") -> str:
    """First non-empty value among the (folded) column ``names``."""
    for name in names:
        value = row.get(fold(name))
        if value is not None and value.strip() != "":
            return value.strip()
    return default


def read_table(path: str | Path) -> OseTable:
    """Read one OSE2000 CSV table (any encoding, ragged rows)."""
    path = Path(path)
    text = _decode(path.read_bytes())
    reader = csv.reader(io.StringIO(text))
    try:
        header = next(reader)
    except StopIteration:
        return OseTable(path=path, columns=[])
    columns: list[str] = []
    seen: dict[str, int] = {}
    for i, raw in enumerate(header):
        name = fold(raw) or f"_col{i}"
        if name in seen:
            seen[name] += 1
            name = f"{name}#{seen[name]}"
        else:
            seen[name] = 0
        columns.append(name)
    rows: list[dict[str, str]] = []
    for cells in reader:
        if not any(c.strip() for c in cells):
            continue
        rows.append(
            {
                col: cells[i].strip() if i < len(cells) else ""
                for i, col in enumerate(columns)
            }
        )
    return OseTable(path=path, columns=columns, rows=rows)


def concat_rows(tables: Iterable[OseTable]) -> list[tuple[OseTable, dict[str, str]]]:
    """All rows of several tables, each with its table."""
    return [(t, r) for t in tables for r in t.rows]


def values(row: Mapping[str, str], cols: Sequence[str]) -> list[float | None]:
    """Numeric values of ``cols`` in ``row``."""
    return [num(row.get(c)) for c in cols]
