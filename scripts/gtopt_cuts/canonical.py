# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Text cut payload: parse / write the CSV and compute the canonical hash.

Byte-compatible with ``source/cut_audit.cpp``.  Canonical payload
(``gtopt-cuts-payload/1``)::

    gtopt-cuts-payload/1\\n
    states\\t<state headers sorted bytewise, tab-joined>\\n
    <one line per cut, lines sorted bytewise>

each cut line ``phase\\tscene\\titeration\\trhs\\t<coef per sorted state>\\n``
with ``-`` for an absent integer, numbers as ``%.17g`` and ``-0`` as ``0``.
The cut reads ``alpha >= rhs + sum(coef * state)`` in physical units.
"""

from __future__ import annotations

import csv
import hashlib
import io
import math
from dataclasses import dataclass, field
from pathlib import Path

PAYLOAD_SPEC = "gtopt-cuts-payload/1"
DEFAULT_ATTRIBUTE = "efin"
_META = ("phase", "iteration", "scene", "rhs")


class CutFormatError(ValueError):
    """A cut CSV cannot be parsed."""


@dataclass
class CutRow:
    """One cut: ``alpha >= rhs + sum(coeffs[i] * state[i])``."""

    rhs: float
    coeffs: list[float]
    phase: int | None = None
    iteration: int | None = None
    scene: int | None = None


@dataclass
class CutTable:
    """A parsed text cut file."""

    states: list[str] = field(default_factory=list)
    rows: list[CutRow] = field(default_factory=list)
    has_phase: bool = False
    has_iteration: bool = False
    has_scene: bool = True


@dataclass(frozen=True)
class StateKey:
    """Semantic identity of a state column header ``Class:Name[:attr]``."""

    cls: str
    name: str
    attribute: str = DEFAULT_ATTRIBUTE

    def header(self) -> str:
        """Canonical header text."""
        if not self.cls:
            return self.name
        if self.attribute in ("", DEFAULT_ATTRIBUTE):
            return f"{self.cls}:{self.name}"
        return f"{self.cls}:{self.name}:{self.attribute}"


def parse_state_header(header: str) -> StateKey:
    """Split ``Class:Name[:attribute]`` (bare ``Name`` = unknown class)."""
    if ":" not in header:
        return StateKey("", header)
    cls, rest = header.split(":", 1)
    if ":" in rest:
        name, attr = rest.rsplit(":", 1)
        return StateKey(cls, name, attr)
    return StateKey(cls, rest)


def _parse_float(text: str, where: str) -> float:
    text = text.strip()
    if not text:
        # Same as the C++ reader: a blank number is never a silent 0.
        raise CutFormatError(f"{where}: empty number field")
    try:
        value = float(text)
    except ValueError as exc:
        raise CutFormatError(f"{where}: '{text}' is not a number") from exc
    if not math.isfinite(value):
        raise CutFormatError(f"{where}: '{text}' is not finite")
    return value


def _parse_int(text: str, where: str) -> int | None:
    text = text.strip()
    if not text:
        return None
    try:
        return int(text)
    except ValueError:
        value = _parse_float(text, where)
        if value != math.floor(value) or abs(value) > 2.0e9:
            raise CutFormatError(f"{where}: '{text}' is not an integer") from None
        return int(value)


def parse_cut_csv(text: str) -> CutTable:
    """Parse a cut CSV (leading ``[phase,][iteration,][scene,]rhs`` columns)."""
    text = text.removeprefix("﻿")
    reader = csv.reader(io.StringIO(text))
    header: list[str] | None = None
    meta: dict[str, int] = {}
    nmeta = 0
    table = CutTable(has_scene=False)
    for lineno, fields in enumerate(reader, start=1):
        fields = [f.strip() for f in fields]
        if not fields or all(not f for f in fields):
            continue
        if header is None:
            header = fields
            # A leading ``name`` column (cut identifier) is ignored, as
            # the C++ boundary-cut loader and cut audit do.
            first = 1 if header and header[0] == "name" else 0
            nmeta = first
            for i, name in enumerate(header[first:], start=first):
                if name in _META and name not in meta:
                    meta[name] = i
                    nmeta = i + 1
                else:
                    break
            if "rhs" not in meta:
                raise CutFormatError(
                    "cut CSV: the header must start with the metadata "
                    "columns [name,][phase,][iteration,][scene,]rhs"
                )
            table.has_phase = "phase" in meta
            table.has_iteration = "iteration" in meta
            table.has_scene = "scene" in meta
            states = header[nmeta:]
            for h in states:
                if not h or "\t" in h or "\n" in h:
                    raise CutFormatError(f"cut CSV: bad state column header '{h}'")
            if len(set(states)) != len(states):
                raise CutFormatError("cut CSV: duplicate state column")
            table.states = list(states)
            continue
        if len(fields) != len(header):
            raise CutFormatError(
                f"cut CSV line {lineno}: {len(fields)} fields, header has {len(header)}"
            )
        where = f"cut CSV line {lineno}"

        def get(name: str, row: list[str] = fields, at: str = where) -> int | None:
            return _parse_int(row[meta[name]], at) if name in meta else None

        table.rows.append(
            CutRow(
                phase=get("phase"),
                iteration=get("iteration"),
                scene=get("scene"),
                rhs=_parse_float(fields[meta["rhs"]], f"{where} rhs"),
                coeffs=[
                    _parse_float(fields[i], f"{where} column '{header[i]}'")
                    for i in range(nmeta, len(header))
                ],
            )
        )
    if header is None:
        raise CutFormatError("cut CSV: empty file")
    return table


def read_cut_csv(path: str | Path) -> CutTable:
    """Read and parse a cut CSV file."""
    return parse_cut_csv(Path(path).read_text(encoding="utf-8"))


def canonical_number(value: float) -> str:
    """``%.17g`` with ``-0`` normalised to ``0`` (same as the C++ side)."""
    if value == 0.0:
        return "0"
    return "%.17g" % value  # pylint: disable=consider-using-f-string


def _opt(value: int | None) -> str:
    return "-" if value is None else str(value)


def write_cut_csv(table: CutTable) -> str:
    """Serialize: ``[phase,][iteration,][scene,]rhs,<states>``, ``%.17g``."""
    cols: list[str] = []
    if table.has_phase:
        cols.append("phase")
    if table.has_iteration:
        cols.append("iteration")
    if table.has_scene:
        cols.append("scene")
    cols.append("rhs")
    cols.extend(table.states)

    def quote(col: str) -> str:
        if "," in col or '"' in col:
            return '"' + col.replace('"', '""') + '"'
        return col

    lines = [",".join(quote(c) for c in cols)]
    for row in table.rows:
        parts: list[str] = []
        for has, val in (
            (table.has_phase, row.phase),
            (table.has_iteration, row.iteration),
            (table.has_scene, row.scene),
        ):
            if has:
                parts.append("" if val is None else str(val))
        parts.append(canonical_number(row.rhs))
        parts.extend(canonical_number(c) for c in row.coeffs)
        lines.append(",".join(parts))
    return "\n".join(lines) + "\n"


def canonical_payload(table: CutTable) -> str:
    """The canonical payload text hashed by the manifest."""
    order = sorted(range(len(table.states)), key=lambda i: table.states[i].encode())
    out = [PAYLOAD_SPEC + "\n", "states"]
    for i in order:
        out.append("\t" + table.states[i])
    out.append("\n")
    lines: list[str] = []
    for row in table.rows:
        cells = [
            _opt(row.phase),
            _opt(row.scene),
            _opt(row.iteration),
            canonical_number(row.rhs),
        ]
        cells.extend(
            canonical_number(row.coeffs[i] if i < len(row.coeffs) else 0.0)
            for i in order
        )
        lines.append("\t".join(cells) + "\n")
    lines.sort(key=lambda s: s.encode())
    out.extend(lines)
    return "".join(out)


def payload_sha256(table: CutTable) -> str:
    """SHA-256 hex of :func:`canonical_payload`."""
    return hashlib.sha256(canonical_payload(table).encode("utf-8")).hexdigest()
