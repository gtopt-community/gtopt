# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read the DATA blocks of a GAMS model file (never its equations).

The jmrt-dh93 dataset ships its TSCOPF model as one ``.gms`` file whose
first part is data: scalars, one-dimensional parameters
(``name(set) /key value, .../``), wide ``Table name(row,col)`` blocks
(bus admittance matrices) and a few ``*key in [unit] = value`` comment
lines (simulation time, clearing time, fault bus).  This module reads
only those data blocks; the model equations are code, are not read, and
are re-implemented elsewhere (gtopt / gtopt-dynamics) from their
mathematical description.

Derived data (:class:`GamsData` methods):

* bus shunt susceptances: the diagonal of the bus matrix ``Y`` minus the
  sum of its off-diagonal terms (``B = |Y| sin θ``);
* the fault: the bus whose diagonal changes between ``Y`` and ``Y_f``;
* the post-fault outage: the bus pairs whose coupling changes between
  ``Y`` and ``Y_pf``.
"""

from __future__ import annotations

import math
import re
from dataclasses import dataclass, field
from pathlib import Path

#: Words that end a data block.
_KEYWORDS = re.compile(
    r"^\s*(scalars?|sets?|parameters?|table|variables?|positive|equations?|"
    r"model|solve|alias|free|binary|integer)\b",
    re.IGNORECASE,
)
_PARAM_RE = re.compile(
    r"^\s*(?P<name>\w+)\((?P<dom>[\w,]+)\)[^/]*/(?P<body>.*)/\s*;?\s*$"
)
_SCALAR_RE = re.compile(r"^\s*(?P<name>\w+)[^/]*/\s*(?P<value>[-+\d.eE]+)\s*/")
_COMMENT_RE = re.compile(
    r"^\*\s*(?P<key>[^=\[]+?)\s*(\[(?P<unit>[^\]]*)\])?\s*=\s*(?P<value>[-+\d.eE]+)\s*$"
)
_TABLE_RE = re.compile(
    r"^\s*Table\s+(?P<name>\w+)\((?P<row>\w+),(?P<col>\w+)\)", re.IGNORECASE
)


#: Smallest shunt [p.u.] above the four-decimal rounding noise of ``Y``.
SHUNT_TOL = 0.01


class GamsDataError(ValueError):
    """A data block the reader cannot parse."""


@dataclass
class GamsData:
    """Data blocks of a GAMS file."""

    scalars: dict[str, float] = field(default_factory=dict)
    params: dict[str, dict[str, float]] = field(default_factory=dict)
    tables: dict[str, dict[tuple[str, str], float]] = field(default_factory=dict)
    #: ``*key [unit] = value`` comment lines (key lower case).
    notes: dict[str, float] = field(default_factory=dict)

    def param(self, name: str) -> dict[str, float]:
        """One-dimensional parameter *name* (``{}`` when absent)."""
        return self.params.get(name, {})

    def susceptance(self, ymag: str, yang: str) -> dict[tuple[str, str], float]:
        """``B = |Y| sin θ`` of the magnitude / angle table pair."""
        mag, ang = self.tables.get(ymag, {}), self.tables.get(yang, {})
        return {k: v * math.sin(ang.get(k, 0.0)) for k, v in mag.items()}

    def shunts_pu(
        self, ymag: str = "Y", yang: str = "theta", tol: float = SHUNT_TOL
    ) -> dict[str, float]:
        """Shunt susceptance per bus [p.u., capacitive > 0] of a bus matrix.

        ``b_i = B_ii + Σ_{j≠i} B_ij``.  The tables carry four decimals, so
        the row sums hold rounding noise of a few 1e-4 p.u.: only shunts
        above *tol* are returned, rounded to 1e-3 p.u.
        """
        bmat = self.susceptance(ymag, yang)
        rowsum: dict[str, float] = {}
        for (i, _j), v in bmat.items():
            rowsum[i] = rowsum.get(i, 0.0) + v
        return {i: round(s, 3) for i, s in rowsum.items() if abs(s) > tol}

    def fault(self) -> tuple[str, float] | None:
        """``(bus, added susceptance [p.u.])`` of the fault matrix ``Y_f``."""
        pre = self.susceptance("Y", "theta")
        flt = self.susceptance("Y_f", "theta_f")
        if not flt:
            return None
        diffs = [
            (i, flt.get((i, j), 0.0) - pre.get((i, j), 0.0))
            for (i, j) in set(pre) | set(flt)
            if i == j and abs(flt.get((i, j), 0.0) - pre.get((i, j), 0.0)) > 1e-6
        ]
        if len(diffs) != 1:
            return None
        return diffs[0]

    def outage_pairs(self) -> list[tuple[str, str, float]]:
        """Bus pairs ``(i, j, lost B_ij)`` removed between ``Y`` and ``Y_pf``."""
        pre = self.susceptance("Y", "theta")
        post = self.susceptance("Y_pf", "theta_pf")
        if not post:
            return []
        out = []
        for i, j in sorted(set(pre) | set(post)):
            if i < j:
                d = pre.get((i, j), 0.0) - post.get((i, j), 0.0)
                if abs(d) > 1e-6:
                    out.append((i, j, d))
        return out


def _parse_pairs(body: str, name: str) -> dict[str, float]:
    """``key value, key value`` → dict."""
    out: dict[str, float] = {}
    for tok in body.split(","):
        tok = tok.strip()
        if not tok:
            continue
        parts = tok.split()
        if len(parts) != 2:
            raise GamsDataError(f"parameter {name}: bad item {tok!r}")
        out[parts[0]] = float(parts[1])
    return out


def _is_header(line: str) -> bool:
    """A table column-header line: indented, only labels, no row label."""
    return line[:1].isspace() and len(line) - len(line.lstrip()) >= 8


def parse_gams(text: str) -> GamsData:
    """Parse the data blocks of GAMS source *text*."""
    data = GamsData()
    lines = text.splitlines()
    i = 0
    block = ""
    while i < len(lines):
        line = lines[i]
        stripped = line.strip()
        if stripped.startswith("*"):
            m = _COMMENT_RE.match(stripped)
            if m:
                key = " ".join(m["key"].lower().split()).removesuffix(" in")
                data.notes[key] = float(m["value"])
            i += 1
            continue
        kw = _KEYWORDS.match(line)
        if kw:
            block = kw.group(1).lower()
        tm = _TABLE_RE.match(line)
        if tm:
            i = _parse_table(lines, i + 1, tm["name"], data)
            continue
        if block.startswith("scalar") and not kw:
            sm = _SCALAR_RE.match(line)
            if sm:
                data.scalars[sm["name"]] = float(sm["value"])
        elif block.startswith("parameter") and not kw:
            pm = _PARAM_RE.match(line)
            if pm and "," not in pm["dom"]:
                data.params[pm["name"]] = _parse_pairs(pm["body"], pm["name"])
        i += 1
    return data


def _parse_table(lines: list[str], i: int, name: str, data: GamsData) -> int:
    """Read the wide table *name* starting at line *i*; return the next line."""
    table: dict[tuple[str, str], float] = {}
    cols: list[str] | None = None
    while i < len(lines):
        line = lines[i]
        if _KEYWORDS.match(line) or _TABLE_RE.match(line):
            break
        stripped = line.strip().lstrip("+").strip()
        ends = stripped.endswith(";")
        stripped = stripped.rstrip(";").strip()
        if not stripped:
            i += 1
            if ends:
                break
            continue
        toks = stripped.split()
        if _is_header(line) and (cols is None or not _looks_numeric(toks[1:])):
            cols = toks
        else:
            if cols is None:
                raise GamsDataError(f"table {name}: data before a header")
            row, vals = toks[0], toks[1:]
            if len(vals) > len(cols):
                raise GamsDataError(f"table {name}: row {row} has too many values")
            for col, v in zip(cols, vals, strict=False):
                try:
                    fv = float(v)
                except ValueError as exc:
                    raise GamsDataError(
                        f"table {name}: row {row}: bad value {v!r}"
                    ) from exc
                if fv != 0.0:
                    table[(row, col)] = fv
        i += 1
        if ends:
            break
    data.tables[name] = table
    return i


def _looks_numeric(toks: list[str]) -> bool:
    """True when every token has a decimal point (table values)."""
    return bool(toks) and all("." in t for t in toks)


def read_gams(path: Path) -> GamsData:
    """Parse the data blocks of the GAMS file at *path*."""
    return parse_gams(Path(path).read_text(encoding="latin-1"))
