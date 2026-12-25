# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Line routes -> spans (straight segments between consecutive vertices).

A route comes from one of:

* a dlr2gtopt towers CSV (``line,tower_seq,lat,lon,...``; CEN Infotecnica
  structure lists, OpenStreetMap or a manual trace), one span per pair of
  consecutive towers;
* a gtopt planning JSON: ``Line.waypoints`` (interior route vertices
  ``{lat, lon, ...}`` from ``bus_a`` to ``bus_b``) between the two bus
  positions ``Bus.lat`` / ``Bus.lon``; a line with bus positions and no
  waypoints is the straight ``bus_a -> bus_b`` segment.

All coordinates are WGS84 decimal degrees (EPSG:4326).
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
from typing import Any

from dlr2gtopt._spans import Tower, haversine_m, read_towers, route_towers
from gtopt_shared.case_files import load_case_planning


@dataclass(frozen=True)
class SpanGeom:
    """One straight span ``a -> b`` of ``line`` (``span`` is 1-based)."""

    line: str
    span: int
    lat_a: float
    lon_a: float
    lat_b: float
    lon_b: float

    @property
    def length_m(self) -> float:
        """Great-circle length [m]."""
        return haversine_m(self.lat_a, self.lon_a, self.lat_b, self.lon_b)

    @property
    def mid(self) -> tuple[float, float]:
        """Midpoint (lat, lon)."""
        return (self.lat_a + self.lat_b) / 2, (self.lon_a + self.lon_b) / 2

    def points(self, step_m: float) -> list[tuple[float, float]]:
        """Points every <= ``step_m`` along the span, both ends included."""
        n = max(1, int(self.length_m // step_m) + (self.length_m % step_m > 0))
        return [
            (
                self.lat_a + (self.lat_b - self.lat_a) * k / n,
                self.lon_a + (self.lon_b - self.lon_a) * k / n,
            )
            for k in range(n + 1)
        ]


def spans_from_vertices(
    line: str, vertices: list[tuple[float, float]], min_length_m: float = 1.0
) -> list[SpanGeom]:
    """Spans between consecutive vertices (closer than ``min_length_m`` merged)."""
    towers = [Tower(line, k, lat, lon) for k, (lat, lon) in enumerate(vertices)]
    if not towers:
        return []
    kept = route_towers(towers, min_length_m)[line]
    return [
        SpanGeom(line, k, a.lat, a.lon, b.lat, b.lon)
        for k, (a, b) in enumerate(zip(kept, kept[1:]), start=1)
    ]


def spans_from_towers(path: Path, min_length_m: float = 1.0) -> list[SpanGeom]:
    """Spans of every line in a dlr2gtopt towers CSV."""
    out: list[SpanGeom] = []
    for line, ts in route_towers(read_towers(path), min_length_m).items():
        out += spans_from_vertices(line, [(t.lat, t.lon) for t in ts], 0.0)
    return out


def _geo(item: dict[str, Any]) -> tuple[float, float] | None:
    lat, lon = item.get("lat"), item.get("lon")
    if lat is None or lon is None:
        return None
    return float(lat), float(lon)


def _system(doc: dict[str, Any]) -> dict[str, Any]:
    return dict(doc.get("system", doc))


def spans_from_planning(
    doc: dict[str, Any],
    lines: list[str] | None = None,
    min_length_m: float = 1.0,
) -> tuple[list[SpanGeom], dict[str, dict[str, Any]]]:
    """Spans of the lines of a planning JSON, and each line's JSON item.

    ``lines`` restricts to those names (or uids as text).  Lines whose
    route cannot be built (no waypoints and a bus without position) are
    skipped with their name in the returned item ``{"skipped": True}``.
    """
    system = _system(doc)
    buses: dict[str, tuple[float, float] | None] = {}
    for b in system.get("bus_array", []):
        pos = _geo(b)
        buses[str(b.get("uid"))] = pos
        if b.get("name") is not None:
            buses[str(b["name"])] = pos
    spans: list[SpanGeom] = []
    items: dict[str, dict[str, Any]] = {}
    for ln in system.get("line_array", []):
        name = str(ln.get("name") or ln.get("uid"))
        if lines and name not in lines and str(ln.get("uid")) not in lines:
            continue
        verts = [p for p in (_geo(w) for w in ln.get("waypoints") or []) if p]
        a = buses.get(str(ln.get("bus_a")))
        b = buses.get(str(ln.get("bus_b")))
        route = ([a] if a else []) + verts + ([b] if b else [])
        if len(route) < 2:
            items[name] = {**ln, "skipped": True}
            continue
        items[name] = dict(ln)
        spans += spans_from_vertices(name, route, min_length_m)
    return spans, items


def load_planning(path: Path) -> dict[str, Any]:
    """Read a planning JSON file (with its ``system_files`` merged)."""
    return dict(load_case_planning(path))
