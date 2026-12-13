# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Reader of the DIgSILENT PowerFactory DGS exchange format (ASCII).

DGS is PowerFactory's documented, line-oriented export: one section per
object class, each introduced by a header row and followed by one row
per object::

    $$ElmTerm;FID(a:40);OP(a:1);loc_name(a:80);fold_id(p);uknom(r)
      11173;C;EST 52 110 kV;3702;110

* The header names the class (``$$ElmTerm``) and every column with its
  type in parentheses: ``a`` string (``a:40`` = width), ``p`` pointer
  (the ID of another object), ``i`` integer, ``r`` / ``d`` real.
* The first column is the object identifier, ``ID`` (DGS 5.x) or
  ``FID`` (DGS 6.x / 7.x, foreign ID, any string).  DGS 6/7 add an
  ``OP`` column (``C`` create, ``U`` update, ``D`` delete).
* Vector and matrix attributes take several columns named
  ``attr:SIZEROW``, ``attr:0``, ``attr:1``, ... (``attr:r:c`` for a
  matrix).
* Lines starting with ``*`` are comments (the export banner).
* Strings that contain ``;`` are quoted with ``"``.

The file is parsed with :mod:`csv` (``delimiter=';'``, ``quotechar='"'``):
no hand splitting.  Encodings: UTF-8 (with or without BOM) is tried
first, then Windows-1252, then Latin-1 (never fails).  Real values
written with a decimal comma (some locales) are accepted.

The reader keeps every attribute as the raw string; typed accessors on
:class:`DgsObject` convert on demand, so unknown classes and attributes
of newer PowerFactory versions pass through untouched.

Design informed by the DGS readers of VeraGrid (MPL-2.0,
``VeraGridEngine/IO/dgs/dgs_parser.py``) and of the DGS format
description in the PowerFactory manual; this module is an independent
implementation.
"""

from __future__ import annotations

import csv
import io
import logging
import math
import re
from collections import defaultdict
from collections.abc import Iterator
from dataclasses import dataclass, field
from pathlib import Path

from gtopt_shared.compressed_open import open_binary
from gtopt_shared.source_versions import SourceFormat

logger = logging.getLogger(__name__)

#: DGS versions (``$$General`` ``Version`` row) the converter supports.
SOURCE_FORMAT = SourceFormat(
    name="PowerFactory DGS",
    supported=("5.0", "6.0", "7.0"),
    tested=("5.0", "7.0"),
    default="7.0",
)

#: Encodings tried in order; Latin-1 decodes any byte string.
ENCODINGS = ("utf-8-sig", "cp1252", "latin-1")

#: Sections whose first column is not an object ID (data tables; the
#: ``General`` FIDs restart at 1 and may collide with object IDs).
UNINDEXED_CLASSES = frozenset({"General", "Matrix"})

_HEADER_RE = re.compile(r"^(?P<name>.+?)\((?P<type>[A-Za-z]+)(?::\d+)?\)\s*$")
_BANNER_RE = re.compile(r"^\*\s*(?P<key>[A-Za-z ()]+?):\s*(?P<val>.*)$")


@dataclass(frozen=True)
class DgsColumn:
    """One column of a class section: attribute name and DGS type."""

    name: str
    kind: str  # 'a' string, 'p' pointer, 'i' integer, 'r'/'d' real


def parse_header_cell(cell: str) -> DgsColumn:
    """Parse ``uknom(r)`` / ``loc_name(a:40)`` into a :class:`DgsColumn`.

    A cell without a type suffix is kept as a string column.
    """
    text = cell.strip()
    match = _HEADER_RE.match(text)
    if match is None:
        return DgsColumn(text, "a")
    return DgsColumn(match.group("name").strip(), match.group("type").lower()[0])


def to_float(text: str | None, default: float | None = None) -> float | None:
    """Parse a DGS real (``.`` or ``,`` decimal mark); ``default`` if blank."""
    if text is None:
        return default
    value = text.strip()
    if not value:
        return default
    if "," in value and "." not in value:
        value = value.replace(",", ".")
    try:
        number = float(value)
    except ValueError:
        return default
    if math.isnan(number):
        return default
    return number


@dataclass
class DgsObject:
    """One row of a class section (raw string attributes)."""

    cls: str
    oid: str
    attrs: dict[str, str]

    def has(self, name: str) -> bool:
        """True when the attribute column exists and the cell is not blank."""
        return bool(self.attrs.get(name, "").strip())

    def text(self, name: str, default: str = "") -> str:
        """String attribute (stripped)."""
        value = self.attrs.get(name)
        return default if value is None else value.strip()

    def real(self, name: str, default: float = 0.0) -> float:
        """Real attribute; ``default`` when missing, blank or not a number."""
        value = to_float(self.attrs.get(name))
        return default if value is None else value

    def opt_real(self, name: str) -> float | None:
        """Real attribute, ``None`` when missing or blank."""
        return to_float(self.attrs.get(name))

    def integer(self, name: str, default: int = 0) -> int:
        """Integer attribute (reals are truncated); ``default`` if blank."""
        value = to_float(self.attrs.get(name))
        return default if value is None else int(value)

    def ref(self, name: str) -> str | None:
        """Pointer attribute: the referenced object ID, ``None`` if blank."""
        value = self.text(name)
        return value or None

    def vector(self, name: str) -> list[str]:
        """Vector attribute ``name:0 .. name:(SIZEROW-1)`` as raw strings.

        Falls back to every consecutive ``name:<k>`` column present when
        the ``SIZEROW`` column is missing.
        """
        size_text = self.attrs.get(f"{name}:SIZEROW")
        if size_text is not None and size_text.strip():
            size = int(to_float(size_text, 0.0) or 0.0)
        else:
            size = 0
            while f"{name}:{size}" in self.attrs:
                size += 1
        return [self.text(f"{name}:{k}") for k in range(size)]

    def matrix_entry(self, name: str, row: int, col: int) -> float | None:
        """Entry ``name:row:col`` of a matrix attribute (``None`` if absent)."""
        return to_float(self.attrs.get(f"{name}:{row}:{col}"))

    @property
    def name(self) -> str:
        """``loc_name`` (the PowerFactory object name)."""
        return self.text("loc_name")

    @property
    def out_of_service(self) -> bool:
        """``outserv == 1``."""
        return self.integer("outserv", 0) == 1


@dataclass
class DgsFile:
    """A parsed DGS file: objects grouped by class and indexed by ID."""

    classes: dict[str, list[DgsObject]] = field(default_factory=dict)
    columns: dict[str, list[DgsColumn]] = field(default_factory=dict)
    by_id: dict[str, DgsObject] = field(default_factory=dict)
    banner: dict[str, str] = field(default_factory=dict)
    general: dict[str, str] = field(default_factory=dict)
    encoding: str = "utf-8"
    id_column: str = "ID"
    deleted_rows: int = 0
    duplicate_ids: int = 0

    @property
    def version(self) -> str | None:
        """DGS format version from the ``$$General`` section."""
        return self.general.get("Version")

    def objects(self, cls: str) -> list[DgsObject]:
        """Objects of class ``cls`` (empty list when absent)."""
        return self.classes.get(cls, [])

    def get(self, oid: str | None) -> DgsObject | None:
        """Object by ID (``None`` for a blank or dangling pointer)."""
        if not oid:
            return None
        return self.by_id.get(oid)

    def deref(self, obj: DgsObject, attr: str) -> DgsObject | None:
        """Follow pointer ``attr`` of ``obj``."""
        return self.get(obj.ref(attr))

    def class_of(self, oid: str | None) -> str | None:
        """Class of the object with ID ``oid``."""
        target = self.get(oid)
        return None if target is None else target.cls

    def iter_objects(self) -> Iterator[DgsObject]:
        """Every object, in file order per class."""
        for objs in self.classes.values():
            yield from objs

    def counts(self) -> dict[str, int]:
        """Number of objects per class."""
        return {cls: len(objs) for cls, objs in self.classes.items()}

    def ancestor(
        self, obj: DgsObject, cls: str, max_depth: int = 32
    ) -> DgsObject | None:
        """First ancestor of class ``cls`` along the ``fold_id`` chain."""
        cur: DgsObject | None = obj
        for _ in range(max_depth):
            if cur is None:
                return None
            cur = self.deref(cur, "fold_id")
            if cur is not None and cur.cls == cls:
                return cur
        return None


def decode_bytes(data: bytes) -> tuple[str, str]:
    """Decode a DGS byte string, trying :data:`ENCODINGS` in order.

    Returns ``(text, encoding)``.
    """
    for enc in ENCODINGS[:-1]:
        try:
            return data.decode(enc), enc
        except UnicodeDecodeError:
            continue
    return data.decode(ENCODINGS[-1]), ENCODINGS[-1]


def _parse_banner(line: str, banner: dict[str, str]) -> None:
    """Record ``* Key: value`` lines of the export banner."""
    match = _BANNER_RE.match(line.strip())
    if match is not None:
        banner.setdefault(match.group("key").strip(), match.group("val").strip())
        return
    text = line.strip("* \t")
    if text.startswith("DIgSILENT (R) DGS Export"):
        banner.setdefault("Export", text.rsplit(" ", 1)[-1])
    elif text.startswith("DIgSILENT (C) PowerFactory"):
        banner.setdefault("PowerFactory", text.rsplit(" ", 1)[-1])


def parse_dgs_text(text: str, encoding: str = "utf-8") -> DgsFile:
    """Parse the text of a DGS file into a :class:`DgsFile`."""
    dgs = DgsFile(encoding=encoding)
    sections: dict[str, list[DgsObject]] = defaultdict(list)
    cur_cls: str | None = None
    cur_cols: list[DgsColumn] = []
    for row in csv.reader(io.StringIO(text), delimiter=";", quotechar='"'):
        if not row or not "".join(row).strip():
            continue
        first = row[0].lstrip()
        if first.startswith("*"):
            _parse_banner(";".join(row), dgs.banner)
            continue
        if first.startswith("$$"):
            cur_cls = first[2:].strip()
            cur_cols = [parse_header_cell(c) for c in row[1:]]
            # Re-declared class sections append to the first one.
            dgs.columns.setdefault(cur_cls, cur_cols)
            sections.setdefault(cur_cls, [])
            continue
        if cur_cls is None or not cur_cols:
            continue
        cells = [c.strip() for c in row]
        attrs = {
            col.name: (cells[k] if k < len(cells) else "")
            for k, col in enumerate(cur_cols)
        }
        id_name = cur_cols[0].name
        oid = attrs.get(id_name, "")
        if attrs.get("OP", "").upper() == "D":
            dgs.deleted_rows += 1
            continue
        obj = DgsObject(cur_cls, oid, attrs)
        sections[cur_cls].append(obj)
        if cur_cls == "General":
            dgs.general[attrs.get("Descr", "")] = attrs.get("Val", "")
        if oid and cur_cls not in UNINDEXED_CLASSES:
            if oid in dgs.by_id:
                dgs.duplicate_ids += 1
            else:
                dgs.by_id[oid] = obj
        dgs.id_column = id_name
    dgs.classes = dict(sections)
    if dgs.duplicate_ids:
        logger.warning(
            "DGS: %d duplicate object IDs (first one kept)", dgs.duplicate_ids
        )
    return dgs


def read_dgs(path: Path) -> DgsFile:
    """Read a DGS file (optionally ``.xz`` / ``.gz`` / ... compressed)."""
    with open_binary(Path(path)) as fh:
        data = fh.read()
    text, enc = decode_bytes(data)
    dgs = parse_dgs_text(text, enc)
    if not dgs.classes:
        raise ValueError(f"{path}: no DGS class sections ($$<Class>;...) found")
    logger.info(
        "read %s: DGS %s (%s), %d classes, %d objects",
        path,
        dgs.version or "?",
        enc,
        len(dgs.classes),
        len(dgs.by_id),
    )
    return dgs
