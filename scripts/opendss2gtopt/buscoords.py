# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""OpenDSS ``BusCoords`` -> optional gtopt bus ``lat`` / ``lon``.

OpenDSS bus coordinates are plain ``bus, x, y`` rows in a side file
named by a ``BusCoords <file>`` command.  Their reference system is not
recorded: the IEEE test feeders use an abstract drawing plane, other
feeders use longitude / latitude or UTM metres.  The user therefore
states it with ``--buscoords-crs``:

* ``none`` (default): positions are not written;
* ``lonlat``: ``x`` = longitude, ``y`` = latitude [deg, WGS84];
* ``latlon``: ``x`` = latitude, ``y`` = longitude;
* ``utm:<zone><N|S>`` (e.g. ``utm:19S``): UTM easting / northing [m]
  on WGS84, converted with the standard inverse transverse-Mercator
  series (sub-millimetre over a zone; no pyproj needed).

The positions are map metadata (GUI map view, KMZ / GeoJSON export):
gtopt never reads them, so the LP is the same with or without them.
"""

from __future__ import annotations

import math
import re
from collections.abc import Iterable, Mapping
from pathlib import Path
from typing import Any

import pandas as pd

#: Accepted ``--buscoords-crs`` values (plus ``utm:<zone><N|S>``).
CRS_CHOICES = ("none", "lonlat", "latlon")

_UTM_RE = re.compile(r"^utm:(\d{1,2})([NS])$", re.IGNORECASE)

# WGS84 ellipsoid and UTM constants.
_A = 6_378_137.0
_F = 1.0 / 298.257223563
_K0 = 0.9996
_E0 = 500_000.0
_N0_SOUTH = 10_000_000.0


def check_crs(crs: str) -> str:
    """Return *crs* normalised; raise ``ValueError`` when unknown."""
    low = crs.strip().lower()
    if low in CRS_CHOICES or _UTM_RE.match(low):
        return low
    raise ValueError(
        f"unknown --buscoords-crs {crs!r}: use none, lonlat, latlon or "
        "utm:<zone><N|S> (e.g. utm:19S)"
    )


def utm_to_lonlat(
    easting: float, northing: float, zone: int, south: bool
) -> tuple[float, float]:
    """Inverse UTM on WGS84 (Krüger series to n^4): (lon, lat) [deg]."""
    n = _F / (2.0 - _F)
    big_a = _A / (1.0 + n) * (1.0 + n**2 / 4.0 + n**4 / 64.0)
    beta = (
        n / 2.0 - 2.0 * n**2 / 3.0 + 37.0 * n**3 / 96.0,
        n**2 / 48.0 + n**3 / 15.0,
        17.0 * n**3 / 480.0,
    )
    delta = (
        2.0 * n - 2.0 * n**2 / 3.0 - 2.0 * n**3,
        7.0 * n**2 / 3.0 - 8.0 * n**3 / 5.0,
        56.0 * n**3 / 15.0,
    )
    xi = (northing - (_N0_SOUTH if south else 0.0)) / (_K0 * big_a)
    eta = (easting - _E0) / (_K0 * big_a)
    xi_p = xi - sum(
        b * math.sin(2 * j * xi) * math.cosh(2 * j * eta)
        for j, b in enumerate(beta, start=1)
    )
    eta_p = eta - sum(
        b * math.cos(2 * j * xi) * math.sinh(2 * j * eta)
        for j, b in enumerate(beta, start=1)
    )
    chi = math.asin(math.sin(xi_p) / math.cosh(eta_p))
    lat = chi + sum(d * math.sin(2 * j * chi) for j, d in enumerate(delta, start=1))
    lon0 = math.radians(6 * zone - 183)
    lon = lon0 + math.atan2(math.sinh(eta_p), math.cos(xi_p))
    return math.degrees(lon), math.degrees(lat)


def to_lonlat(x: float, y: float, crs: str) -> tuple[float, float] | None:
    """(lon, lat) of one coordinate pair in *crs*; None when ``none``."""
    crs = check_crs(crs)
    if crs == "none":
        return None
    if crs == "lonlat":
        lon, lat = x, y
    elif crs == "latlon":
        lat, lon = x, y
    else:
        # check_crs accepted "utm:<zone><n|s>" (lower-cased)
        lon, lat = utm_to_lonlat(x, y, int(crs[4:-1]), crs[-1] == "s")
    if not (-90.0 <= lat <= 90.0 and -180.0 <= lon <= 180.0):
        raise ValueError(
            f"bus coordinate ({x}, {y}) is not a WGS84 position under "
            f"--buscoords-crs {crs}"
        )
    return lon, lat


def read_buscoords(path: Path) -> dict[str, tuple[float, float]]:
    """``bus -> (x, y)`` of an OpenDSS bus-coordinate file.

    Rows are ``bus, x, y`` separated by commas and / or blanks; ``!``
    and ``//`` start comments.  Bus names are lower-cased (OpenDSS is
    case-insensitive) and stripped of node suffixes (``650.1.2.3``).
    """
    frame = pd.read_csv(
        path,
        sep=r"[,\s]+",
        engine="python",
        header=None,
        comment="!",
        usecols=[0, 1, 2],
        names=["bus", "x", "y"],
        dtype={"bus": str},
        skip_blank_lines=True,
    )
    frame = frame[~frame["bus"].str.startswith("//")]
    return {
        str(bus).lower().split(".", maxsplit=1)[0]: (float(x), float(y))
        for bus, x, y in frame.itertuples(index=False)
    }


def buscoords_files(commands: Iterable[str], files: Iterable[Path]) -> list[Path]:
    """Files named by ``BusCoords`` commands, resolved like OpenDSS does
    (relative to the folder of a parsed script)."""
    dirs = [Path(f).parent for f in files] or [Path()]
    out: list[Path] = []
    for cmd in commands:
        parts = cmd.split(None, 1)
        # ``BusCoords`` (OpenDSS prefix-matches verbs: ``busc`` is enough)
        if len(parts) != 2 or not parts[0].lower().startswith("busc"):
            continue
        name = parts[1].strip().strip("\"'")
        target = Path(name)
        cands = [target] if target.is_absolute() else [d / target for d in dirs]
        found = next((c for c in cands if c.is_file()), None)
        if found is None:
            raise FileNotFoundError(f"BusCoords file not found: {name}")
        out.append(found)
    return out


def apply_bus_positions(
    planning: Mapping[str, Any],
    coords: Mapping[str, tuple[float, float]],
    crs: str,
    *,
    aliases: Mapping[str, str] | None = None,
) -> int:
    """Write ``lat`` / ``lon`` into the planning's buses; return how many.

    *aliases* maps a gtopt bus that has no coordinate row (e.g. the ideal
    source behind the source impedance) to the bus whose position it
    shares.
    """
    if check_crs(crs) == "none":
        return 0
    placed = 0
    for bus in planning["system"].get("bus_array", []):
        key = str(bus["name"]).lower()
        key = (aliases or {}).get(key, key)
        xy = coords.get(key)
        if xy is None:
            continue
        lonlat = to_lonlat(xy[0], xy[1], crs)
        if lonlat is None:
            continue
        bus["lon"] = round(lonlat[0], 7)
        bus["lat"] = round(lonlat[1], 7)
        placed += 1
    return placed
