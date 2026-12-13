# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Parameter tables of the model annexes (text layer only).

Validated-model reports print their parameter tables either as text
(``KA  Ganancia del regulador  200  pu``) or as images (PowerFactory
screenshots).  Only the text ones are read here; image tables are
transcribed by hand into the same JSON layout.  Raw names are always
kept; a standard name is added when the unit's model is a standard one
and the raw name matches one of its parameters (case-insensitive).
"""

from __future__ import annotations

import re
from typing import Any

from cen_controles._docs import OCR_MARK, PAGE_BREAK

#: Parameters of the most common standard models (PSS/E names).
STANDARD_PARAMS: dict[str, tuple[str, ...]] = {
    "ESST1A": ("TR", "VIMAX", "VIMIN", "TC", "TB", "TC1", "TB1", "KA", "TA",
               "VAMAX", "VAMIN", "VRMAX", "VRMIN", "KC", "KF", "TF", "KLR", "ILR"),
    "ESST4B": ("TR", "KPR", "KIR", "VRMAX", "VRMIN", "TA", "KPM", "KIM", "VMMAX",
               "VMMIN", "KG", "KP", "KI", "VBMAX", "KC", "XL", "THETAP"),
    "ESAC8B": ("TR", "KP", "KI", "KD", "TD", "KA", "TA", "VRMAX", "VRMIN", "TE",
               "KE", "E1", "SE1", "E2", "SE2"),
    "SEXS": ("TA", "TB", "K", "TE", "EMIN", "EMAX"),
    "IEEET1": ("TR", "KA", "TA", "VRMAX", "VRMIN", "KE", "TE", "KF", "TF", "E1",
               "SE1", "E2", "SE2"),
    "ESAC1A": ("TR", "TB", "TC", "KA", "TA", "VAMAX", "VAMIN", "TE", "KF", "TF",
               "KC", "KD", "KE", "E1", "SE1", "E2", "SE2", "VRMAX", "VRMIN"),
    "IEEEG1": ("K", "T1", "T2", "T3", "UO", "UC", "PMAX", "PMIN", "T4", "K1",
               "K2", "T5", "K3", "K4", "T6", "K5", "K6", "T7", "K7", "K8"),
    "TGOV1": ("R", "T1", "VMAX", "VMIN", "T2", "T3", "DT"),
    "HYGOV": ("R", "RR", "TR", "TF", "TG", "VELM", "GMAX", "GMIN", "TW", "AT",
              "DTURB", "QNL"),
    "GGOV1": ("R", "RSELECT", "TPELEC", "MAXERR", "MINERR", "KPGOV", "KIGOV",
              "KDGOV", "TDGOV", "VMAX", "VMIN", "TACT", "KTURB", "WFNL", "TB",
              "TC", "FLAG", "TENG", "TFLOAD", "KPLOAD", "KILOAD", "LDREF", "DM",
              "ROPEN", "RCLOSE", "KIMW", "PMWSET", "ASET", "KA", "TA", "DB",
              "TSA", "TSB", "RUP", "RDOWN"),
    "GAST": ("R", "T1", "T2", "T3", "AT", "KT", "VMAX", "VMIN", "DTURB"),
    "PSS2B": ("TW1", "TW2", "T6", "TW3", "TW4", "T7", "KS2", "KS3", "T8", "T9",
              "KS1", "T1", "T2", "T3", "T4", "T10", "T11", "VS1MAX", "VS1MIN",
              "VS2MAX", "VS2MIN", "VSTMAX", "VSTMIN", "M", "N"),
    "PSS2A": ("TW1", "TW2", "T6", "TW3", "TW4", "T7", "KS2", "KS3", "T8", "T9",
              "KS1", "T1", "T2", "T3", "T4", "VSTMAX", "VSTMIN", "M", "N"),
    "PSS1A": ("A1", "A2", "T1", "T2", "T3", "T4", "T5", "T6", "KS", "LSMAX",
              "LSMIN", "VCU", "VCL"),
    "IEEEST": ("A1", "A2", "A3", "A4", "A5", "A6", "T1", "T2", "T3", "T4", "T5",
               "T6", "KS", "LSMAX", "LSMIN", "VCU", "VCL"),
}  # fmt: skip

_UNIT = r"(?:p\.?\s*u\.?|pu|s|seg|sec|segundos?|ms|mva|mw|kv|hz|%|---|-|deg|rad)"
_ROW = re.compile(
    r"^\s*(?P<name>[A-Za-z][A-Za-z0-9_]{0,15})\s{1,}"
    r"(?:(?P<desc>[^\d\s][^\n]*?)\s{2,})?"
    r"(?P<value>-?\d+(?:[.,]\d+)?(?:[eE][-+]?\d+)?)\s*,?"
    r"(?:\s+(?P<unit>" + _UNIT + r"))?\s*$",
    re.IGNORECASE,
)
#: OCR rows: ``Ks1 PSS Gain [pul 15,`` -- single spaces, a bracketed
#: unit in the description (OCR often breaks the closing bracket).
_OCR_ROW = re.compile(
    r"^\W{0,3}(?P<name>[A-Za-z][A-Za-z0-9_]{0,15})\s+"
    r"(?P<desc>[^\n]*?\[(?P<unit>[^\]\d]{1,8})[\]|lI)]?)\s*\|?\s*"
    r"(?P<value>-?\d+(?:[.,]\d+)?)[,.]?\s*\|?\s*$",
)
_TABLE_HINT = re.compile(r"par[aá]metro|parameter|tabla|ajuste", re.IGNORECASE)
_NOT_NAME = re.compile(r"^(?:figura|tabla|page|pagina|www|tel|fecha|rev|p)$", re.I)


def parse_param_rows(text: str, min_rows: int = 4) -> list[dict[str, Any]]:
    """``[{raw, value, unit, desc, page, ocr}]`` of the text parameter tables.

    A page counts when it mentions a parameter table and has at least
    ``min_rows`` ``NAME [description] value [unit]`` lines.  OCR text
    (``[OCR]`` first line) is read with a looser row pattern and its rows
    carry ``ocr: true``: digits may be misread, check before use."""
    ocr = text.startswith(OCR_MARK)
    row_rx = _OCR_ROW if ocr else _ROW
    out: list[dict[str, Any]] = []
    for page_no, page in enumerate(text.split(PAGE_BREAK), 1):
        if not _TABLE_HINT.search(page):
            continue
        rows = []
        for line in page.splitlines():
            m = row_rx.match(line)
            if not m or _NOT_NAME.match(m.group("name")):
                continue
            rows.append(
                {
                    "raw": m.group("name"),
                    "value": float(m.group("value").replace(",", ".")),
                    "unit": (m.group("unit") or "").strip(),
                    "desc": (m.group("desc") or "").strip(),
                    "page": page_no,
                    "ocr": ocr,
                }
            )
        if len(rows) >= min_rows:
            out.extend(rows)
    return out


def standardise(rows: list[dict[str, Any]], model: str) -> list[dict[str, Any]]:
    """Add ``std`` (standard parameter name) to rows of a standard model."""
    names = {p.upper(): p for p in STANDARD_PARAMS.get(model.upper(), ())}
    out = []
    for r in rows:
        key = re.sub(r"[^A-Z0-9]", "", str(r["raw"]).upper())
        out.append({**r, "std": names.get(key, "")})
    return out
