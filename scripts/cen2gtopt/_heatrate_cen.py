# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Parse CEN establishment letters into net specific-consumption curves.

The Coordinador Eléctrico Nacional (CEN) establishes the *Consumo
Específico Neto* (CEN, net specific consumption, higher heating value,
net of auxiliaries) of each thermal unit from a test at >= 7 load levels
between the technical minimum and the maximum power (CNE Anexo Técnico
"Determinación de Consumos Específicos de Unidades Generadoras",
Arts. 18-20).  The result is published as a letter ("carta DE nnnnn-yy")
whose annex holds one table per feasible configuration and fuel::

    Tabla 3: Parámetros CEN Central TER Ejemplo U1 TG – Combustible Gas Natural
         Potencia Neta [MW] CEN [kcal/kWh]
               40,00           4.000,0
               ...

This module turns the ``pdftotext -layout`` text of such a letter into
long-form records (one per test point) and builds the gtopt piecewise
heat-rate curve from them:

* fuel use ``F(P) = CEN(P) · P`` [Mcal/h] at every test point;
* the lower convex hull of ``F(P)`` (gtopt needs strictly increasing
  incremental slopes, see ``Generator.heat_rate_segments``), with the
  maximum deviation of the declared points from the hull;
* ``heat_rate_segments`` = hull slopes, ``pmax_segments`` = hull
  breakpoints, and the intercept of the first hull segment as the
  no-load fuel ``Commitment.noload_fuel`` -- gtopt's fuel burn is
  ``noload_fuel · u + h₁·P + Σₖ (hₖ₊₁ − hₖ)·max(0, P − P̄ₖ)``
  (``generator_fuel_burn_legs``), which reproduces ``F`` at every hull
  vertex when the unit has a Commitment.

Nothing is guessed: a letter without text (scanned image), a table
without a recognisable fuel, an ambiguous number or a row that does
not parse yields an explicit status and no curve.
"""

from __future__ import annotations

import re
import unicodedata
from dataclasses import dataclass, field
from datetime import date
from typing import Any

KJ_PER_KCAL = 4.184
MCAL_PER_MMBTU = 252.164

# ---------------------------------------------------------------------------
# Spanish number / date parsing
# ---------------------------------------------------------------------------

_NUM_TOKEN = re.compile(r"^\d[\d.,]*$")


def parse_es_number(token: str) -> tuple[float | None, str]:
    """Spanish-format number -> ``(value, note)``.

    ``"5.557,0"`` -> 5557.0, ``"33,82"`` -> 33.82, ``"1962,76"`` ->
    1962.76.  A token whose separators are all commas but more than one
    (``"2,677,03"``, a typo seen in letters) reads the last comma as the
    decimal mark and notes it.  A single dot followed by exactly three
    digits (``"1.962"``) is ambiguous (thousands or decimal) and returns
    ``(None, "ambiguous")``.
    """
    tok = token.strip()
    if not _NUM_TOKEN.match(tok) or tok[-1] in ".,":
        return None, "not_a_number"
    n_dot, n_com = tok.count("."), tok.count(",")
    if n_dot == 0 and n_com == 0:
        return float(tok), ""
    if n_dot and n_com:
        last = max(tok.rfind("."), tok.rfind(","))
        intpart = re.sub(r"[.,]", "", tok[:last])
        return float(f"{intpart}.{tok[last + 1 :]}"), (
            "" if tok[last] == "," else "dot_decimal"
        )
    if n_com == 1:
        return float(tok.replace(",", ".")), ""
    if n_com > 1:
        last = tok.rfind(",")
        return float(tok[:last].replace(",", "") + "." + tok[last + 1 :]), (
            "comma_thousands"
        )
    # dots only
    if n_dot > 1:
        if re.fullmatch(r"\d{1,3}(\.\d{3})+", tok):
            return float(tok.replace(".", "")), ""
        return None, "ambiguous"
    if re.fullmatch(r"\d{1,3}\.\d{3}", tok):
        return None, "ambiguous"
    return float(tok), "dot_decimal"


_MONTHS = {
    "enero": 1,
    "febrero": 2,
    "marzo": 3,
    "abril": 4,
    "mayo": 5,
    "junio": 6,
    "julio": 7,
    "agosto": 8,
    "septiembre": 9,
    "setiembre": 9,
    "octubre": 10,
    "noviembre": 11,
    "diciembre": 12,
}
_DATE_ES = re.compile(
    r"(\d{1,2})\s+(?:de\s+)?([a-z]+)\s+(?:de\s+|del\s+)?(\d{4})", re.IGNORECASE
)


def ascii_fold(text: str) -> str:
    """Strip accents (``Diésel`` -> ``Diesel``)."""
    return unicodedata.normalize("NFKD", text).encode("ascii", "ignore").decode()


def parse_es_date(text: str) -> date | None:
    """First ``"23 de diciembre de 2022"``-style date in ``text``."""
    for m in _DATE_ES.finditer(ascii_fold(text)):
        month = _MONTHS.get(m.group(2).lower())
        if month is None:
            continue
        try:
            return date(int(m.group(3)), month, int(m.group(1)))
        except ValueError:
            continue
    return None


_LETTER_REF = re.compile(r"\bDE[\s_]*(\d{3,5})\s*-\s*(\d{2})\b")


def normalize_letter_ref(text: str) -> str | None:
    """``"DE 06230-22"`` / ``"DE_03413-26"`` -> ``"DE06230-22"``."""
    m = _LETTER_REF.search(text)
    if m is None:
        return None
    return f"DE{int(m.group(1)):05d}-{m.group(2)}"


# ---------------------------------------------------------------------------
# Letter metadata
# ---------------------------------------------------------------------------


@dataclass(slots=True)
class LetterMeta:
    """Reference, date and entry-into-force date of one letter."""

    letter_ref: str | None
    letter_date: date | None
    vigencia_date: date | None


def parse_letter_meta(text: str) -> LetterMeta:
    """Letter reference (first ``DE nnnnn-yy`` on the first page), the
    ``"Santiago, <date>"`` date and the ``"vigencia ... <date>"`` date."""
    head = text[:3000]
    ref = normalize_letter_ref(head)
    letter_date = None
    m = re.search(r"Santiago,?\s+(.{0,60})", head)
    if m:
        letter_date = parse_es_date(m.group(1))
    vig = None
    for m in re.finditer(r"vigencia", text, re.IGNORECASE):
        vig = parse_es_date(text[m.end() : m.end() + 250].replace("\n", " "))
        if vig is not None:
            break
    return LetterMeta(letter_ref=ref, letter_date=letter_date, vigencia_date=vig)


# ---------------------------------------------------------------------------
# Table titles: unit, configuration, fuel
# ---------------------------------------------------------------------------

_FUELS: tuple[tuple[str, str], ...] = (
    (r"gas\s+natural|\bgnl\b|\bgn\b|\blng\b", "gas"),
    (r"petroleo\s+diesel|diesel|\bpd\b", "diesel"),
    (r"\bglp\b|propano", "lpg"),
    (r"fuel\s*oil|\bifo\b|\bfo\s*6\b|petroleo\s+combustible", "fuel_oil"),
    (r"carbon|\bcoal\b", "coal"),
    (r"biomasa|biogas", "biomass"),
)


def fuel_key(text: str) -> str | None:
    """Canonical fuel of the first fuel keyword in ``text``."""
    t = ascii_fold(text).lower()
    hits = [
        (m.start(), key) for pat, key in _FUELS if (m := re.search(pat, t)) is not None
    ]
    return min(hits)[1] if hits else None


_CC = re.compile(
    r"(?:(?<![A-Za-z0-9])(\d)\s*x?\s*)?TG\d*\s*(?:\(\s*\w+\s*\))?\s*\+\s*(?:\d\s*x?\s*)?TV\d*"
    r"|ciclo\s+(?:combinado|cerrado)",
    re.IGNORECASE,
)
_OC = re.compile(r"ciclo\s+(?:abierto|simple)|\bTG\d*\b", re.IGNORECASE)
_FA = re.compile(r"fuegos?\s+adicional(?:es)?|\bFA\b|post\s*combusti", re.IGNORECASE)


def configuration_key(title: str) -> str:
    """``CC`` (TG+TV, ciclo combinado / cerrado; ``CC_2TG`` when the
    title counts two gas turbines), ``OC`` (TG alone, ciclo abierto /
    simple) or ``unit`` (no configuration named), with ``+FA`` when the
    table is a duct-firing (fuegos adicionales) table."""
    t = ascii_fold(title)
    m = _CC.search(t)
    if m:
        n_tg = m.group(1)
        key = f"CC_{n_tg}TG" if n_tg and n_tg != "1" else "CC"
    elif _OC.search(t):
        key = "OC"
    else:
        key = "unit"
    if _FA.search(t):
        key += "+FA"
    return key


_UNIT_START = re.compile(r"\b(?:Central|Unidad(?:es)?)\s+", re.IGNORECASE)
_UNIT_STOP = re.compile(
    r"\s[–—-]\s|\s[–—]|\bCombustible\b|\bCiclo\b|\bConfiguraci|\(|"
    r"[\s-]+\d?\s*TG\d*(?:\s*\+\s*\d?\s*TV\d*)?\b",
    re.IGNORECASE,
)


def unit_from_title(title: str) -> str | None:
    """Equivalent-unit name of a table title (``"TER Ejemplo U1"``).

    Text after the last ``Central`` / ``Unidad`` before the first
    `` – `` separator, cut at the configuration / fuel words."""
    head = re.split(r"\s[–—]\s|\s-\s", title, maxsplit=1)[0]
    starts = list(_UNIT_START.finditer(head))
    if not starts:
        return None
    rest = head[starts[-1].end() :]
    stop = _UNIT_STOP.search(rest)
    name = (rest[: stop.start()] if stop else rest).strip(" -–—:,.")
    return name or None


def unit_key(name: str) -> str:
    """Normalised equivalent-unit key: ASCII lower-case, no ``TER`` /
    ``Central`` prefixes, single spaces."""
    t = ascii_fold(name).lower()
    t = re.sub(r"\b(central|unidad|ter|termoelectrica|cc\d*)\b", " ", t)
    return re.sub(r"[^a-z0-9]+", " ", t).strip()


def fa_fuel_key(title: str, header: str, base_fuel: str | None) -> str | None:
    """Fuel of a duct-firing block: ``"<X> como fuego adicional"``, a
    ``FA (<X>)`` header, else the base fuel."""
    t = ascii_fold(title + " " + header)
    m = re.search(r"([A-Za-z ]{2,20}?)\s+como\s+fuegos?\s+adicional", t, re.I)
    if m:
        return fuel_key(m.group(1).split("+")[-1])
    m = re.search(r"FA\s*\(([^)]+)\)", t)
    if m:
        return fuel_key(m.group(1))
    return base_fuel


# ---------------------------------------------------------------------------
# Tables
# ---------------------------------------------------------------------------

_TABLE_START = re.compile(r"^\s*Tabla\s+N?[º°]?\s*\d+\s*[:.\-]?", re.IGNORECASE)
_HEADER = re.compile(r"Potencia\s+Neta.*\[\s*MW\s*\].*CEN", re.IGNORECASE)
_ROW = re.compile(r"^\s*(\S+)\s+(\S+?)\s*(\*+|\(\d\))?\s*$")
_PLAUSIBLE_CEN = (800.0, 20000.0)


def _parse_cen(token: str) -> tuple[float | None, str]:
    """CEN [kcal/kWh] of a row: :func:`parse_es_number`, dot by plausibility.

    ``"2.939"`` alone is ambiguous, but 2.939 kcal/kWh cannot be a heat
    rate and 2939 can: the dot marks thousands.  It stays ambiguous when
    both readings are plausible (``"900.500"``) or neither is.
    """
    value, note = parse_es_number(token)
    if note != "ambiguous" or token.count(".") != 1:
        return value, note
    low, high = _PLAUSIBLE_CEN
    decimal, thousands = float(token), float(token.replace(".", ""))
    if low <= thousands <= high and not low <= decimal <= high:
        return thousands, "dot_thousands"
    return None, note


@dataclass(slots=True)
class CenTable:
    """One ``Tabla N`` of a letter, parsed strictly."""

    title: str
    header: str
    unit_name: str | None
    configuration: str
    fuel: str | None
    fa_fuel: str | None
    kind: str  # "curve" | "incremental"
    points: list[tuple[float, float]] = field(default_factory=list)
    notes: list[str] = field(default_factory=list)
    status: str = "ok"


def _table_status(tab: CenTable) -> str:
    if tab.status != "ok":
        return tab.status
    if not tab.points:
        return "no_rows"
    if tab.fuel is None:
        return "no_fuel"
    if tab.unit_name is None:
        return "no_unit_name"
    if tab.kind == "curve" and len(tab.points) == 1:
        return "single_point"
    return "ok"


def parse_tables(text: str) -> list[CenTable]:
    """Every ``Potencia Neta [MW] | CEN [kcal/kWh]`` table of ``text``.

    The title is the ``Tabla N`` line plus its continuation lines up to
    the column header.  Rows are read until the first non-row line.
    A dot before three digits in the CEN column marks thousands when only
    that reading is plausible.
    A row that is not two numbers, an ambiguous number, a non-positive
    power or a CEN outside 800-20000 kcal/kWh sets the table status
    (``bad_row`` / ``ambiguous_number`` / ``implausible_value``); a
    header that is not in kcal/kWh is ``unsupported_unit``.
    """
    lines = text.splitlines()
    tables: list[CenTable] = []
    i = 0
    while i < len(lines):
        if not _TABLE_START.match(lines[i]):
            i += 1
            continue
        title_lines = [lines[i].strip()]
        j = i + 1
        while j < len(lines) and j <= i + 5 and not _HEADER.search(lines[j]):
            if _TABLE_START.match(lines[j]):
                break
            if lines[j].strip():
                title_lines.append(lines[j].strip())
            j += 1
        if j >= len(lines) or not _HEADER.search(lines[j]):
            i += 1
            continue
        header = re.sub(r"\s+", " ", lines[j].strip())
        title = re.sub(r"\s+", " ", " ".join(title_lines))
        title = re.sub(r"^Tabla\s+N?[º°]?\s*\d+\s*[:.\-]?\s*", "", title, flags=re.I)
        tables.append(_read_table(title, header, lines, j + 1))
        i = j + 1
    return tables


def _read_table(title: str, header: str, lines: list[str], start: int) -> CenTable:
    fuel = fuel_key(re.split(r"Combustible", title, flags=re.I)[-1]) or fuel_key(title)
    configuration = configuration_key(title + " " + header)
    incremental = "+FA" in configuration and (
        "marginal" in header.lower() or "incremental" in header.lower()
    )
    tab = CenTable(
        title=title,
        header=header,
        unit_name=unit_from_title(title),
        configuration=configuration,
        fuel=fuel,
        fa_fuel=fa_fuel_key(title, header, fuel) if "+FA" in configuration else None,
        kind="incremental" if incremental else "curve",
    )
    if not re.search(r"kcal\s*/\s*kWh", header, re.IGNORECASE):
        tab.status = "unsupported_unit"
        return tab
    k = start
    while k < len(lines):
        raw = lines[k]
        if not raw.strip():
            if tab.points:
                break
            k += 1
            continue
        m = _ROW.match(raw)
        if m is None or not _NUM_TOKEN.match(m.group(1)):
            # A two-column line whose CEN reads as a number is a broken
            # row, not the end of the table.
            broken = m is not None and _NUM_TOKEN.match(m.group(2)) is not None
            if broken or not tab.points:
                tab.status = "bad_row"
                tab.notes.append(f"row {raw.strip()!r}: not two numbers")
            break
        p, note_p = parse_es_number(m.group(1))
        cen, note_c = _parse_cen(m.group(2))
        k += 1
        if p is None or cen is None:
            tab.status = (
                "ambiguous_number" if "ambiguous" in (note_p, note_c) else "bad_row"
            )
            tab.notes.append(f"row {raw.strip()!r}: {note_p or note_c}")
            break
        for note in (note_p, note_c):
            if note:
                tab.notes.append(f"row {raw.strip()!r}: {note}")
        if m.group(3):
            tab.notes.append(f"row {raw.strip()!r}: marker {m.group(3)}")
        if p <= 0.0 or not _PLAUSIBLE_CEN[0] <= cen <= _PLAUSIBLE_CEN[1]:
            tab.status = "implausible_value"
            tab.notes.append(f"row {raw.strip()!r}: implausible")
        tab.points.append((p, cen))
    # A duct-firing table with a single point is an incremental block
    # (the extra MW above the combined-cycle maximum and its CEN).
    if "+FA" in configuration and len(tab.points) == 1:
        tab.kind = "incremental"
    tab.status = _table_status(tab)
    return tab


def has_text(text: str, min_chars: int = 200) -> bool:
    """True when the PDF text layer carries real text (not a scan)."""
    return len(re.sub(r"\s+", "", text)) >= min_chars


def parse_letter(
    text: str, source: dict[str, Any] | None = None
) -> tuple[str, list[dict[str, Any]], list[dict[str, Any]]]:
    """Parse one letter -> ``(doc_status, point_records, table_records)``.

    ``doc_status``: ``ok``, ``no_text_needs_ocr`` (scanned letter),
    ``no_cen_table`` (text but no CEN table) or ``no_valid_table``
    (tables found, none usable).  ``source`` fields (doc id, name,
    unit ids...) are copied into every record.
    """
    src = dict(source or {})
    if not has_text(text):
        return "no_text_needs_ocr", [], []
    tables = parse_tables(text)
    if not tables:
        return "no_cen_table", [], []
    meta = parse_letter_meta(text)
    points: list[dict[str, Any]] = []
    table_rows: list[dict[str, Any]] = []
    for t_idx, tab in enumerate(tables):
        base = {
            **src,
            "table_index": t_idx,
            "table_title": tab.title,
            "cen_unit": tab.unit_name,
            "unit_key": unit_key(tab.unit_name) if tab.unit_name else None,
            "configuration": tab.configuration,
            "fuel": tab.fuel,
            "fa_fuel": tab.fa_fuel,
            "kind": tab.kind,
            "letter_ref": meta.letter_ref,
            "letter_date": meta.letter_date.isoformat() if meta.letter_date else None,
            "vigencia_date": (
                meta.vigencia_date.isoformat() if meta.vigencia_date else None
            ),
        }
        table_rows.append(
            {
                **base,
                "status": tab.status,
                "n_points": len(tab.points),
                "notes": "; ".join(tab.notes),
            }
        )
        if tab.status not in ("ok", "single_point"):
            continue
        for k, (p, cen) in enumerate(tab.points):
            points.append(
                {**base, "point_index": k, "p_net_mw": p, "cen_kcal_kwh": cen}
            )
    ok = any(r["status"] in ("ok", "single_point") for r in table_rows)
    return ("ok" if ok else "no_valid_table"), points, table_rows


# ---------------------------------------------------------------------------
# Convex fuel curve -> gtopt segments
# ---------------------------------------------------------------------------


@dataclass(slots=True)
class FuelCurve:
    """Convex piecewise-linear fuel curve ``F(P)`` in Mcal/h.

    ``F(P) = noload + h[0]·P + Σₖ (h[k] − h[k-1])·max(0, P − bp[k-1])``
    for ``P`` in ``[pmin, bp[-1]]``; ``bp`` are the gtopt
    ``pmax_segments`` (cumulative MW, last = test maximum) and ``h`` the
    ``heat_rate_segments`` [Mcal/MWh].
    """

    pmin: float
    breakpoints: list[float]
    slopes: list[float]
    noload: float
    max_dev_pct: float
    max_dev_kcal_kwh: float
    n_points: int
    hull_points: int
    non_convex: bool

    def fuel(self, p: float) -> float:
        """Fuel use [Mcal/h] at ``p`` MW (committed)."""
        f = self.noload + self.slopes[0] * p
        for k in range(1, len(self.slopes)):
            f += (self.slopes[k] - self.slopes[k - 1]) * max(
                0.0, p - self.breakpoints[k - 1]
            )
        return f


def lower_hull(pts: list[tuple[float, float]]) -> list[tuple[float, float]]:
    """Lower convex hull (monotone chain) of ``(P, F)`` points sorted by
    ``P``; collinear points are dropped so slopes strictly increase."""
    hull: list[tuple[float, float]] = []
    for p in sorted(pts):
        while len(hull) >= 2:
            (x1, y1), (x2, y2) = hull[-2], hull[-1]
            cross = (x2 - x1) * (p[1] - y1) - (y2 - y1) * (p[0] - x1)
            scale = max(abs(x2 - x1) * abs(p[1] - y1), 1.0)
            if cross <= 1e-12 * scale:
                hull.pop()
            else:
                break
        hull.append(p)
    return hull


def build_fuel_curve(
    points: list[tuple[float, float]],
    no_load_mode: str = "commitment",
    rel_tol: float = 1e-6,
) -> FuelCurve:
    """Convex fuel curve through the CEN test points.

    ``points`` = ``[(P_net MW, CEN kcal/kWh), ...]`` (>= 2 distinct P).

    ``no_load_mode``:

    * ``"commitment"`` (default): the first hull segment is extended to
      ``P = 0``; its intercept is the no-load fuel (``Commitment.
      noload_fuel``), so a committed unit reproduces ``F`` at every hull
      vertex.  A negative intercept is clipped to 0 by adding a first
      segment ``[0, pmin]`` at the average rate ``F(pmin)/pmin``.
    * ``"origin"``: no no-load term (a unit without Commitment): the hull
      is taken through ``(0, 0)``; points above it are reported as
      deviation (fuel underestimated at low load).
    """
    if no_load_mode not in ("commitment", "origin"):
        msg = f"unknown no_load_mode {no_load_mode!r}"
        raise ValueError(msg)
    by_p: dict[float, float] = {}
    for p, cen in points:
        by_p.setdefault(p, cen)
    fpts = sorted((p, cen * p) for p, cen in by_p.items())
    if len(fpts) < 2:
        msg = "need at least two distinct test powers"
        raise ValueError(msg)
    hull_in = [(0.0, 0.0), *fpts] if no_load_mode == "origin" else fpts
    hull = lower_hull(hull_in)
    slopes = [
        (hull[k][1] - hull[k - 1][1]) / (hull[k][0] - hull[k - 1][0])
        for k in range(1, len(hull))
    ]
    breakpoints = [hull[k][0] for k in range(1, len(hull))]
    noload = hull[0][1] - slopes[0] * hull[0][0]
    if no_load_mode == "commitment" and noload < 0.0:
        p0, f0 = hull[0]
        slopes.insert(0, f0 / p0)
        breakpoints.insert(0, p0)
        noload = 0.0
    if no_load_mode == "origin":
        noload = 0.0
    curve = FuelCurve(
        pmin=fpts[0][0],
        breakpoints=breakpoints,
        slopes=slopes,
        noload=noload,
        max_dev_pct=0.0,
        max_dev_kcal_kwh=0.0,
        n_points=len(fpts),
        hull_points=len(hull),
        non_convex=False,
    )
    for p, f in fpts:
        dev = f - curve.fuel(p)
        if dev / f > curve.max_dev_pct / 100.0:
            curve.max_dev_pct = 100.0 * dev / f
            curve.max_dev_kcal_kwh = dev / p
    curve.non_convex = no_load_mode == "commitment" and curve.max_dev_pct > (
        100.0 * rel_tol
    )
    return curve


def curve_status(curve: FuelCurve) -> str:
    """``ok``; ``non_convex`` (declared points above the convex hull,
    curve usable, deviation reported); ``non_increasing_fuel`` (a hull
    slope <= 0: fuel does not grow with load, manual review)."""
    if curve.slopes[0] <= 0.0:
        return "non_increasing_fuel"
    return "non_convex" if curve.non_convex else "ok"


def with_incremental(
    points: list[tuple[float, float]], delta_mw: float, cen: float
) -> list[tuple[float, float]]:
    """Test points plus a duct-firing block: ``delta_mw`` above the
    highest test power at incremental rate ``cen`` [kcal/kWh], as one
    more ``(P, CEN)`` point (average CEN of the extended unit)."""
    if delta_mw <= 0.0:
        msg = f"duct-firing block must be positive, got {delta_mw} MW"
        raise ValueError(msg)
    p_max, cen_max = max(points)
    p_ext = p_max + delta_mw
    return [*points, (p_ext, (cen_max * p_max + cen * delta_mw) / p_ext)]


def heat_unit_factor(unit: str, pcs_kcal_per_unit: float | None = None) -> float:
    """Factor from Mcal to ``unit`` (``Mcal`` default = kcal/kWh,
    ``GJ``, ``MMBtu``, or a fuel unit given its PCS in kcal per unit)."""
    u = unit.lower()
    if u == "mcal":
        return 1.0
    if u == "gj":
        return KJ_PER_KCAL / 1000.0
    if u == "mmbtu":
        return 1.0 / MCAL_PER_MMBTU
    if pcs_kcal_per_unit is None or pcs_kcal_per_unit <= 0.0:
        msg = f"heat unit {unit!r} needs a positive PCS [kcal/{unit}]"
        raise ValueError(msg)
    return 1000.0 / pcs_kcal_per_unit
