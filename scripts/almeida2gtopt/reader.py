# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Readers of the MATLAB-style text files of IEEE DataPort 8pp1-dq41.

Two file kinds:

* **System file** (``SSE2.txt``, ``SSP4.txt``, ``SUL7.txt``, ``SSE15.txt``,
  ``SSE23.txt``): scalars ``nh``, ``c_0``, ``c_1``, ``c_2``, ``pd``, the
  vector ``factors=[...]'`` and the plant table.  Two table layouts exist:

  - one table of 14 columns ``i vol_min vol_max v0 cv0 cv1 cq0 cq1 produt
    q_min q_max ifrom ito capacity`` (SSE2, SSP4, SUL7, SSE15);
  - two tables (SSE23): ``i vol_min vol_max produt q_max ifrom ito
    capacity`` and ``i cv0 cv1 cq0 cq1``; no ``v0`` (the reservoirs start
    full, as in every other file) and no ``q_min`` (0).

* **Inflow file** (``inflows_<SYS>.txt``): one row per month, one column per
  plant, natural inflows in m3/s; the first month is named in the header
  (``Period: from May/04 ...``).

The files are untrusted input: every value is parsed as a float, never
evaluated.  Known defects of the published files are repaired with a
warning, never silently:

* a decimal point lost in a number (``7 923303e-04`` in SSE23) is put back;
* ``nh`` disagreeing with the number of table rows (SSP4 declares 7 and
  lists 4) keeps the rows;
* ``q_max`` given in hm3/h (SSP4, SUL7, SSE15, SSE23; SSE2 uses m3/s) is
  detected from the generation capacity and converted to m3/s.
"""

from __future__ import annotations

import logging
import math
import re
import statistics
import unicodedata
from dataclasses import dataclass, field
from pathlib import Path

logger = logging.getLogger(__name__)

#: 1 m3/s during one hour = 0.0036 hm3.
HM3_PER_M3S_HOUR = 0.0036

#: Units of the ``q_max`` column accepted by :func:`read_system`.
QMAX_UNITS = ("auto", "m3s", "hm3h")

_MONTHS = {
    "jan": 1,
    "feb": 2,
    "fev": 2,
    "mar": 3,
    "apr": 4,
    "abr": 4,
    "may": 5,
    "mai": 5,
    "jun": 6,
    "jul": 7,
    "aug": 8,
    "ago": 8,
    "sep": 9,
    "set": 9,
    "oct": 10,
    "out": 10,
    "nov": 11,
    "dec": 12,
    "dez": 12,
}

_SCALAR_RE = re.compile(r"^\s*(nh|c_0|c_1|c_2|pd)\s*=\s*([-+0-9.eE]+)\s*;?")
_FACTORS_RE = re.compile(r"factors\s*=\s*\[([^\]]*)\]")
_LOST_POINT_RE = re.compile(r"^\d$")
_MANTISSA_EXP_RE = re.compile(r"^\d+[eE][-+]?\d+$")
_PAREN_NAME_RE = re.compile(r"\((\d{1,3})\)\s*([^,(%\n]+)")
_NAME_PAREN_RE = re.compile(r"([A-Za-z\u00c0-\u00ff][^,():%\n]*?)\s*\((\d{1,3})\)")
_DOT_NUM_RE = re.compile(r"(?<![\w.])(\d{1,3})\.?\s*(?=[A-Za-z\u00c0-\u00ff])")
_PERIOD_RE = re.compile(
    r"from\s+([A-Za-z]{3})[A-Za-z]*\.?\s*[/\-]\s*(\d{2,4})", re.IGNORECASE
)


class AlmeidaFormatError(ValueError):
    """The file does not follow the 8pp1-dq41 layout."""


@dataclass(frozen=True)
class Plant:
    """One hydro plant of a system file (volumes hm3, flows m3/s)."""

    index: int
    name: str
    vmin: float
    vmax: float
    v0: float
    cv0: float
    cv1: float
    cq0: float
    cq1: float
    produt: float
    qmin: float
    qmax: float
    downstream: int | None
    capacity: float

    @property
    def has_storage(self) -> bool:
        """``True`` when the reservoir volume can vary (vmax > vmin)."""
        return self.vmax - self.vmin > 1e-9 * max(1.0, abs(self.vmax))

    def head(self, volume: float, outflow: float) -> float:
        """Net head [m] = forebay(volume) - afterbay(turbined + spilled)."""
        return self.cv0 + self.cv1 * volume - self.cq0 - self.cq1 * outflow

    def production_factor(self, volume: float, outflow: float) -> float:
        """Generation per turbined flow [MW/(m3/s)], clamped at 0."""
        return max(0.0, self.produt * self.head(volume, outflow))


@dataclass(frozen=True)
class AlmeidaSystem:
    """A parsed system file."""

    name: str
    plants: tuple[Plant, ...]
    c0: float
    c1: float
    c2: float
    pd: float
    factors: tuple[float, ...]
    declared_nh: int | None = None
    qmax_unit: str = "m3s"
    notes: tuple[str, ...] = ()

    def plant(self, index: int) -> Plant:
        """The plant with cascade position *index*."""
        for p in self.plants:
            if p.index == index:
                return p
        raise KeyError(index)

    def upstream(self, index: int) -> list[int]:
        """Plants whose turbined and spilled water reaches *index* directly."""
        return [p.index for p in self.plants if p.downstream == index]


@dataclass(frozen=True)
class InflowHistory:
    """Monthly natural inflows [m3/s], one row per month."""

    rows: tuple[tuple[float, ...], ...]
    first_month: int | None = None
    first_year: int | None = None
    names: tuple[str, ...] = ()
    notes: tuple[str, ...] = field(default_factory=tuple)

    @property
    def num_plants(self) -> int:
        """Number of columns."""
        return len(self.rows[0]) if self.rows else 0

    def column(self, j: int) -> list[float]:
        """Series of plant column *j* (0-based)."""
        return [r[j] for r in self.rows]


def read_text(path: str | Path) -> str:
    """File text: UTF-8 when valid, else Latin-1 (the published encoding)."""
    raw = Path(path).read_bytes()
    try:
        return raw.decode("utf-8")
    except UnicodeDecodeError:
        return raw.decode("latin-1")


def _split_comment(line: str) -> tuple[str, str]:
    code, sep, comment = line.partition("%")
    return code, comment if sep else ""


def _repair_lost_point(tokens: list[str], expected: int, where: str) -> list[str]:
    """Join ``7 923303e-04`` -> ``7.923303e-04`` when one token too many."""
    if len(tokens) != expected + 1:
        return tokens
    for k in range(1, len(tokens) - 1):
        if _LOST_POINT_RE.match(tokens[k]) and _MANTISSA_EXP_RE.match(tokens[k + 1]):
            fixed = f"{tokens[k]}.{tokens[k + 1]}"
            logger.warning(
                "%s: number '%s %s' read as %s (decimal point missing in the file)",
                where,
                tokens[k],
                tokens[k + 1],
                fixed,
            )
            return [*tokens[:k], fixed, *tokens[k + 2 :]]
    return tokens


def _numeric_tokens(code: str, where: str = "") -> list[str] | None:
    """The tokens of a numeric row, ``None`` for a text line.  A ``nan`` /
    ``inf`` token is an error (it would reach the LP as a NaN bound or
    cost, or be skipped as text and shift every later row)."""
    text = code.replace("[", " ").replace("]", " ").replace(";", " ")
    tokens = text.split()
    if not tokens:
        return None
    values = []
    for t in tokens:
        try:
            values.append(float(t))
        except ValueError:
            return None
    bad = [t for t, v in zip(tokens, values, strict=True) if not math.isfinite(v)]
    if bad:
        raise AlmeidaFormatError(f"{where or 'row'}: non-finite number {bad[0]!r}")
    return tokens


def ascii_name(text: str) -> str:
    """Element-safe ASCII name: accents dropped, non-alphanumerics -> ``_``."""
    folded = unicodedata.normalize("NFKD", text)
    folded = "".join(c for c in folded if not unicodedata.combining(c))
    folded = folded.encode("ascii", "ignore").decode("ascii")
    token = re.sub(r"[^A-Za-z0-9]+", "_", folded).strip("_")
    return token


def _clean_label(text: str) -> str:
    return " ".join(text.replace("�", "").split()).strip(" .;:-")


def parse_plant_names(comment_text: str) -> dict[int, str]:
    """Plant names keyed by cascade position, from a header comment.

    Accepts ``(1) Nova Ponte, (2) Miranda``, ``Nova Ponte (1), Miranda (2)``
    and ``1.Furnas. 2. Mascanhas Moraes.``.
    """
    names: dict[int, str] = {}
    for num, label in _PAREN_NAME_RE.findall(comment_text):
        clean = _clean_label(label)
        if clean:
            names.setdefault(int(num), clean)
    if names:
        return names
    for label, num in _NAME_PAREN_RE.findall(comment_text):
        clean = _clean_label(label)
        if clean:
            names.setdefault(int(num), clean)
    if names:
        return names
    marks = list(_DOT_NUM_RE.finditer(comment_text))
    for k, m in enumerate(marks):
        end = marks[k + 1].start() if k + 1 < len(marks) else len(comment_text)
        clean = _clean_label(comment_text[m.end() : end])
        if clean:
            names.setdefault(int(m.group(1)), clean)
    return names


def _names_block(lines: list[str]) -> str:
    """Comment text from the 'hydro plants' line up to the plant table."""
    out: list[str] = []
    active = False
    for line in lines:
        _code, comment = _split_comment(line)
        low = comment.lower()
        if not active and "hydro plants" in low and "number" not in low:
            active = True
            out.append(comment.split(":", 1)[-1] if ":" in comment else comment)
            continue
        if active:
            if not comment or "hydro plant," in low or "---" in comment:
                break
            out.append(comment)
    return " ".join(out)


def _detect_qmax_unit(rows: list[dict[str, float]]) -> str:
    """``m3s`` or ``hm3h``: the unit whose q_max best explains the capacity."""
    score = {"m3s": [], "hm3h": []}  # type: dict[str, list[float]]
    for r in rows:
        head = r["cv0"] + r["cv1"] * r["vmax"] - r["cq0"]
        if head <= 0 or r["qmax"] <= 0 or r["capacity"] <= 0 or r["produt"] <= 0:
            continue
        for unit, q in (("m3s", r["qmax"]), ("hm3h", r["qmax"] / HM3_PER_M3S_HOUR)):
            score[unit].append(abs(math.log(r["produt"] * head * q / r["capacity"])))
    if not score["m3s"]:
        return "m3s"
    m3s = statistics.median(score["m3s"])
    hm3h = statistics.median(score["hm3h"])
    return "hm3h" if hm3h < m3s else "m3s"


def _table_rows(
    lines: list[str], where: str
) -> tuple[list[list[str]], list[list[str]]]:
    """Plant rows: (14-column or 8-column hydraulic rows, 5-column head rows)."""
    main: list[list[str]] = []
    heads: list[list[str]] = []
    for lineno, line in enumerate(lines, start=1):
        code, _comment = _split_comment(line)
        if "=" in code:
            continue
        raw = code.replace("[", " ").replace("]", " ").replace(";", " ").split()
        if not raw:
            continue
        loc = f"{where}:{lineno}"
        if len(raw) == 6:
            raw = _repair_lost_point(raw, 5, loc)
        tokens = _numeric_tokens(" ".join(raw), loc)
        if tokens is None:
            continue
        if not float(tokens[0]).is_integer():
            continue
        if len(tokens) in (14, 8):
            main.append(tokens)
        elif len(tokens) == 5:
            heads.append(tokens)
        else:
            raise AlmeidaFormatError(
                f"{loc}: plant row with {len(tokens)} numbers "
                "(expected 14, or 8 + 5 in the two-table layout)"
            )
    return main, heads


def _row_dict(
    tokens: list[str], heads: dict[int, list[str]], loc: str
) -> dict[str, float]:
    v = [float(t) for t in tokens]
    if len(v) == 14:
        keys = [
            "index",
            "vmin",
            "vmax",
            "v0",
            "cv0",
            "cv1",
            "cq0",
            "cq1",
            "produt",
            "qmin",
            "qmax",
            "ifrom",
            "ito",
            "capacity",
        ]
        return dict(zip(keys, v, strict=True))
    idx = int(v[0])
    head = heads.get(idx)
    if head is None:
        raise AlmeidaFormatError(f"{loc}: plant {idx} has no cv0/cv1/cq0/cq1 row")
    h = [float(t) for t in head]
    return {
        "index": v[0],
        "vmin": v[1],
        "vmax": v[2],
        "v0": v[2],
        "cv0": h[1],
        "cv1": h[2],
        "cq0": h[3],
        "cq1": h[4],
        "produt": v[3],
        "qmin": 0.0,
        "qmax": v[4],
        "ifrom": v[5],
        "ito": v[6],
        "capacity": v[7],
    }


def read_system(
    path: str | Path,
    *,
    qmax_unit: str = "auto",
    name: str | None = None,
) -> AlmeidaSystem:
    """Parse a system file (see the module docstring)."""
    if qmax_unit not in QMAX_UNITS:
        raise ValueError(f"qmax_unit must be one of {QMAX_UNITS}, not {qmax_unit!r}")
    path = Path(path)
    text = read_text(path)
    lines = text.splitlines()
    sysname = name or path.stem
    notes: list[str] = []

    scalars: dict[str, float] = {}
    for line in lines:
        code, _c = _split_comment(line)
        m = _SCALAR_RE.match(code)
        if m:
            scalars[m.group(1)] = float(m.group(2))
    for key in ("c_0", "c_1", "c_2", "pd"):
        if key not in scalars:
            raise AlmeidaFormatError(f"{path}: scalar '{key}' not found")
    code_only = "\n".join(_split_comment(line)[0] for line in lines)
    fm = _FACTORS_RE.search(code_only)
    if fm is None:
        raise AlmeidaFormatError(f"{path}: vector 'factors' not found")
    factor_tokens = _numeric_tokens(fm.group(1).replace(",", " "), f"{path}: factors")
    factors = tuple(float(t) for t in factor_tokens or ())
    if not factors:
        raise AlmeidaFormatError(f"{path}: empty 'factors'")

    main, head_rows = _table_rows(lines, str(path))
    if not main:
        raise AlmeidaFormatError(f"{path}: no plant table found")
    heads = {int(float(r[0])): r for r in head_rows}
    rows = [_row_dict(t, heads, str(path)) for t in main]
    if len(main[0]) == 8:
        notes.append("two-table layout: v0 = vol_max and q_min = 0 (not in the file)")

    unit = _detect_qmax_unit(rows) if qmax_unit == "auto" else qmax_unit
    if unit == "hm3h":
        notes.append("q_max read in hm3/h and converted to m3/s (x 1/0.0036)")
        logger.info("%s: q_max column is in hm3/h; converted to m3/s", sysname)

    declared = int(scalars["nh"]) if "nh" in scalars else None
    if declared is not None and declared != len(rows):
        msg = f"nh={declared} but the table lists {len(rows)} plants; the rows are used"
        notes.append(msg)
        logger.warning("%s: %s", sysname, msg)

    names = parse_plant_names(_names_block(lines))
    count = len(rows)
    plants: list[Plant] = []
    seen: set[str] = set()
    for r in rows:
        idx = int(r["index"])
        label = ascii_name(names.get(idx, "")) or f"H{idx}"
        if label in seen:
            label = f"{label}_{idx}"
        seen.add(label)
        ito = int(r["ito"])
        downstream = None if ito > count or ito == idx or ito <= 0 else ito
        qmax = r["qmax"] / HM3_PER_M3S_HOUR if unit == "hm3h" else r["qmax"]
        qmin = r["qmin"] / HM3_PER_M3S_HOUR if unit == "hm3h" else r["qmin"]
        plants.append(
            Plant(
                index=idx,
                name=label,
                vmin=r["vmin"],
                vmax=r["vmax"],
                v0=r["v0"],
                cv0=r["cv0"],
                cv1=r["cv1"],
                cq0=r["cq0"],
                cq1=r["cq1"],
                produt=r["produt"],
                qmin=qmin,
                qmax=qmax,
                downstream=downstream,
                capacity=r["capacity"],
            )
        )
    indices = [p.index for p in plants]
    if sorted(indices) != list(range(1, count + 1)):
        raise AlmeidaFormatError(
            f"{path}: plant positions {indices} are not 1..{count}"
        )
    for p in plants:
        if p.head(p.vmin, 0.0) <= 0.0:
            msg = f"plant {p.name}: net head at vol_min is {p.head(p.vmin, 0.0):.3g} m"
            notes.append(msg)
            logger.warning("%s: %s", sysname, msg)
        if p.cv1 < 0.0:
            msg = f"plant {p.name}: forebay slope cv1={p.cv1:g} m/hm3 is negative"
            notes.append(msg)
            logger.warning("%s: %s", sysname, msg)
    _check_acyclic(plants, sysname)
    return AlmeidaSystem(
        name=sysname,
        plants=tuple(plants),
        c0=scalars["c_0"],
        c1=scalars["c_1"],
        c2=scalars["c_2"],
        pd=scalars["pd"],
        factors=factors,
        declared_nh=declared,
        qmax_unit=unit,
        notes=tuple(notes),
    )


def _check_acyclic(plants: list[Plant], sysname: str) -> None:
    down = {p.index: p.downstream for p in plants}
    for start, first in down.items():
        seen = {start}
        cur = first
        while cur is not None:
            if cur in seen:
                raise AlmeidaFormatError(f"{sysname}: cascade loop through plant {cur}")
            seen.add(cur)
            cur = down.get(cur)


def parse_period(text: str) -> tuple[int | None, int | None]:
    """First (month, year) of ``Period: from May/04 ...``; ``(None, None)``."""
    m = _PERIOD_RE.search(text)
    if m is None:
        return None, None
    month = _MONTHS.get(m.group(1).lower())
    year = int(m.group(2))
    if year < 100:
        year += 2000
    return month, year


def read_inflows(path: str | Path) -> InflowHistory:
    """Parse an inflow file (rows of equal length; a short last row is dropped).

    Only the LAST row may have another column count (a truncated tail is
    dropped with a note): a malformed row in the middle would shift every
    later month, so it raises :class:`AlmeidaFormatError`.
    """
    path = Path(path)
    text = read_text(path)
    rows: list[tuple[float, ...]] = []
    comments: list[str] = []
    for lineno, line in enumerate(text.splitlines(), start=1):
        code, comment = _split_comment(line)
        if comment:
            comments.append(comment)
        tokens = _numeric_tokens(code, f"{path}:{lineno}")
        if tokens is None:
            continue
        rows.append(tuple(float(t) for t in tokens))
    if not rows:
        raise AlmeidaFormatError(f"{path}: no inflow rows")
    lengths = [len(r) for r in rows]
    width = max(set(lengths), key=lengths.count)
    notes: list[str] = []
    bad = [i for i, r in enumerate(rows) if len(r) != width]
    if any(i != len(rows) - 1 for i in bad):
        first = next(i for i in bad if i != len(rows) - 1)
        raise AlmeidaFormatError(
            f"{path}: inflow row {first + 1} has {len(rows[first])} columns, "
            f"expected {width}; dropping it would shift every later month"
        )
    kept = [r for r in rows if len(r) == width]
    if len(kept) != len(rows):
        msg = f"{len(rows) - len(kept)} row(s) with a column count != {width} dropped"
        notes.append(msg)
        logger.warning("%s: %s", path, msg)
    joined = "\n".join(comments)
    month, year = parse_period(joined)
    names = parse_plant_names(joined)
    ordered = tuple(ascii_name(names[k]) for k in sorted(names) if k <= width)
    return InflowHistory(
        rows=tuple(kept),
        first_month=month,
        first_year=year,
        names=ordered if len(ordered) == width else (),
        notes=tuple(notes),
    )
