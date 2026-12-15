# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Writer of the DIgSILENT PowerFactory DGS exchange format (ASCII).

DGS ("Data Generation Standard") is PowerFactory's documented,
line-oriented import / export format: one section per object class,
introduced by a header row that names the class and every column with
its type, followed by one row per object::

    $$ElmTerm;FID(a:40);OP(a:1);loc_name(a:80);fold_id(p);uknom(r)
      3;C;Bus 1;1;230

* Column types: ``a`` string (``a:40`` = width), ``p`` pointer (the ID
  of another object), ``i`` integer, ``r`` real.
* The first column is the object identifier: ``ID`` in DGS 5.x,
  ``FID`` (foreign ID) followed by ``OP`` (``C`` = create) in DGS 6.x
  and 7.x.  The ``$$General`` table carries the format version.
* Lines starting with ``*`` are comments (the export banner).
* Cells containing ``;`` or ``"`` are quoted with ``"``.

The layout mirrors what PowerFactory 2024 writes (UTF-8 with BOM, CRLF,
``$$General`` first and the other classes in alphabetical order, rows
indented two spaces).  Every row goes through :mod:`csv`
(``delimiter=';'``, ``quotechar='"'``): no hand-made joining or quoting.
"""

from __future__ import annotations

import csv
import io
import math
from collections.abc import Iterable, Mapping
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, TextIO

#: DGS versions the writer can produce (``$$General`` ``Version`` value).
SUPPORTED_VERSIONS: tuple[str, ...] = ("5.0", "6.0", "7.0")
#: Default DGS version (PowerFactory 2021 and later).
DEFAULT_VERSION = "7.0"
#: Column types accepted in :class:`Column`.
COLUMN_KINDS = frozenset({"a", "p", "i", "r"})
#: Significant digits written for reals (PowerFactory stores doubles).
REAL_DIGITS = 12


def normalize_version(version: str | int | float) -> str:
    """``7`` / ``"7"`` / ``7.0`` -> ``"7.0"``; raise on an unknown version."""
    text = str(version).strip()
    if text.isdigit():
        text = f"{text}.0"
    if text not in SUPPORTED_VERSIONS:
        raise ValueError(
            f"unsupported DGS version {version!r}; use one of "
            f"{', '.join(SUPPORTED_VERSIONS)}"
        )
    return text


@dataclass(frozen=True)
class Column:
    """One attribute column: PowerFactory name, DGS type, string width."""

    name: str
    kind: str = "r"
    width: int | None = None

    def __post_init__(self) -> None:
        if self.kind not in COLUMN_KINDS:
            raise ValueError(f"column {self.name!r}: unknown DGS type {self.kind!r}")

    @property
    def header(self) -> str:
        """Header cell: ``uknom(r)``, ``loc_name(a:80)``, ``fold_id(p)``."""
        if self.kind == "a" and self.width:
            return f"{self.name}(a:{self.width})"
        return f"{self.name}({self.kind})"


def format_real(value: float) -> str:
    """A real in at most :data:`REAL_DIGITS` significant digits (no ``-0``)."""
    number = float(value)
    if not math.isfinite(number):
        raise ValueError(f"DGS cannot hold the non-finite real {value!r}")
    if number == 0.0:
        return "0"
    return f"{number:.{REAL_DIGITS}g}"


def format_cell(value: Any, kind: str) -> str:
    """Text of one cell; ``None`` is an empty cell (PowerFactory default)."""
    if value is None:
        return ""
    if kind == "r":
        return format_real(value)
    if kind == "i":
        return str(int(value))
    return str(value)


def _clean_comment(text: str) -> str:
    """Comment text that stays one unquoted cell (no ``;`` / ``"``)."""
    return " ".join(text.replace(";", ",").replace('"', "'").split())


@dataclass
class DgsTable:
    """Rows of one class: ``rows[k]`` maps column name -> value."""

    cls: str
    columns: list[Column]
    rows: list[tuple[str, dict[str, Any]]] = field(default_factory=list)

    def add(self, oid: str, attrs: Mapping[str, Any]) -> None:
        """Append object ``oid``; every attribute must be a declared column."""
        known = {c.name for c in self.columns}
        unknown = sorted(set(attrs) - known)
        if unknown:
            raise KeyError(f"{self.cls}: undeclared DGS attribute(s) {unknown}")
        self.rows.append((oid, dict(attrs)))


@dataclass
class DgsDocument:
    """An in-memory DGS file: class tables plus the export banner."""

    version: str = DEFAULT_VERSION
    banner: list[str] = field(default_factory=list)
    tables: dict[str, DgsTable] = field(default_factory=dict)

    def __post_init__(self) -> None:
        self.version = normalize_version(self.version)

    @property
    def id_columns(self) -> list[str]:
        """Header cells of the identifier columns of an object class."""
        if self.version == "5.0":
            return ["ID(a:40)"]
        return ["FID(a:40)", "OP(a:1)"]

    def table(self, cls: str, columns: Iterable[Column]) -> DgsTable:
        """Declare (or fetch) class ``cls`` with its attribute columns."""
        if cls == "General":
            raise ValueError("$$General is written by the document itself")
        if cls not in self.tables:
            self.tables[cls] = DgsTable(cls, list(columns))
        return self.tables[cls]

    def add(self, cls: str, oid: str | int, **attrs: Any) -> None:
        """Append object ``oid`` of class ``cls`` (declared with :meth:`table`)."""
        if cls not in self.tables:
            raise KeyError(f"DGS class {cls} not declared")
        self.tables[cls].add(str(oid), attrs)

    def counts(self) -> dict[str, int]:
        """Objects per class (classes without rows are not written)."""
        return {cls: len(t.rows) for cls, t in self.tables.items() if t.rows}

    # -- output -------------------------------------------------------------

    def _general_header(self) -> list[str]:
        width = 40 if self.version == "5.0" else 255
        first = "ID(a:40)" if self.version == "5.0" else "FID(a:40)"
        return ["$$General", first, "Descr(a:40)", f"Val(a:{width})"]

    def write(self, stream: TextIO) -> None:
        """Write the document to a text stream opened with ``newline=''``."""
        out = csv.writer(
            stream,
            delimiter=";",
            quotechar='"',
            quoting=csv.QUOTE_MINIMAL,
            lineterminator="\r\n",
        )
        rule = "*" * 80
        out.writerow([rule])
        out.writerow(["*"])
        for line in self.banner:
            out.writerow([f"* {_clean_comment(line)}"])
        out.writerow(["*"])
        out.writerow([rule])
        out.writerow([])
        out.writerow(self._general_header())
        out.writerow(["  1", "Version", self.version])
        out.writerow([])
        with_op = self.version != "5.0"
        for cls in sorted(self.tables):
            table = self.tables[cls]
            if not table.rows:
                continue
            out.writerow(
                [f"$${cls}", *self.id_columns, *(c.header for c in table.columns)]
            )
            for oid, attrs in table.rows:
                cells = [f"  {oid}"]
                if with_op:
                    cells.append("C")
                cells.extend(
                    format_cell(attrs.get(c.name), c.kind) for c in table.columns
                )
                out.writerow(cells)
            out.writerow([])

    def to_text(self) -> str:
        """The document as a string (no BOM)."""
        buf = io.StringIO(newline="")
        self.write(buf)
        return buf.getvalue()

    def save(self, path: str | Path, encoding: str = "utf-8-sig") -> Path:
        """Write the document to ``path`` (UTF-8 with BOM by default)."""
        target = Path(path)
        target.parent.mkdir(parents=True, exist_ok=True)
        with target.open("w", encoding=encoding, newline="") as fh:
            self.write(fh)
        return target
