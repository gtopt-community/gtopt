# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Control-related fields of the Infotécnica unit sheets.

The unit sheets follow the numbering of the NTSyCS technical annex:
``11.1.x`` machine data, ``12.x`` prime mover, ``14.x`` speed governor,
``15.x`` excitation / PSS / reactive control.  Diagram fields hold the
*name* of an annex (a document of the unit), so they are both a finding
("the coordinado declared a PSS diagram") and the key that selects the
annex to download.
"""

from __future__ import annotations

import re
import unicodedata
from dataclasses import dataclass, field
from typing import Any

#: Sheet slugs of the turbine / prime-mover sheet by technology id.
TURBINE_SHEETS: dict[int, tuple[str, ...]] = {
    2: ("turbinas-vapor", "motor-combustion-interna"),
    4: ("turbinas-vapor",),
    5: ("turbinas-hidraulicas",),
    7: ("turbinas-hidraulicas",),
    8: ("turbinas-hidraulicas",),
    9: ("motor-combustion-interna",),
    10: ("turbinas-gas", "turbinas-vapor"),
    11: ("turbinas-gas",),
    12: ("turbinas-vapor",),
    13: ("turbinas-vapor",),
    14: ("turbinas-eolicas",),
    22: ("turbinas-gas",),
    3: ("generacion-solar",),
    40: ("generacion-solar",),
}

#: Technology ids of inverter-based resources (PV, wind, PV + storage).
IBR_TECH = frozenset({3, 14, 40})

#: Values that mean "nothing declared".
_EMPTY = re.compile(
    r"^\s*(?:-+|n/?a|no\s*aplica|na|ninguno|no\s*tiene|no\s*posee|"
    r"pendiente|sin\s*informaci\w*|no\s*corresponde|0)?\s*\.?\s*$",
    re.IGNORECASE,
)


def fold(text: Any) -> str:
    """ASCII-folded, lower-case text (accents dropped)."""
    t = unicodedata.normalize("NFKD", str(text or ""))
    return t.encode("ascii", "ignore").decode().lower()


def sheet_rows(sheet: Any) -> list[tuple[str, str, str]]:
    """``[(label, value, certification state)]`` of a sheet.

    Header rows (no concept) are skipped; the value is the text value or
    the numeric one, as a string."""
    rows = sheet.values() if isinstance(sheet, dict) else sheet or []
    out: list[tuple[str, str, str]] = []
    for r in rows:
        if not isinstance(r, dict):
            continue
        label = str(r.get("nombre_concepto") or "").strip()
        if not label:
            continue
        v = r.get("valor_texto")
        if v in (None, ""):
            v = r.get("valor_numerico")
        value = "" if v is None else str(v).strip()
        out.append((label, value, str(r.get("estado_certificacion_nombre") or "")))
    return out


def is_empty(value: str) -> bool:
    """True when a declared value means "nothing" (blank, n/a, pending)."""
    return bool(_EMPTY.match(fold(value)))


def to_float(value: Any) -> float | None:
    """First number of a sheet value (``'158,371 (GNL)'`` -> 158.371)."""
    m = re.search(r"-?\d+(?:[.,]\d+)?", str(value or "").replace(" ", ""))
    if not m:
        return None
    return float(m.group().replace(",", "."))


#: field name -> (label regex on the folded label).
FIELDS: dict[str, str] = {
    "mva": r"^11\.1\.3 ",
    "mw_gross": r"^11\.1\.4 ",
    "mw_net": r"^11\.1\.6 ",
    "homologation": r"homologacion de modelos",
    "inertia_h": r"constante de inercia",
    "gen_brand": r"marca y modelo del generador",
    "gen_rated": r"potencia nominal del generador",
    "avr_diagram": r"^15\.1 ",
    "avr_gain": r"^15\.2 ",
    "avr_limiters": r"^15\.5 ",
    "pss_diagram": r"^15\.6 ",
    "ibr_control": r"^15\.10 ",
    "gov_brand": r"marca del (?:controlador|regulador) de velocidad",
    "gov_maker": r"fabricante del (?:controlador|regulador) de velocidad",
    "gov_type": r"tipo de (?:controlador|regulador)",
    "droop": r"estatismo permanente \(valor",
    "deadband": r"banda muerta.*(?:calibracion|actual)",
    "gov_comp": r"compensaciones dinamicas",
    "gov_diagram": r"diagramas? funcional",
    "turbine_diagram": r"diagrama de bloques? de la turbina",
    "tw": r"columna de agua",
    "trans_droop": r"estatismo transitorio \((?:calibracion|valor)",
    "td": r"constante de tiempo de amortiguamiento",
    "kp": r"^14\.2\.2 constante proporcional",
    "ki": r"^14\.2\.2 constante integral",
    "kd": r"^14\.2\.2 constante derivativa",
}


@dataclass
class UnitSheets:
    """What the sheets of one unit say about its controllers."""

    fields: dict[str, str] = field(default_factory=dict)
    states: dict[str, str] = field(default_factory=dict)
    #: every non-empty value of a section 12/13/14/15 or homologation row:
    #: candidate annex names.
    doc_refs: list[str] = field(default_factory=list)

    def get(self, name: str) -> str:
        """A field value ('' when absent)."""
        return self.fields.get(name, "")

    def mw(self) -> float:
        """Unit size in MW: gross max power, else net, else rated."""
        for name in ("mw_gross", "mw_net", "gen_rated"):
            v = to_float(self.get(name))
            if v is not None and v > 0:
                return v
        return 0.0

    def gov_params(self) -> dict[str, float]:
        """Governor values the sheets give as numbers (hydro PID / droop):
        ``R`` and ``r`` in p.u. (from %), ``TW``/``TR`` in s, gains."""
        out: dict[str, float] = {}
        for name, key, scale in (
            ("droop", "R", 0.01),
            ("trans_droop", "r", 0.01),
            ("tw", "TW", 1.0),
            ("td", "TR", 1.0),
            ("kp", "KP", 1.0),
            ("ki", "KI", 1.0),
            ("kd", "KD", 1.0),
        ):
            v = to_float(self.get(name)) if self.declares(name) else None
            if v is not None:
                out[key] = v * scale
        return out

    def declares(self, name: str) -> bool:
        """True when the field holds a real value (not blank / n/a)."""
        return not is_empty(self.get(name))


#: Sheet rows whose value names a controller annex: AVR / limiter / PSS
#: diagrams (15.1, 15.5, 15.6), IBR control (15.10), governor
#: compensation / diagrams / tests (14.1.4-14.1.7, 14.2.3, 14.4.x),
#: turbine model (12.3.1-12.3.2) and the model homologation report.
_REF_SECTION = re.compile(
    r"^(?:15\.(?:1|5|6|10)|14\.1\.[4-7]|14\.2\.3|14\.4\.\d|12\.3\.[12])\s"
)


def parse_sheets(sheets: list[Any]) -> UnitSheets:
    """Merge the control fields of a unit's sheets (first hit wins)."""
    out = UnitSheets()
    for sheet in sheets:
        for label, value, state in sheet_rows(sheet):
            flabel = fold(label)
            for name, rx in FIELDS.items():
                if name not in out.fields and re.search(rx, flabel) and value:
                    out.fields[name] = value
                    out.states[name] = state
            ref_row = bool(
                _REF_SECTION.match(flabel)
                or re.search(r"homologacion|diagrama de bloques", flabel)
            )
            if (
                ref_row
                and not is_empty(value)
                and re.search(r"[a-z]{3}", fold(value))
                and value not in out.doc_refs
            ):
                out.doc_refs.append(value)
    return out
