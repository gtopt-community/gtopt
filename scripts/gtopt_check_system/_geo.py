# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Coordinates: Infotécnica substation sheets (UTM) and centrals list.

* substations: ``subestaciones.json`` (list) + ``subestaciones/<id>.json``
  (technical sheet: Coordenada Este / Norte, Zona o Huso, Región,
  Comuna), converted from UTM (WGS84, southern hemisphere) to latitude /
  longitude with the standard series inverse (no pyproj needed).
* centrals: the ``centrales/extended`` list (``latitud``, ``longitud``,
  ``region_nombre``, ``comuna_nombre``, ``potencia_maxima``).
"""

from __future__ import annotations

import json
import math
import re
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from gtopt_check_system._names import nrm

_A = 6378137.0
_F = 1 / 298.257223563
_K0 = 0.9996


def utm_to_latlon(
    east: float, north: float, zone: int, south: bool = True
) -> tuple[float, float]:
    """WGS84 UTM -> (lat, lon) in degrees."""
    e2 = _F * (2 - _F)
    ep2 = e2 / (1 - e2)
    x = east - 500000.0
    y = north - 10000000.0 if south else north
    m = y / _K0
    mu = m / (_A * (1 - e2 / 4 - 3 * e2**2 / 64 - 5 * e2**3 / 256))
    e1 = (1 - math.sqrt(1 - e2)) / (1 + math.sqrt(1 - e2))
    phi1 = (
        mu
        + (3 * e1 / 2 - 27 * e1**3 / 32) * math.sin(2 * mu)
        + (21 * e1**2 / 16 - 55 * e1**4 / 32) * math.sin(4 * mu)
        + (151 * e1**3 / 96) * math.sin(6 * mu)
        + (1097 * e1**4 / 512) * math.sin(8 * mu)
    )
    n1 = _A / math.sqrt(1 - e2 * math.sin(phi1) ** 2)
    t1 = math.tan(phi1) ** 2
    c1 = ep2 * math.cos(phi1) ** 2
    r1 = _A * (1 - e2) / (1 - e2 * math.sin(phi1) ** 2) ** 1.5
    d = x / (n1 * _K0)
    lat = phi1 - (n1 * math.tan(phi1) / r1) * (
        d**2 / 2
        - (5 + 3 * t1 + 10 * c1 - 4 * c1**2 - 9 * ep2) * d**4 / 24
        + (61 + 90 * t1 + 298 * c1 + 45 * t1**2 - 252 * ep2 - 3 * c1**2) * d**6 / 720
    )
    lon0 = math.radians((zone - 1) * 6 - 180 + 3)
    lon = lon0 + (
        d
        - (1 + 2 * t1 + c1) * d**3 / 6
        + (5 - 2 * c1 + 28 * t1 - 3 * c1**2 + 8 * ep2 + 24 * t1**2) * d**5 / 120
    ) / math.cos(phi1)
    return math.degrees(lat), math.degrees(lon)


def haversine_km(
    a: float | None, b: float | None, c: float | None, d: float | None
) -> float | None:
    """Great-circle distance [km] between (a, b) and (c, d) in degrees."""
    if a is None or b is None or c is None or d is None:
        return None
    p = math.pi / 180
    x = (
        math.sin((c - a) * p / 2) ** 2
        + math.cos(a * p) * math.cos(c * p) * math.sin((d - b) * p / 2) ** 2
    )
    return 2 * 6371 * math.asin(math.sqrt(x))


def _num(s: Any) -> float | None:
    if isinstance(s, (int, float)) and not isinstance(s, bool):
        return float(s)
    if s is None:
        return None
    s = str(s).strip().replace(" ", "")
    if not s:
        return None
    if s.count(",") == 1 and s.count(".") == 0:
        s = s.replace(",", ".")
    elif s.count(".") > 1:
        s = s.replace(".", "")
    elif "," in s and "." in s:
        s = s.replace(".", "").replace(",", ".")
    try:
        return float(s)
    except ValueError:
        return None


@dataclass(frozen=True)
class Place:
    lat: float
    lon: float
    region: str = ""
    comuna: str = ""


def read_substations(api_dir: str | Path) -> dict[str, Place]:
    """Normalised substation name (without ``S/E``) -> :class:`Place`."""
    d = Path(api_dir)
    out: dict[str, Place] = {}
    for s in json.loads((d / "subestaciones.json").read_text(encoding="utf-8")):
        f = d / "subestaciones" / f"{s['id']}.json"
        if not f.exists():
            continue
        vals: dict[str, Any] = {}
        for v in json.loads(f.read_text(encoding="utf-8")).values():
            if isinstance(v, dict) and v.get("nombre_concepto"):
                c = v["nombre_concepto"]
                vals[c] = (
                    v["valor_numerico"]
                    if v.get("valor_numerico") is not None
                    else v.get("valor_texto")
                )
        east, north = (
            _num(vals.get("Coordenada Este")),
            _num(vals.get("Coordenada Norte")),
        )
        zone_txt = next(
            (str(v) for k, v in vals.items() if k.startswith("Zona o Huso")), ""
        )
        m = re.match(r"(\d{2})", zone_txt.strip())
        zone = int(m.group(1)) if m else 19
        if not (east and north and 100000 < east < 900000 and 5e5 < north < 9e6):
            continue
        lat, lon = utm_to_latlon(east, north, zone)
        if -56 < lat < -17 and -76 < lon < -66:
            name = re.sub(r"^S/E\s+", "", str(s["nombre"]))
            out[nrm(name)] = Place(
                lat, lon, str(vals.get("Región") or ""), str(vals.get("Comuna") or "")
            )
    return out


def read_centrals(path: str | Path) -> dict[str, dict[str, Any]]:
    """Central name -> record of the ``centrales/extended`` list."""
    data = json.loads(Path(path).read_text(encoding="utf-8"))
    if isinstance(data, dict):
        data = data.get("results", [])
    return {str(c["nombre"]): c for c in data}
