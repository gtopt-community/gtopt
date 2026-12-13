# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Line routes (``Line.waypoints``): tower lists, spans and exports.

``Line.waypoints`` is the route (trace) of a line: the interior vertices
from ``bus_a`` to ``bus_b`` in tower sequence (the endpoints are the bus
positions), each ``{"lat", "lon"}`` -- WGS84 / EPSG:4326 decimal degrees
-- plus optional ``kind`` (``"point"`` default | ``"tower"``), ``name``,
``elevation`` (ground, m a.s.l.), ``structure_type``, ``attachment`` and
``structure_height`` (m above ground); see ``docs/input-data.md`` §3.0
and ``include/gtopt/geo_point.hpp``.  The tower fields carry the names of
the DLR tower model (:class:`dlr2gtopt._spans.Tower`).  Map metadata only:
the LP never reads it.

* :func:`read_tower_csv` -- tower CSV (``csv`` library) -> waypoints;
* :func:`span_segments` -- per-span segments (consecutive towers) with
  length, midpoint and axis azimuth, numbered as dlr2gtopt numbers spans
  (span k joins towers k and k+1); :func:`path_segments` does the same
  for every segment of the full ``bus_a -> waypoints -> bus_b`` path;
* :func:`line_path`, :func:`to_wkt`, :func:`geojson_geometry`,
  :func:`pandapower_geo` -- exports.  Our JSON names ``lat`` / ``lon``
  explicitly; every export here is lon-first (WKT, GeoJSON, pandapower,
  PyPSA), 2-D (RFC 7946's third coordinate is ellipsoidal height, not our
  a.s.l. ground elevation), and in EPSG:4326 (:data:`SRID`).
"""

from __future__ import annotations

import csv
import json
import math
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

#: CRS of every gtopt geo field (write it on export: PyPSA ``srid``,
#: CIM ``crsUrn``).
SRID = 4326
CRS_URN = "urn:ogc:def:crs:EPSG::4326"
EARTH_RADIUS_M = 6_371_008.8

#: Optional tower attributes of a waypoint: name -> type.
TOWER_FIELDS: dict[str, type] = {
    "name": str,
    "elevation": float,
    "structure_type": str,
    "attachment": float,
    "structure_height": float,
}

LatLon = tuple[float, float]


# ---------------------------------------------------------------------------
# Tower CSV -> waypoints
# ---------------------------------------------------------------------------


def _number(value: str, column: str, row: int) -> float:
    try:
        out = float(value)
    except ValueError as exc:
        raise ValueError(f"row {row}: {column} = {value!r} is not a number") from exc
    if not math.isfinite(out):
        raise ValueError(f"row {row}: {column} = {value!r} is not finite")
    return out


def tower_vertex(row: Mapping[str, Any], row_number: int = 0) -> dict[str, Any]:
    """Waypoint (``kind: "tower"``) of one tower-list row.

    Empty cells are left out; ``lat`` / ``lon`` are required and must be
    a valid WGS84 position; heights above ground must be >= 0.
    """
    lat = _number(str(row.get("lat") or "").strip(), "lat", row_number)
    lon = _number(str(row.get("lon") or "").strip(), "lon", row_number)
    if not (-90.0 <= lat <= 90.0 and -180.0 <= lon <= 180.0):
        raise ValueError(
            f"row {row_number}: invalid WGS84 position lat={lat} lon={lon}"
        )
    vertex: dict[str, Any] = {"lat": lat, "lon": lon, "kind": "tower"}
    for field, kind in TOWER_FIELDS.items():
        raw = str(row.get(field) or "").strip()
        if not raw:
            continue
        vertex[field] = _number(raw, field, row_number) if kind is float else raw
    for field in ("attachment", "structure_height"):
        if vertex.get(field, 0.0) < 0.0:
            raise ValueError(
                f"row {row_number}: {field} = {vertex[field]} must be >= 0"
            )
    return vertex


def waypoints_from_rows(
    rows: Iterable[Mapping[str, Any]],
) -> dict[str, list[dict[str, Any]]]:
    """Waypoints per line (``line`` column; ``""`` without it), in ``seq``
    order when a ``seq`` column is given, else in row order."""
    keyed: dict[str, list[tuple[float, int, dict[str, Any]]]] = {}
    for n, row in enumerate(rows, start=2):  # row 1 is the header
        line = str(row.get("line") or "").strip()
        seq_raw = str(row.get("seq") or "").strip()
        seq = _number(seq_raw, "seq", n) if seq_raw else float(n)
        keyed.setdefault(line, []).append((seq, n, tower_vertex(row, n)))
    return {
        line: [v for _, _, v in sorted(items, key=lambda t: (t[0], t[1]))]
        for line, items in keyed.items()
    }


def read_tower_csv(path: str | Path) -> dict[str, list[dict[str, Any]]]:
    """Waypoints per line of the tower CSV at *path*: header ``lat,lon``
    plus any of ``line``, ``seq`` and :data:`TOWER_FIELDS`."""
    with Path(path).open(newline="", encoding="utf-8-sig") as fh:
        reader = csv.DictReader(fh)
        missing = {"lat", "lon"} - set(reader.fieldnames or ())
        if missing:
            raise ValueError(f"{path}: missing column(s) {', '.join(sorted(missing))}")
        return waypoints_from_rows(reader)


# ---------------------------------------------------------------------------
# Geometry
# ---------------------------------------------------------------------------


def _valid(v: Any) -> bool:
    if not isinstance(v, Mapping):
        return False
    lat, lon = v.get("lat"), v.get("lon")
    if isinstance(lat, bool) or isinstance(lon, bool):
        return False
    if not isinstance(lat, (int, float)) or not isinstance(lon, (int, float)):
        return False
    return -90.0 <= lat <= 90.0 and -180.0 <= lon <= 180.0


def is_tower(v: Mapping[str, Any]) -> bool:
    """True for a waypoint of kind ``tower`` (case-insensitive)."""
    kind = v.get("kind")
    return isinstance(kind, str) and kind.strip().lower() == "tower"


def haversine_m(a: LatLon, b: LatLon) -> float:
    """Great-circle distance [m] between two ``(lat, lon)``."""
    p1, p2 = math.radians(a[0]), math.radians(b[0])
    dp, dl = p2 - p1, math.radians(b[1] - a[1])
    h = math.sin(dp / 2) ** 2 + math.cos(p1) * math.cos(p2) * math.sin(dl / 2) ** 2
    return 2 * EARTH_RADIUS_M * math.asin(math.sqrt(h))


def bearing_deg(a: LatLon, b: LatLon) -> float:
    """Initial bearing from *a* to *b* [deg from North, 0-360)."""
    p1, p2 = math.radians(a[0]), math.radians(b[0])
    dl = math.radians(b[1] - a[1])
    y = math.sin(dl) * math.cos(p2)
    x = math.cos(p1) * math.sin(p2) - math.sin(p1) * math.cos(p2) * math.cos(dl)
    return math.degrees(math.atan2(y, x)) % 360.0


@dataclass(frozen=True)
class Segment:
    """One straight segment of a line route."""

    seq: int  #: 1-based: span k joins towers k and k+1 (dlr2gtopt numbering)
    start: LatLon
    end: LatLon
    length_m: float
    midpoint: LatLon  #: arithmetic mean of the ends (spans are short)
    azimuth: float  #: axis bearing [deg from North, 0-180)
    chainage_km: float  #: distance from the first vertex to the midpoint
    start_name: str | None = None
    end_name: str | None = None


def _segments(points: Sequence[tuple[LatLon, str | None]]) -> list[Segment]:
    out = []
    chain = 0.0
    for k, ((a, na), (b, nb)) in enumerate(zip(points, points[1:]), start=1):
        length = haversine_m(a, b)
        out.append(
            Segment(
                seq=k,
                start=a,
                end=b,
                length_m=length,
                midpoint=((a[0] + b[0]) / 2, (a[1] + b[1]) / 2),
                azimuth=bearing_deg(a, b) % 180.0,
                chainage_km=(chain + length / 2) / 1000.0,
                start_name=na,
                end_name=nb,
            )
        )
        chain += length
    return out


def span_segments(waypoints: Iterable[Any]) -> list[Segment]:
    """Spans between consecutive towers of *waypoints* (plain points and
    invalid vertices skipped), numbered like dlr2gtopt and the C++
    ``CriticalSpan.span`` link."""
    towers = [
        ((float(v["lat"]), float(v["lon"])), v.get("name"))
        for v in waypoints
        if _valid(v) and is_tower(v)
    ]
    return _segments(towers)


def line_path(
    bus_a: LatLon | None, waypoints: Iterable[Any], bus_b: LatLon | None
) -> list[LatLon]:
    """Full route: *bus_a*, the valid waypoints, *bus_b* (each end only
    when given)."""
    inner = [(float(v["lat"]), float(v["lon"])) for v in waypoints if _valid(v)]
    return [*([bus_a] if bus_a else []), *inner, *([bus_b] if bus_b else [])]


def path_segments(path: Sequence[LatLon]) -> list[Segment]:
    """Every segment of a :func:`line_path` (bus ends included)."""
    return _segments([(p, None) for p in path])


def to_wkt(path: Sequence[LatLon], digits: int = 7) -> str:
    """WKT ``LINESTRING`` of *path* (lon-first, EPSG:4326, as PyPSA-Eur's
    ``geometry`` column); ``LINESTRING EMPTY`` for fewer than 2 points."""
    if len(path) < 2:
        return "LINESTRING EMPTY"
    return (
        "LINESTRING ("
        + ", ".join(f"{round(lon, digits)} {round(lat, digits)}" for lat, lon in path)
        + ")"
    )


def geojson_geometry(path: Sequence[LatLon], digits: int = 7) -> dict[str, Any]:
    """RFC 7946 LineString of *path*: 2-D ``[lon, lat]`` coordinates."""
    return {
        "type": "LineString",
        "coordinates": [[round(lon, digits), round(lat, digits)] for lat, lon in path],
    }


def pandapower_geo(path: Sequence[LatLon], digits: int = 7) -> str:
    """pandapower 3 ``line.geo`` value: the GeoJSON geometry as a string."""
    return json.dumps(geojson_geometry(path, digits), separators=(",", ":"))
