# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Inertia constants from Infotécnica (CEN) and the literature.

A machine-data CSV (``--machine-data``) with ``h`` for the synchronous
machines whose DGS export has no inertia, built from the cached
Infotécnica unit sheets (``infotec2gtopt fetch`` fills the cache).  In
order of preference, every row citing where its value comes from:

1. ``infotecnica_h``: the sheet's H of the turbine-generator set
   (concept 2905, s).
2. ``infotecnica_j`` (hydro units only): H of the generator rotor from
   its moment of inertia J (concept 1420, kg m²), the rated speed
   (concept 2998, rpm) and the rated apparent power (concept 1581,
   MVA): ``H = J ω² / (2 S)``.  The turbine is left out (small for
   hydro runners); the row says so.
3. ``typical``: Kundur, *Power System Stability and Control*, Table 3.2
   mid-range: hydraulic units 3.0 s, thermal (2-pole) units 4.0 s; a
   thermal unit's generator-only J value, when there is one, is quoted
   in the note.

Units are matched by name (``ElmSym`` name = Infotécnica unit
``nombre``, accents, case and punctuation ignored); a unit of unknown
technology gets no row and stays reported as incomplete: a thermal
unit without an Infotécnica match (``TER`` alone does not tell a steam
or gas turbine from an engine farm) and combustion engines.  A
``HP`` / ``HE`` / ``HB`` name prefix is taken as hydro.  A J-derived H
outside 1-6 s is kept and the row says so.
"""

from __future__ import annotations

import argparse
import csv
import io
import json
import math
import re
import unicodedata
from collections.abc import Iterable, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from gtopt_shared.atomic_write import write_text_atomic
from gtopt_shared.compressed_open import read_text
from gtopt_shared.infotecnica import cache_key

API = "https://api-infotecnica.coordinador.cl/v1/unidades-generadoras"
H_TG, J_GEN, RPM, S_MAX = 2905, 1420, 2998, 1581
#: "Potencia máxima bruta" [MW] of the unit sheet (general)
P_GROSS = 311
TYPICAL_HYDRO, TYPICAL_THERMAL = 3.0, 4.0
KUNDUR = "Kundur, Power System Stability and Control (1994), Table 3.2"
HYDRO_TECH = ("hidro", "minihidro")
THERMAL_TECH = ("termoelectrica", "cogeneracion")


def norm(text: str) -> str:
    """Accent-, case- and punctuation-free name key."""
    t = unicodedata.normalize("NFKD", text).encode("ascii", "ignore").decode()
    return re.sub(r"[^a-z0-9]", "", t.lower())


def number(value: Any) -> float | None:
    """A sheet value as a positive float (``"8,02"`` -> 8.02)."""
    if isinstance(value, (int, float)):
        out = float(value)
    else:
        text = str(value).strip()
        if "," in text:
            text = text.replace(".", "").replace(",", ".")
        try:
            out = float(text)
        except ValueError:
            return None
    return out if out > 0.0 and math.isfinite(out) else None


@dataclass
class UnitSheet:
    """What the inertia needs from one Infotécnica unit."""

    ident: int
    name: str
    tech: str
    values: dict[int, float]


def _load(cache_dir: Path, path: str) -> Any:
    f = cache_dir / cache_key(path)
    return json.loads(read_text(f)) if f.exists() else None


def load_units(cache_dir: Path) -> dict[str, UnitSheet]:
    """Cached units by normalised name (sheet values by concept id)."""
    data = _load(cache_dir, "/unidades-generadoras/")
    if isinstance(data, dict):
        data = data.get("results", [])
    out: dict[str, UnitSheet] = {}
    for u in data or []:
        vals: dict[int, float] = {}
        for slug in ("general", "generadores"):
            sheet = _load(
                cache_dir, f"/unidades-generadoras/{u['id']}/fichas-tecnicas/{slug}/"
            )
            rows = sheet.values() if isinstance(sheet, dict) else sheet or []
            for r in rows:
                if not isinstance(r, dict) or r.get("id_concepto") is None:
                    continue
                v = r.get("valor_numerico")
                x = number(v if v is not None else r.get("valor_texto"))
                if x is not None:
                    vals[int(r["id_concepto"])] = x
        out[norm(str(u.get("nombre") or ""))] = UnitSheet(
            ident=int(u["id"]),
            name=str(u.get("nombre") or ""),
            tech=norm(str(u.get("tipo_tecnologia_nombre") or "")),
            values=vals,
        )
    return out


def h_from_j(j_kgm2: float, rpm: float, s_mva: float) -> float:
    """Stored rotor energy at rated speed over the rating, s."""
    w = 2.0 * math.pi * rpm / 60.0
    return j_kgm2 * w * w / (2.0 * s_mva * 1e6)


def _kind(name: str, unit: UnitSheet | None) -> str:
    tech = unit.tech if unit else ""
    if tech.startswith(HYDRO_TECH) or (not tech and re.match(r"H[PEB] ", name)):
        return "hydro"
    if tech.startswith(THERMAL_TECH) and "motor" not in tech:
        return "thermal"
    return ""


def inertia_row(name: str, unit: UnitSheet | None) -> dict[str, str] | None:
    """``{name, h, source}`` of one machine (``None`` = nothing usable)."""
    url = f"{API}/{unit.ident}/fichas-tecnicas/generadores/" if unit else ""
    if unit and H_TG in unit.values:
        return {
            "name": name,
            "h": f"{unit.values[H_TG]:.6g}",
            "source": f"infotecnica_h: H turbine-generator (concept {H_TG}) of "
            f"'{unit.name}', {url}",
        }
    kind = _kind(name, unit)
    j_h = None
    if unit and all(c in unit.values for c in (J_GEN, RPM, S_MAX)):
        v = unit.values
        j_h = h_from_j(v[J_GEN], v[RPM], v[S_MAX])
        note = (
            f"J {v[J_GEN]:.6g} kg m2 at {v[RPM]:.6g} rpm, {v[S_MAX]:.6g} MVA "
            f"(concepts {J_GEN}/{RPM}/{S_MAX}) of '{unit.name}', {url}"
        )
        if kind == "hydro":
            odd = "" if 1.0 <= j_h <= 6.0 else "outside 1-6 s, check; "
            return {
                "name": name,
                "h": f"{j_h:.6g}",
                "source": f"infotecnica_j: {odd}generator rotor only, turbine "
                f"left out; {note}",
            }
    if kind == "hydro":
        return {
            "name": name,
            "h": f"{TYPICAL_HYDRO:g}",
            "source": f"typical: hydraulic unit, {KUNDUR}",
        }
    if kind == "thermal":
        extra = f"; generator-only J gives {j_h:.3g} s" if j_h else ""
        return {
            "name": name,
            "h": f"{TYPICAL_THERMAL:g}",
            "source": f"typical: thermal 2-pole unit, {KUNDUR}{extra}",
        }
    return None


def missing_h(sidecar: dict[str, Any]) -> list[str]:
    """Machines a pf2gtopt side-car reports without an exported H."""
    return [
        u
        for rec in sidecar.get("unmapped_array", [])
        if "h not exported" in str(rec.get("reason") or "")
        for u in rec.get("units") or []
    ]


def build_rows(
    names: Iterable[str], units: dict[str, UnitSheet]
) -> tuple[list[dict[str, str]], list[str]]:
    """Machine-data rows and the names left without one."""
    rows: list[dict[str, str]] = []
    left: list[str] = []
    for n in names:
        row = inertia_row(n, units.get(norm(n)))
        if row is None:
            left.append(n)
        else:
            rows.append(row)
    return rows, left


def machine_names(sidecar: dict[str, Any]) -> list[str]:
    """Names of the machine records of a side-car."""
    return [
        str(r["name"])
        for arr in ("genrou_array", "gensal_array", "gencls_array", "sixth_array")
        for r in sidecar.get(arr, [])
    ]


def turbine_rows(
    names: Iterable[str], units: dict[str, UnitSheet]
) -> list[dict[str, str]]:
    """``{name, p_max_mw, source}``: the sheet's maximum gross power."""
    rows: list[dict[str, str]] = []
    for n in names:
        unit = units.get(norm(n))
        if unit is None or P_GROSS not in unit.values:
            continue
        rows.append(
            {
                "name": n,
                "p_max_mw": f"{unit.values[P_GROSS]:.6g}",
                "source": f"infotecnica: maximum gross power (concept {P_GROSS}) "
                f"of '{unit.name}', {API}/{unit.ident}/fichas-tecnicas/general/",
            }
        )
    return rows


def to_csv(
    rows: Sequence[dict[str, str]], fields: Sequence[str] = ("name", "h", "source")
) -> str:
    """The machine-data CSV text."""
    buf = io.StringIO()
    w = csv.DictWriter(buf, fieldnames=list(fields), lineterminator="\n")
    w.writeheader()
    w.writerows(rows)
    return buf.getvalue()


def main(argv: Sequence[str] | None = None) -> int:
    """CLI: ``python -m pf2gtopt.inertia --cache-dir C --dyn X.dyn.json -o h.csv``."""
    ap = argparse.ArgumentParser(prog="pf2gtopt-inertia", description=__doc__)
    ap.add_argument("--cache-dir", required=True, type=Path)
    ap.add_argument("--dyn", required=True, type=Path, help="pf2gtopt side-car")
    ap.add_argument("-o", "--output", required=True, type=Path)
    ap.add_argument(
        "--turbine-out",
        type=Path,
        default=None,
        help="also write name, p_max_mw, source of every machine (the sheet's "
        "maximum gross power) for pf2gtopt.controllers --turbine-rating",
    )
    a = ap.parse_args(argv)
    side = json.loads(read_text(a.dyn))
    names = missing_h(side)
    units = load_units(a.cache_dir)
    rows, left = build_rows(names, units)
    write_text_atomic(a.output, to_csv(rows))
    if a.turbine_out is not None:
        write_text_atomic(
            a.turbine_out,
            to_csv(
                turbine_rows([*machine_names(side), *names], units),
                ("name", "p_max_mw", "source"),
            ),
        )
    kinds: dict[str, int] = {}
    for r in rows:
        k = r["source"].split(":", 1)[0]
        kinds[k] = kinds.get(k, 0) + 1
    print(json.dumps({"machines": len(names), "rows": kinds, "left": left}))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
