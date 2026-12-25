# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Parsers of Infotécnica free-text values and technical sheets (fichas).

Every value of a ficha is free text typed by the owner: decimal commas or
points (``"0,0349"``, ``"13.8"``), units inside the text (``"75.9kV"``,
``"1935 A"``), placeholders (``"NO APLICA"``, ``"Sin información"``,
``"En anexo"``), ranges (``"69±8x1,65%"``) and dates in several formats.
Each row also carries a certification status (``Validado``,
``Rechazado``, ``Sin Revisar``, ``En Uso``), kept next to the parsed value
so the converter's policy (use / skip / fall back to typical values) can
be applied and counted.
"""

from __future__ import annotations

import math
import re
import unicodedata
from collections.abc import Iterable, Mapping
from dataclasses import dataclass
from datetime import date
from typing import Any

#: Certification states of a ficha row.
VALIDATED = "Validado"
REJECTED = "Rechazado"
UNREVIEWED = "Sin Revisar"
IN_USE = "En Uso"

_PLACEHOLDER = re.compile(
    r"^\s*(no\s*aplica|n/?a|sin\s*inform|s/i|no\s*disponible|en\s*anexo|"
    r"anexo|ver\s|no\s*informa|pendiente|-+\s*$|\?)",
    re.IGNORECASE,
)
_NUMBER = re.compile(r"[-+]?\d[\d.,]*")

# unit -> (dimension, factor to the canonical unit of that dimension)
_UNITS: dict[str, tuple[str, float]] = {
    "kv": ("voltage", 1.0),
    "v": ("voltage", 1e-3),
    "ka": ("current", 1.0),
    "a": ("current", 1e-3),
    "mvar": ("reactive", 1.0),
    "kvar": ("reactive", 1e-3),
    "mva": ("apparent", 1.0),
    "kva": ("apparent", 1e-3),
    "mw": ("active", 1.0),
    "kw": ("active", 1e-3),
    "km": ("length", 1.0),
    "m": ("length", 1e-3),
    "%": ("percent", 1.0),
}
_UNIT_RX = re.compile(
    r"^\s*(kvar|mvar|mva|kva|mw|kw|kv|ka|km|%|v|a|m)\b", re.IGNORECASE
)


#: ``"13.8-24 (13.8kV en servicio)"``: the value in service wins.
_IN_SERVICE = re.compile(r"\(\s*(\d+(?:[.,]\d+)?)[^()]*en\s+servicio", re.IGNORECASE)


def norm(text: Any) -> str:
    """Lower-case ASCII letters and digits only (accents dropped)."""
    t = unicodedata.normalize("NFKD", str(text)).encode("ascii", "ignore").decode()
    return re.sub(r"[^a-z0-9]", "", t.lower())


def norm_words(text: Any) -> str:
    """Lower-case ASCII words separated by one space."""
    t = unicodedata.normalize("NFKD", str(text)).encode("ascii", "ignore").decode()
    return " ".join(re.findall(r"[a-z0-9]+", t.lower()))


def _to_float(token: str) -> float | None:
    t = token.strip().rstrip(".,")
    if not t or t in {"-", "+"}:
        return None
    if "," in t and "." in t:
        if t.rfind(",") > t.rfind("."):
            t = t.replace(".", "").replace(",", ".")
        else:
            t = t.replace(",", "")
    elif "," in t:
        t = t.replace(",", ".") if t.count(",") == 1 else t.replace(",", "")
    elif t.count(".") > 1:
        t = t.replace(".", "")
    try:
        v = float(t)
    except ValueError:
        return None
    return v if math.isfinite(v) else None


def parse_number(text: Any) -> float | None:
    """First number in a free-text value (``"0,0349"`` -> 0.0349).

    ``None`` for placeholders (``NO APLICA``, ``Sin información``, ...),
    empty or non-numeric text.  Numbers pass through."""
    if text is None or isinstance(text, bool):
        return None
    if isinstance(text, (int, float)):
        return float(text) if math.isfinite(float(text)) else None
    t = str(text).strip()
    if not t or _PLACEHOLDER.match(t):
        return None
    m = _IN_SERVICE.search(t) or _NUMBER.search(t)
    return _to_float(m.group(1 if m.re is _IN_SERVICE else 0)) if m else None


def parse_quantity(text: Any, unit: str) -> float | None:
    """A number converted to ``unit`` when the text names another unit of
    the same dimension (``"1935 A"`` with ``unit="kA"`` -> 1.935)."""
    v = parse_number(text)
    if v is None or isinstance(text, (int, float)):
        return v
    want = _UNITS.get(unit.lower())
    m = _NUMBER.search(str(text))
    if want is None or m is None:
        return v
    got = _UNIT_RX.match(str(text)[m.end() :])
    if got is None:
        return v
    have = _UNITS[got.group(1).lower()]
    if have[0] != want[0]:
        return v
    return v * have[1] / want[1]


def power_unit_factor(unit: Any) -> float:
    """Factor to MW / MVA / MVAr of a sheet unit (``"[kW]"`` -> 1e-3); 1
    for a mega unit, a blank one or any other dimension."""
    have = _UNITS.get(str(unit or "").strip().strip("[]").strip().lower())
    if have is None or have[0] not in ("active", "apparent", "reactive"):
        return 1.0
    return have[1]


def kv_from_name(name: Any) -> float | None:
    """Voltage in an installation name (``"BA S/E X 13.2KV BP1"`` -> 13.2)."""
    m = re.search(r"(\d+(?:[.,]\d+)?)\s*k\s*v", str(name or ""), re.IGNORECASE)
    return _to_float(m.group(1)) if m else None


def kv_pair_from_name(name: Any) -> tuple[float, ...]:
    """Winding voltages in a transformer name (``"X 69/13.8KV 40MVA"``)."""
    m = re.search(
        r"(\d+(?:[.,]\d+)?)\s*/\s*(\d+(?:[.,]\d+)?)(?:\s*/\s*(\d+(?:[.,]\d+)?))?"
        r"\s*k\s*v",
        str(name or ""),
        re.IGNORECASE,
    )
    if not m:
        return ()
    vals = [_to_float(g) for g in m.groups() if g]
    return tuple(v for v in vals if v is not None)


def mva_from_name(name: Any) -> float | None:
    """Rating in an installation name (``"... 40MVA 1"`` -> 40)."""
    m = re.search(r"(\d+(?:[.,]\d+)?)\s*mva(?!r)", str(name or ""), re.IGNORECASE)
    return _to_float(m.group(1)) if m else None


def mvar_from_name(name: Any) -> float | None:
    """Reactive rating in a name (``"RE S/E X 242KV 91MVAR"`` -> 91)."""
    m = re.search(r"(\d+(?:[.,]\d+)?)\s*mvar", str(name or ""), re.IGNORECASE)
    return _to_float(m.group(1)) if m else None


@dataclass(frozen=True, slots=True)
class TapRange:
    """Tap changer range ``center ± n x step %`` (asymmetric allowed)."""

    n_minus: int
    n_plus: int
    step_pct: float
    center_kv: float | None = None

    @property
    def steps(self) -> int:
        """Number of tap positions."""
        return self.n_minus + self.n_plus + 1

    @property
    def ratio_min(self) -> float:
        """Lowest ratio multiplier (p.u. of the central tap)."""
        return 1.0 - self.n_minus * self.step_pct / 100.0

    @property
    def ratio_max(self) -> float:
        """Highest ratio multiplier."""
        return 1.0 + self.n_plus * self.step_pct / 100.0


_RANGE_SYM = re.compile(
    r"(?:(\d+(?:[.,]\d+)?)\s*(?:kv)?\s*)?(?:±|\+\s*/\s*-|\+\s*-|\+/-)\s*"
    r"(\d+)\s*[x×*]\s*(\d+(?:[.,]\d+)?)\s*%",
    re.IGNORECASE,
)
_RANGE_ASYM = re.compile(
    r"(?:(\d+(?:[.,]\d+)?)\s*(?:kv)?\s*)?\+\s*(\d+)\s*[x×*]\s*(\d+(?:[.,]\d+)?)\s*%?"
    r"\s*[/;,]?\s*-\s*(\d+)\s*[x×*]\s*(\d+(?:[.,]\d+)?)\s*%",
    re.IGNORECASE,
)


def parse_tap_range(text: Any) -> TapRange | None:
    """``"69±8x1,65%"`` -> TapRange(8, 8, 1.65, 69).

    Also ``"+/-10x1%"``, ``"220 ± 10 x 1 %"`` and the asymmetric
    ``"+5x2,5%/-7x2,5%"`` (the step of the ``+`` side wins)."""
    if text is None:
        return None
    t = str(text).replace("−", "-")
    m = _RANGE_ASYM.search(t)
    if m:
        step = _to_float(m.group(3))
        if step is None:
            return None
        center = _to_float(m.group(1)) if m.group(1) else None
        return TapRange(int(m.group(4)), int(m.group(2)), step, center)
    m = _RANGE_SYM.search(t)
    if m:
        step = _to_float(m.group(3))
        if step is None:
            return None
        n = int(m.group(2))
        center = _to_float(m.group(1)) if m.group(1) else None
        return TapRange(n, n, step, center)
    return None


def tap_range_from_steps(steps: Any, step_pct: Any) -> TapRange | None:
    """Symmetric range from the number of positions and the step [%]."""
    n = parse_number(steps)
    s = parse_number(step_pct)
    if n is None or s is None or n < 2 or s <= 0 or s > 10:
        return None
    half = int(n - 1) // 2
    return TapRange(half, int(n - 1) - half, s)


def parse_tap_position(text: Any) -> tuple[int | None, float | None]:
    """``"1 (75.9kV)"`` -> (1, 75.9); missing parts are None."""
    if text is None:
        return None, None
    t = str(text)
    pos = re.match(r"\s*(\d+)", t)
    kv = re.search(r"\(\s*(\d+(?:[.,]\d+)?)\s*k?v?", t, re.IGNORECASE)
    return (
        int(pos.group(1)) if pos else None,
        _to_float(kv.group(1)) if kv else None,
    )


def vector_group_clocks(text: Any) -> list[int]:
    """Clock numbers of a vector group (``"YNd1"`` -> [1],
    ``"YNyn0d1"`` -> [0, 1], ``"Dyn11"`` -> [11])."""
    if text is None:
        return []
    t = str(text).replace(" ", "")
    if not re.match(r"^(YN|Y|D|Z|ZN|I|II|A)", t, re.IGNORECASE):
        return []
    return [int(c) % 12 for c in re.findall(r"(?<=[a-zA-Z])(\d{1,2})", t)]


def clock_to_phase_shift_deg(clock: int) -> float:
    """Phase shift [deg] of the LV side behind the HV side for an IEC
    clock number, normalised to (-180, 180] (clock 11 -> -30)."""
    deg = (clock % 12) * 30.0
    return deg - 360.0 if deg > 180.0 else deg


_DATE_DMY = re.compile(r"(\d{1,2})[-/.](\d{1,2})[-/.](\d{4})")
_DATE_YMD = re.compile(r"(\d{4})[-/.](\d{1,2})[-/.](\d{1,2})")
_DATE_MY = re.compile(r"(?<!\d)(\d{1,2})[-/.](\d{4})(?!\d)")
_DATE_Y = re.compile(r"(?<!\d)(19\d{2}|20\d{2})(?!\d)")


def parse_date(text: Any) -> date | None:
    """``"1997"``, ``"31-12-1979 0:00:00"``, ``"2022-12-05"``, ``"12/2015"``
    -> a date (year only -> 1 January).  None for placeholders."""
    if text is None or isinstance(text, (int, float)):
        if isinstance(text, (int, float)) and 1900 <= text <= 2100:
            return date(int(text), 1, 1)
        return None
    t = str(text).strip()
    if not t or _PLACEHOLDER.match(t):
        return None
    for rx, order in ((_DATE_YMD, "ymd"), (_DATE_DMY, "dmy")):
        m = rx.search(t)
        if m:
            a, b, c = (int(g) for g in m.groups())
            y, mo, d = (a, b, c) if order == "ymd" else (c, b, a)
            try:
                return date(y, mo, d)
            except ValueError:
                return None
    m = _DATE_MY.search(t)
    if m and 1 <= int(m.group(1)) <= 12:
        return date(int(m.group(2)), int(m.group(1)), 1)
    m = _DATE_Y.search(t)
    return date(int(m.group(1)), 1, 1) if m else None


# ---------------------------------------------------------------------------
# Technical sheets
# ---------------------------------------------------------------------------


@dataclass(frozen=True, slots=True)
class Row:
    """One ficha row."""

    concept_id: int | None
    name: str
    key: str  # norm_words(name)
    text: Any
    status: str
    unit: str


@dataclass(frozen=True, slots=True)
class Value:
    """A parsed value with its provenance."""

    value: float | None
    status: str = ""
    source: str = "ficha"  # ficha | list | name | typical | derived | missing
    text: Any = None

    @property
    def ok(self) -> bool:
        """A number is present."""
        return self.value is not None


MISSING = Value(None, "", "missing")


@dataclass(frozen=True, slots=True)
class Spec:
    """How to find a field: concept ids first, then name regexes.

    ``exclude`` drops rows whose normalised name matches."""

    ids: tuple[int, ...] = ()
    patterns: tuple[str, ...] = ()
    exclude: tuple[str, ...] = ()


class Ficha:
    """Technical sheet rows with lookup by concept id or name pattern."""

    def __init__(self, raw: Any) -> None:
        items: Iterable[Any] = raw.values() if isinstance(raw, Mapping) else (raw or [])
        self.rows: list[Row] = []
        for r in items:
            if not isinstance(r, Mapping) or not r.get("nombre_concepto"):
                continue
            num = r.get("valor_numerico")
            txt = r.get("valor_texto")
            cid = r.get("id_concepto")
            self.rows.append(
                Row(
                    concept_id=int(cid) if cid is not None else None,
                    name=str(r["nombre_concepto"]),
                    key=norm_words(r["nombre_concepto"]),
                    text=txt if txt not in (None, "") else num,
                    status=str(r.get("estado_certificacion_nombre") or ""),
                    unit=str(r.get("unidad_nemo") or ""),
                )
            )

    def __len__(self) -> int:
        return len(self.rows)

    def find(self, spec: Spec) -> Row | None:
        """First row matching ``spec`` (ids win over patterns)."""
        for cid in spec.ids:
            for r in self.rows:
                if r.concept_id == cid:
                    return r
        for pat in spec.patterns:
            rx = re.compile(pat)
            for r in self.rows:
                if rx.search(r.key) and not any(
                    re.search(x, r.key) for x in spec.exclude
                ):
                    return r
        return None

    def text(self, spec: Spec) -> Any:
        """Raw text of the matching row (None if absent)."""
        r = self.find(spec)
        return None if r is None else r.text

    def power(self, spec: Spec) -> Value:
        """Parsed power of the matching row in MW / MVA / MVAr: a row whose
        ``unidad_nemo`` is kW, kVA or kVAr is scaled by 1e-3."""
        val = self.value(spec)
        if val.value is None:
            return val
        return Value(
            val.value * self.unit_factor(spec), val.status, val.source, val.text
        )

    def unit_factor(self, spec: Spec) -> float:
        """:func:`power_unit_factor` of the matching row's unit (1 if none)."""
        r = self.find(spec)
        return 1.0 if r is None else power_unit_factor(r.unit)

    def value(self, spec: Spec, unit: str | None = None) -> Value:
        """Parsed number of the matching row, with its status."""
        r = self.find(spec)
        if r is None:
            return MISSING
        v = (
            parse_quantity(r.text, unit)
            if unit and not isinstance(r.text, (int, float))
            else parse_number(r.text)
        )
        return Value(v, r.status, "ficha" if v is not None else "missing", r.text)
