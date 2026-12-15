# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Geographic view of a gtopt case: GeoJSON, layout checks, KMZ, tiles.

Positions follow the gtopt convention (``include/gtopt/geo_point.hpp``,
``docs/input-data.md`` §3.0): optional WGS84 ``lat`` / ``lon`` decimal
degrees on buses and point elements, optional ``waypoints`` on lines:
the interior ``{lat, lon, ...}`` vertices of the route from ``bus_a`` to
``bus_b``, each a plain point or a tower (``kind: "tower"``).  A point element without a
position is drawn at its connection point (bus, generator or junction);
a line runs from its ``bus_a`` position through its waypoints to its
``bus_b`` position (2-D, ``[lon, lat]``), and every tower becomes a
``tower`` Point feature carrying the vertex's own attributes.

Everything here is presentation: it reads the case, it never changes it.

* :func:`case_geojson` -- a GeoJSON ``FeatureCollection`` of the case
  (WGS84, ``[lon, lat]`` order as RFC 7946 requires) with per-feature
  ``kind``, element data, island / feeder ids and layout issues;
* :func:`layout_checks` -- elements without a position, invalid
  coordinates, islands, loops in radial (distribution) parts and lines
  whose impedance per km is inconsistent with their geographic length;
* :func:`to_kmz` -- the same collection as a Google Earth KMZ (one
  folder per element kind, styles by voltage / technology);
* :func:`tile_layers` -- the configurable base-map tile sources and
  their licences (see :data:`TILE_PRESETS`).
"""

from __future__ import annotations

import io
import json
import math
import os
import statistics
import zipfile
from collections import defaultdict
from collections.abc import Iterable, Mapping, Sequence
from pathlib import Path
from typing import Any
from urllib.parse import urlsplit

EARTH_RADIUS_M = 6_371_008.8

#: Point element arrays: (array, kind, fallback reference field, fallback kind).
POINT_ARRAYS: tuple[tuple[str, str, str, str], ...] = (
    ("generator_array", "generator", "bus", "bus"),
    ("demand_array", "demand", "bus", "bus"),
    ("battery_array", "battery", "bus", "bus"),
    ("capacitor_array", "capacitor", "bus", "bus"),
    ("junction_array", "junction", "", ""),
    ("reservoir_array", "reservoir", "junction", "junction"),
    ("turbine_array", "turbine", "generator", "generator"),
)

#: Default upper voltage [kV] of the distribution (radial) part.
DIST_KV_MAX = 36.0

#: Voltage classes (lower bound kV, colour): the OpenInfraMap palette.
VOLTAGE_CLASSES: tuple[tuple[float, str], ...] = (
    (550.0, "#00c1cf"),
    (330.0, "#b54eb2"),
    (220.0, "#c73030"),
    (132.0, "#b55d00"),
    (52.0, "#b59f10"),
    (25.0, "#55b555"),
    (10.0, "#6e97b8"),
    (0.0, "#7a7a85"),
)

#: Generator technology keywords (matched in ``type`` / ``name``) -> colour.
TECHNOLOGY_COLOURS: tuple[tuple[str, str, str], ...] = (
    ("hydro", "hydro", "#1f6fd1"),
    ("solar", "solar", "#f2c200"),
    ("pv", "solar", "#f2c200"),
    ("wind", "wind", "#29a39b"),
    ("eol", "wind", "#29a39b"),
    ("geotherm", "geothermal", "#a0522d"),
    ("nuclear", "nuclear", "#7b3fa0"),
    ("coal", "coal", "#3b3b3b"),
    ("carbon", "coal", "#3b3b3b"),
    ("gas", "gas", "#e07b00"),
    ("gnl", "gas", "#e07b00"),
    ("lng", "gas", "#e07b00"),
    ("diesel", "oil", "#8b5a2b"),
    ("oil", "oil", "#8b5a2b"),
    ("biomass", "biomass", "#5d8a2c"),
    ("import", "import", "#888888"),
)

#: Colour of each point kind on the map and in the KMZ.
KIND_COLOURS: dict[str, str] = {
    "bus": "#222222",
    "generator": "#e07b00",
    "demand": "#b0005b",
    "battery": "#2e9e44",
    "capacitor": "#5a5ad6",
    "junction": "#1f6fd1",
    "reservoir": "#0b4f9c",
    "turbine": "#1f6fd1",
    "line": "#555555",
    "transformer": "#9c27b0",
    "tower": "#37474f",
}

#: Line attribute holding the route (trace) of a line.
ROUTE_KEY = "waypoints"
#: Vertex keys that are geometry, not tower attributes.
_VERTEX_GEOMETRY = frozenset(("lat", "lon", "kind"))

# ---------------------------------------------------------------------------
# Tile sources
# ---------------------------------------------------------------------------

#: Built-in base layers.  Licences checked 2026-12-04:
#:
#: * ``osm`` -- OpenStreetMap standard tiles: data ODbL, tiles CC BY-SA;
#:   usage policy https://operations.osmfoundation.org/policies/tiles/
#:   (attribution visible, browser Referer kept, no prefetch / bulk /
#:   offline use, no caching proxy).  Fetched by the browser on demand.
#: * ``s2cloudless_2016`` -- EOX Sentinel-2 cloudless **2016** mosaic,
#:   CC BY 4.0 (commercial use allowed with attribution; layer
#:   ``s2cloudless_3857`` of https://tiles.maps.eox.at WMTS).  The 2017+
#:   mosaics are CC BY-NC-SA 4.0 and are not enabled by default.
#: * ``s2cloudless_latest`` -- EOX 2025 mosaic, CC BY-NC-SA 4.0:
#:   NON-COMMERCIAL use only (EOX commercial licence otherwise).
#: * ``esri_imagery`` -- Esri World Imagery: Esri terms of use, Esri
#:   attribution required; use outside ArcGIS may need an ArcGIS account
#:   (check the terms for your use).  Not enabled by default.
#: * ``opentopomap`` -- OpenTopoMap, CC BY-SA 3.0 (fair use, no bulk).
#: * ``none`` -- no tiles at all (offline / private networks).
TILE_PRESETS: dict[str, dict[str, Any]] = {
    "osm": {
        "name": "OpenStreetMap",
        "url": "https://tile.openstreetmap.org/{z}/{x}/{y}.png",
        "attribution": "&copy; <a href='https://www.openstreetmap.org/copyright'>"
        "OpenStreetMap</a> contributors",
        "max_zoom": 19,
        "kind": "map",
        "licence": "ODbL data / CC BY-SA tiles; OSMF tile usage policy",
    },
    "s2cloudless_2016": {
        "name": "Satellite: Sentinel-2 cloudless 2016 (EOX, CC BY 4.0)",
        "url": "https://tiles.maps.eox.at/wmts/1.0.0/s2cloudless_3857/default/g/{z}/{y}/{x}.jpg",
        "attribution": "<a href='https://cloudless.eox.at'>Sentinel-2 cloudless</a> "
        "by EOX IT Services GmbH (Contains modified Copernicus Sentinel data 2016)",
        "max_zoom": 15,
        "kind": "satellite",
        "licence": "CC BY 4.0",
    },
    "s2cloudless_latest": {
        "name": "Satellite: Sentinel-2 cloudless 2025 (EOX, non-commercial)",
        "url": "https://tiles.maps.eox.at/wmts/1.0.0/s2cloudless-2025_3857/default/"
        "GoogleMapsCompatible/{z}/{y}/{x}.jpg",
        "attribution": "EOxCloudless <a href='https://cloudless.eox.at'>"
        "https://cloudless.eox.at</a> by EOX IT Services GmbH (Contains modified "
        "Copernicus Sentinel data 2025), CC BY-NC-SA 4.0",
        "max_zoom": 15,
        "kind": "satellite",
        "licence": "CC BY-NC-SA 4.0 (non-commercial only)",
    },
    "esri_imagery": {
        "name": "Satellite: Esri World Imagery",
        "url": "https://server.arcgisonline.com/ArcGIS/rest/services/"
        "World_Imagery/MapServer/tile/{z}/{y}/{x}",
        "attribution": "Powered by Esri | Source: Esri, Maxar, Earthstar Geographics, "
        "and the GIS User Community",
        "max_zoom": 19,
        "kind": "satellite",
        "licence": "Esri terms of use (attribution required; check your use case)",
    },
    "opentopomap": {
        "name": "OpenTopoMap",
        "url": "https://tile.opentopomap.org/{z}/{x}/{y}.png",
        "attribution": "Map data &copy; OpenStreetMap contributors, SRTM | Map style "
        "&copy; <a href='https://opentopomap.org'>OpenTopoMap</a> (CC BY-SA)",
        "max_zoom": 17,
        "kind": "map",
        "licence": "CC BY-SA 3.0",
    },
}

#: Presets offered when ``GTOPT_GUI_TILE_LAYERS`` is unset.
DEFAULT_TILE_LAYERS = ("osm", "s2cloudless_2016")
TILE_LAYERS_ENV = "GTOPT_GUI_TILE_LAYERS"
TILES_ENV = "GTOPT_GUI_TILES"
_NONE_LAYER: dict[str, Any] = {
    "id": "none",
    "name": "No base map (offline)",
    "url": "",
    "attribution": "",
    "max_zoom": 22,
    "kind": "none",
    "licence": "",
}


def _layer_ok(layer: Mapping[str, Any]) -> bool:
    url = str(layer.get("url", ""))
    parts = urlsplit(url.replace("{", "").replace("}", ""))
    return parts.scheme in ("https", "http") and bool(parts.netloc) and bool(layer.get("name"))


def tile_layers(environ: Mapping[str, str] | None = None) -> list[dict[str, Any]]:
    """The base layers the map offers, ``none`` (no tiles) always last.

    ``GTOPT_GUI_TILES=off`` disables every remote layer.
    ``GTOPT_GUI_TILE_LAYERS`` is a comma list of :data:`TILE_PRESETS`
    names and / or paths of JSON files holding a list of custom layers
    ``{"id", "name", "url", "attribution", "max_zoom", "licence"}``
    (e.g. a self-hosted tile server for offline use).
    """
    env = os.environ if environ is None else environ
    if env.get(TILES_ENV, "").strip().lower() in ("off", "0", "false", "no"):
        return [dict(_NONE_LAYER)]
    spec = env.get(TILE_LAYERS_ENV, "").strip()
    items = [s.strip() for s in spec.split(",") if s.strip()] if spec else list(DEFAULT_TILE_LAYERS)
    out: list[dict[str, Any]] = []
    for item in items:
        if item in TILE_PRESETS:
            out.append({"id": item, **TILE_PRESETS[item]})
            continue
        path = Path(item)
        try:
            custom = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            continue
        for i, layer in enumerate(custom if isinstance(custom, list) else [custom]):
            if isinstance(layer, dict) and _layer_ok(layer):
                out.append(
                    {
                        "id": str(layer.get("id", f"{path.stem}_{i}")),
                        "name": str(layer["name"]),
                        "url": str(layer["url"]),
                        "attribution": str(layer.get("attribution", "")),
                        "max_zoom": int(layer.get("max_zoom", 19)),
                        "kind": str(layer.get("kind", "map")),
                        "licence": str(layer.get("licence", "")),
                    }
                )
    out.append(dict(_NONE_LAYER))
    return out


def tile_origins(layers: Iterable[Mapping[str, Any]]) -> list[str]:
    """``scheme://host`` of every tile layer (for the CSP ``img-src``)."""
    origins = []
    for layer in layers:
        url = str(layer.get("url", ""))
        if not url:
            continue
        parts = urlsplit(url.replace("{", "").replace("}", ""))
        if parts.scheme in ("https", "http") and parts.netloc:
            origin = f"{parts.scheme}://{parts.netloc}"
            if origin not in origins:
                origins.append(origin)
    return origins


# ---------------------------------------------------------------------------
# Geometry helpers
# ---------------------------------------------------------------------------


def valid_position(lat: Any, lon: Any) -> bool:
    """True for a finite WGS84 (lat, lon) pair in decimal degrees."""
    if isinstance(lat, bool) or isinstance(lon, bool):
        return False
    if not isinstance(lat, (int, float)) or not isinstance(lon, (int, float)):
        return False
    return math.isfinite(lat) and math.isfinite(lon) and -90 <= lat <= 90 and -180 <= lon <= 180


def haversine_m(lat1: float, lon1: float, lat2: float, lon2: float) -> float:
    """Great-circle distance [m] between two WGS84 points."""
    p1, p2 = math.radians(lat1), math.radians(lat2)
    dp, dl = p2 - p1, math.radians(lon2 - lon1)
    a = math.sin(dp / 2) ** 2 + math.cos(p1) * math.cos(p2) * math.sin(dl / 2) ** 2
    return 2.0 * EARTH_RADIUS_M * math.asin(min(1.0, math.sqrt(a)))


def path_length_km(path: Sequence[tuple[float, float]]) -> float:
    """Length [km] of a (lat, lon) polyline."""
    return (
        sum(haversine_m(a[0], a[1], b[0], b[1]) for a, b in zip(path, path[1:], strict=False))
        / 1000.0
    )


def _scalar(value: Any) -> float | None:
    """A plain number (first element of a 1-element schedule), else None."""
    while isinstance(value, list) and len(value) == 1:
        value = value[0]
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return float(value) if math.isfinite(value) else None


def _active(el: Mapping[str, Any]) -> bool:
    raw = el.get("active")
    while isinstance(raw, list) and len(raw) == 1:
        raw = raw[0]
    if isinstance(raw, bool):  # gtopt accepts ``active: true/false``
        return raw
    flag = _scalar(raw)
    return flag is None or flag != 0.0


def voltage_colour(kv: float | None) -> str:
    """Line / bus colour of a voltage class (OpenInfraMap palette)."""
    kv = kv or 0.0
    return next(colour for low, colour in VOLTAGE_CLASSES if kv >= low)


def technology(gen: Mapping[str, Any]) -> tuple[str, str]:
    """(technology, colour) of a generator from its ``type`` / ``name``."""
    text = f"{gen.get('type') or ''} {gen.get('name') or ''}".lower()
    for key, tech, colour in TECHNOLOGY_COLOURS:
        if key in text:
            return tech, colour
    return "other", KIND_COLOURS["generator"]


class _Index:
    """Elements of one array by uid and by name."""

    def __init__(self, items: Iterable[Mapping[str, Any]]) -> None:
        self.by_key: dict[Any, Mapping[str, Any]] = {}
        for el in items:
            if "uid" in el:
                self.by_key[el["uid"]] = el
                self.by_key[str(el["uid"])] = el
            if "name" in el:
                self.by_key[str(el["name"])] = el

    def get(self, ref: Any) -> Mapping[str, Any] | None:
        if ref is None or isinstance(ref, (list, dict)):
            return None
        return self.by_key.get(ref) or self.by_key.get(str(ref))


def _own(el: Mapping[str, Any]) -> tuple[float, float] | None:
    lat: Any = el.get("lat")
    lon: Any = el.get("lon")
    return (float(lat), float(lon)) if valid_position(lat, lon) else None


# ---------------------------------------------------------------------------
# Topology checks
# ---------------------------------------------------------------------------


class _DisjointSet:
    def __init__(self) -> None:
        self.parent: dict[Any, Any] = {}

    def find(self, x: Any) -> Any:
        self.parent.setdefault(x, x)
        while self.parent[x] != x:
            self.parent[x] = self.parent[self.parent[x]]
            x = self.parent[x]
        return x

    def union(self, a: Any, b: Any) -> bool:
        ra, rb = self.find(a), self.find(b)
        if ra == rb:
            return False
        self.parent[ra] = rb
        return True


def _bus_key(buses: _Index, ref: Any) -> Any:
    bus = buses.get(ref)
    return bus.get("uid", bus.get("name")) if bus is not None else None


def _in_service(line: Mapping[str, Any]) -> bool:
    if not _active(line):
        return False
    flag = line.get("in_service")
    if isinstance(flag, bool):
        return flag
    value = _scalar(flag)
    return value is None or value != 0.0


def _truthy(value: Any) -> bool:
    if isinstance(value, bool):
        return value
    number = _scalar(value)
    return number is not None and number != 0.0


def _is_transformer(line: Mapping[str, Any], kv_a: float | None, kv_b: float | None) -> bool:
    if str(line.get("type") or "").lower() == "transformer":
        return True
    if line.get("tap_ratio") is not None or line.get("tap_ratio_min") is not None:
        return True
    return bool(kv_a and kv_b and abs(kv_a - kv_b) > 1e-6)


def _distribution_bus(bus: Mapping[str, Any], dist_kv_max: float) -> bool:
    if bus.get("ldf_radial") is False:
        return False
    model = str(bus.get("network_model") or "").lower()
    if model == "dc":
        return False
    if model == "lindistflow":
        return True
    kv = _scalar(bus.get("voltage"))
    return kv is not None and kv <= dist_kv_max


def _find_cycle_edges(
    nodes: Iterable[Any], edges: Sequence[tuple[Any, Any, int]]
) -> list[list[int]]:
    """Line indices of independent cycles (one per extra edge) via a DFS
    spanning forest: each non-tree edge closes one loop."""
    adj: dict[Any, list[tuple[Any, int]]] = defaultdict(list)
    for a, b, idx in edges:
        adj[a].append((b, idx))
        adj[b].append((a, idx))
    parent: dict[Any, tuple[Any, int] | None] = {}
    depth: dict[Any, int] = {}
    tree_edges: set[int] = set()
    for root in nodes:
        if root in parent:
            continue
        parent[root] = None
        depth[root] = 0
        stack = [root]
        while stack:
            u = stack.pop()
            for v, idx in adj[u]:
                if v not in parent:
                    parent[v] = (u, idx)
                    depth[v] = depth[u] + 1
                    tree_edges.add(idx)
                    stack.append(v)
    loops = []
    for a, b, idx in edges:
        if idx in tree_edges:
            continue
        path = [idx]
        u, v = a, b
        while u != v:
            if depth[u] < depth[v]:
                u, v = v, u
            step = parent[u]
            if step is None:  # u is a root: a and b are in one tree, unreachable
                break
            path.append(step[1])
            u = step[0]
        loops.append(sorted(set(path)))
    return loops


def layout_checks(  # pylint: disable=too-many-locals,too-many-branches,too-many-statements
    system: Mapping[str, Any], *, dist_kv_max: float = DIST_KV_MAX, length_factor: float = 4.0
) -> dict[str, Any]:
    """Layout diagnostics of a case (see the module docstring).

    Returns ``{"unplaced": [...], "invalid": [...], "islands": [...],
    "radial_loops": [...], "length_outliers": [...], "feeders": [...],
    "bus_island": {key: id}, "bus_feeder": {key: id}, "summary": {...}}``.
    """
    buses_list = [b for b in system.get("bus_array", []) if isinstance(b, dict)]
    lines_list = [ln for ln in system.get("line_array", []) if isinstance(ln, dict)]
    buses = _Index(buses_list)
    invalid = []
    unplaced = []
    for bus in buses_list:
        lat, lon = bus.get("lat"), bus.get("lon")
        if lat is None and lon is None:
            unplaced.append({"kind": "bus", "name": bus.get("name"), "uid": bus.get("uid")})
        elif not valid_position(lat, lon):
            invalid.append(
                {
                    "kind": "bus",
                    "name": bus.get("name"),
                    "uid": bus.get("uid"),
                    "lat": lat,
                    "lon": lon,
                }
            )
    for line in lines_list:
        for i, vertex in enumerate(_route_list(line)):
            if not isinstance(vertex, dict) or not valid_position(
                vertex.get("lat"), vertex.get("lon")
            ):
                invalid.append(
                    {
                        "kind": "line",
                        "name": line.get("name"),
                        "uid": line.get("uid"),
                        "waypoint": i,
                    }
                )
    # islands over in-service lines
    dsu = _DisjointSet()
    keys = [b.get("uid", b.get("name")) for b in buses_list]
    for k in keys:
        dsu.find(k)
    edges: list[tuple[Any, Any, int]] = []
    for i, line in enumerate(lines_list):
        a, b = _bus_key(buses, line.get("bus_a")), _bus_key(buses, line.get("bus_b"))
        if a is None or b is None or not _in_service(line):
            continue
        dsu.union(a, b)
        edges.append((a, b, i))
    comps: dict[Any, list[Any]] = defaultdict(list)
    for k in keys:
        comps[dsu.find(k)].append(k)
    ordered = sorted(comps.values(), key=len, reverse=True)
    bus_island = {k: n for n, members in enumerate(ordered) for k in members}
    by_key = {b.get("uid", b.get("name")): b for b in buses_list}
    islands = []
    for n, members in enumerate(ordered):
        has_ref = any(by_key[k].get("reference_theta") is not None for k in members)
        islands.append(
            {
                "id": n,
                "buses": len(members),
                "reference": has_ref,
                "names": [by_key[k].get("name") for k in members[:10]],
            }
        )
    # radial (distribution) part: loops and feeders
    dist = {k for k in keys if _distribution_bus(by_key[k], dist_kv_max)}
    dist_edges = []
    feeder_edges = []
    for a, b, idx in edges:
        line = lines_list[idx]
        kv_a, kv_b = _scalar(by_key[a].get("voltage")), _scalar(by_key[b].get("voltage"))
        # switchable lines (reconfiguration candidates, tie switches) may
        # close loops on purpose: the LP opens them (ldf_radiality)
        if a in dist and b in dist and not _is_transformer(line, kv_a, kv_b):
            feeder_edges.append((a, b, idx))
            if not _truthy(line.get("switchable")):
                dist_edges.append((a, b, idx))
    loops = [
        {
            "lines": [lines_list[i].get("name") for i in loop],
            "line_uids": [lines_list[i].get("uid") for i in loop],
        }
        for loop in _find_cycle_edges(sorted(dist, key=str), dist_edges)
    ]
    fdsu = _DisjointSet()
    for k in dist:
        fdsu.find(k)
    for a, b, _ in feeder_edges:
        fdsu.union(a, b)
    fcomps: dict[Any, list[Any]] = defaultdict(list)
    for k in dist:
        fcomps[fdsu.find(k)].append(k)
    feeders = []
    bus_feeder: dict[Any, int] = {}
    for n, members in enumerate(sorted(fcomps.values(), key=lambda m: (-len(m), str(m[0])))):
        member_set = set(members)
        # the head: a member bus with a transformer / backbone neighbour
        head = next(
            (
                k
                for a, b, _ in edges
                for k, other in ((a, b), (b, a))
                if k in member_set and other not in member_set
            ),
            members[0],
        )
        for k in members:
            bus_feeder[k] = n
        feeders.append({"id": n, "head": by_key[head].get("name"), "buses": len(members)})
    # impedance per km vs geographic length
    ratios: dict[float, list[float]] = defaultdict(list)
    per_line: list[tuple[int, float, float, float]] = []
    for i, line in enumerate(lines_list):
        a, b = buses.get(line.get("bus_a")), buses.get(line.get("bus_b"))
        x = _scalar(line.get("reactance"))
        if a is None or b is None or x is None or x <= 0:
            continue
        pa, pb = _own(a), _own(b)
        if pa is None or pb is None:
            continue
        kv_a, kv_b = _scalar(a.get("voltage")), _scalar(b.get("voltage"))
        if _is_transformer(line, kv_a, kv_b):
            continue
        path = [pa, *_route(line), pb]
        km = path_length_km(path)
        if km < 0.05:
            continue
        kv = kv_a or 0.0
        ratios[kv].append(x / km)
        per_line.append((i, kv, x / km, km))
    outliers = []
    for i, kv, ratio, km in per_line:
        if len(ratios[kv]) < 3:
            continue
        med = statistics.median(ratios[kv])
        if med > 0 and not med / length_factor <= ratio <= med * length_factor:
            outliers.append(
                {
                    "name": lines_list[i].get("name"),
                    "uid": lines_list[i].get("uid"),
                    "km": round(km, 3),
                    "x_per_km": ratio,
                    "median_x_per_km": med,
                    "factor": ratio / med,
                }
            )
    placed = sum(1 for b in buses_list if _own(b) is not None)
    return {
        "unplaced": unplaced,
        "invalid": invalid,
        "islands": islands,
        "radial_loops": loops,
        "length_outliers": outliers,
        "feeders": feeders,
        "bus_island": bus_island,
        "bus_feeder": bus_feeder,
        "summary": {
            "buses": len(buses_list),
            "placed_buses": placed,
            "islands": len(islands),
            "radial_loops": len(loops),
            "length_outliers": len(outliers),
            "feeders": len(feeders),
        },
    }


def _route_list(line: Mapping[str, Any]) -> list[Any]:
    route = line.get(ROUTE_KEY)
    return route if isinstance(route, list) else []


def _route_vertices(line: Mapping[str, Any]) -> list[tuple[int, Mapping[str, Any]]]:
    """``(index, vertex)`` of the valid route vertices, in route order."""
    return [
        (i, v)
        for i, v in enumerate(_route_list(line))
        if isinstance(v, dict) and valid_position(v.get("lat"), v.get("lon"))
    ]


def _route(line: Mapping[str, Any]) -> list[tuple[float, float]]:
    return [(float(v["lat"]), float(v["lon"])) for _, v in _route_vertices(line)]


def is_tower(vertex: Mapping[str, Any]) -> bool:
    """True for a route vertex of kind ``tower`` (case-insensitive)."""
    kind = vertex.get("kind")
    return isinstance(kind, str) and kind.strip().lower() == "tower"


def _tower_features(line: Mapping[str, Any], colour: str) -> list[dict[str, Any]]:
    """One ``tower`` Point feature per tower of *line*'s waypoints.

    Properties: ``line``, ``line_uid``, ``seq`` (1-based tower sequence;
    span k joins towers k and k+1, as in dlr2gtopt), ``waypoint`` (index
    in ``waypoints``) and every scalar attribute of the vertex except its
    geometry (``name``, ``elevation``, ``structure_type``,
    ``attachment``, ``structure_height``, ...).  ``elevation`` stays a
    property: RFC 7946's third coordinate is ellipsoidal height, not
    a.s.l., and it is never summed with a height above ground.
    """
    out = []
    seq = 0
    for i, v in _route_vertices(line):
        if not is_tower(v):
            continue
        seq += 1
        props: dict[str, Any] = {
            "kind": "tower",
            "line": line.get("name"),
            "line_uid": line.get("uid"),
            "seq": seq,
            "waypoint": i,
            "colour": colour,
        }
        for key, value in v.items():
            if key not in _VERTEX_GEOMETRY and isinstance(value, (str, int, float)):
                props.setdefault(key, value)
        out.append(_point(float(v["lat"]), float(v["lon"]), props))
    return out


# ---------------------------------------------------------------------------
# GeoJSON
# ---------------------------------------------------------------------------


def _props(el: Mapping[str, Any], keys: Iterable[str]) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for key in keys:
        value = _scalar(el.get(key))
        if value is not None:
            out[key] = value
        elif isinstance(el.get(key), str):
            out[key] = el[key]
    return out


def _point(lat: float, lon: float, props: dict[str, Any]) -> dict[str, Any]:
    return {
        "type": "Feature",
        "geometry": {"type": "Point", "coordinates": [round(lon, 7), round(lat, 7)]},
        "properties": props,
    }


def case_geojson(  # pylint: disable=too-many-locals
    system: Mapping[str, Any], *, dist_kv_max: float = DIST_KV_MAX
) -> dict[str, Any]:
    """GeoJSON ``FeatureCollection`` of the case plus its layout checks.

    The collection's ``checks`` member holds :func:`layout_checks` (a
    foreign member, allowed by RFC 7946 §6.1).
    """
    checks = layout_checks(system, dist_kv_max=dist_kv_max)
    buses_list = [b for b in system.get("bus_array", []) if isinstance(b, dict)]
    buses = _Index(buses_list)
    features: list[dict[str, Any]] = []
    pos: dict[str, dict[Any, tuple[float, float]]] = defaultdict(dict)
    outlier_uids = {o["uid"] for o in checks["length_outliers"]}
    loop_uids = {u for loop in checks["radial_loops"] for u in loop["line_uids"]}
    for bus in buses_list:
        p = _own(bus)
        key = bus.get("uid", bus.get("name"))
        if p is None:
            continue
        pos["bus"][key] = p
        kv = _scalar(bus.get("voltage"))
        props = {
            "kind": "bus",
            "uid": bus.get("uid"),
            "name": bus.get("name"),
            "island": checks["bus_island"].get(key),
            "feeder": checks["bus_feeder"].get(key),
            "colour": voltage_colour(kv),
            **_props(bus, ("voltage", "type", "network_model")),
        }
        if bus.get("reference_theta") is not None:
            props["reference"] = True
        features.append(_point(p[0], p[1], props))
    indexes = {"bus": buses}
    for array, kind, ref_field, ref_kind in POINT_ARRAYS:
        items = [e for e in system.get(array, []) if isinstance(e, dict)]
        indexes[kind] = _Index(items)
        for el in items:
            own = _own(el)
            at = None
            if own is None and ref_field:
                target = indexes.get(ref_kind, _Index(())).get(el.get(ref_field))
                if target is not None:
                    tkey = target.get("uid", target.get("name"))
                    at = pos[ref_kind].get(tkey)
            p = own or at
            if p is None:
                checks["unplaced"].append(
                    {"kind": kind, "name": el.get("name"), "uid": el.get("uid")}
                )
                continue
            pos[kind][el.get("uid", el.get("name"))] = p
            props = {
                "kind": kind,
                "uid": el.get("uid"),
                "name": el.get("name"),
                "at_connection": own is None,
                **_props(
                    el,
                    ("type", "bus", "pmax", "capacity", "lmax", "emax", "q_step", "junction"),
                ),
            }
            if kind == "generator":
                props["technology"], props["colour"] = technology(el)
            else:
                props["colour"] = KIND_COLOURS[kind]
            features.append(_point(p[0], p[1], props))
    for line in [ln for ln in system.get("line_array", []) if isinstance(ln, dict)]:
        a, b = buses.get(line.get("bus_a")), buses.get(line.get("bus_b"))
        pa = pos["bus"].get(a.get("uid", a.get("name"))) if a else None
        pb = pos["bus"].get(b.get("uid", b.get("name"))) if b else None
        if pa is None or pb is None:
            continue
        kv_a = _scalar(a.get("voltage")) if a else None
        kv_b = _scalar(b.get("voltage")) if b else None
        transformer = _is_transformer(line, kv_a, kv_b)
        path = [pa, *_route(line), pb]
        tmax = [v for v in (_scalar(line.get("tmax_ab")), _scalar(line.get("tmax_ba"))) if v]
        kv = max(v for v in (kv_a, kv_b, _scalar(line.get("voltage")), 0.0) if v is not None)
        props = {
            "kind": "transformer" if transformer else "line",
            "uid": line.get("uid"),
            "name": line.get("name"),
            "bus_a": a.get("name") if a else None,
            "bus_b": b.get("name") if b else None,
            "voltage": kv or None,
            "km": round(path_length_km(path), 4),
            "colour": KIND_COLOURS["transformer"] if transformer else voltage_colour(kv),
            "in_service": _in_service(line),
            "switchable": _truthy(line.get("switchable")),
            "feeder": checks["bus_feeder"].get(a.get("uid", a.get("name")) if a else None),
        }
        if tmax:
            props["rating"] = max(tmax)
        if line.get("uid") in outlier_uids:
            props["length_outlier"] = True
        if line.get("uid") in loop_uids:
            props["radial_loop"] = True
        features.append(
            {
                "type": "Feature",
                "geometry": {
                    "type": "LineString",
                    "coordinates": [[round(lon, 7), round(lat, 7)] for lat, lon in path],
                },
                "properties": props,
            }
        )
        features.extend(_tower_features(line, str(props["colour"])))
    checks.pop("bus_island")
    checks.pop("bus_feeder")
    checks["summary"]["unplaced"] = len(checks["unplaced"])
    return {"type": "FeatureCollection", "features": features, "checks": checks}


# ---------------------------------------------------------------------------
# KMZ (Google Earth)
# ---------------------------------------------------------------------------

_KMZ_FOLDERS = (
    ("bus", "Buses"),
    ("line", "Lines"),
    ("transformer", "Transformers"),
    ("generator", "Generators"),
    ("demand", "Demands"),
    ("battery", "Storage"),
    ("capacitor", "Capacitors"),
    ("junction", "Hydro"),
    ("reservoir", "Hydro"),
    ("turbine", "Hydro"),
    ("tower", "Towers"),
)


def _kml_colour(hex_rgb: str, alpha: str = "ff") -> str:
    """``#rrggbb`` -> KML ``aabbggrr``."""
    h = hex_rgb.lstrip("#")
    return f"{alpha}{h[4:6]}{h[2:4]}{h[0:2]}"


def to_kmz(collection: Mapping[str, Any], name: str = "gtopt case") -> bytes:
    """KMZ bytes of a :func:`case_geojson` collection (needs ``simplekml``)."""
    import simplekml  # pylint: disable=import-outside-toplevel

    kml = simplekml.Kml(name=name)
    folders: dict[str, Any] = {}
    sub: dict[tuple[str, str], Any] = {}
    styles: dict[tuple[str, ...], Any] = {}
    for _, title in _KMZ_FOLDERS:
        if title not in folders:
            folders[title] = kml.newfolder(name=title)
    for feat in collection.get("features", []):
        props = feat.get("properties", {})
        kind = str(props.get("kind", "bus"))
        title = dict(_KMZ_FOLDERS).get(kind, "Other")
        folder = folders.get(title) or folders.setdefault(title, kml.newfolder(name=title))
        if kind == "generator":
            tech = str(props.get("technology", "other"))
            folder = sub.get((title, tech)) or sub.setdefault(
                (title, tech), folder.newfolder(name=tech)
            )
        colour = str(props.get("colour", KIND_COLOURS.get(kind, "#444444")))
        geom = feat.get("geometry", {})
        desc = "<br>".join(
            f"<b>{k}</b>: {v}" for k, v in props.items() if k not in ("colour",) and v is not None
        )
        if geom.get("type") == "LineString":
            obj = folder.newlinestring(name=str(props.get("name", "")), description=desc)
            obj.coords = [tuple(c) for c in geom["coordinates"]]
            key = ("line", colour, kind)
            if key not in styles:
                style = simplekml.Style()
                style.linestyle.color = _kml_colour(colour)
                style.linestyle.width = 4 if kind == "transformer" else 2.5
                styles[key] = style
            obj.style = styles[key]
        else:
            lon, lat = geom["coordinates"]
            obj = folder.newpoint(name=str(props.get("name", "")), description=desc)
            obj.coords = [(lon, lat)]
            key = ("point", colour, kind)
            if key not in styles:
                style = simplekml.Style()
                style.iconstyle.color = _kml_colour(colour)
                style.iconstyle.scale = {"bus": 0.9, "tower": 0.45}.get(kind, 0.7)
                style.iconstyle.icon.href = (
                    "http://maps.google.com/mapfiles/kml/shapes/placemark_circle.png"
                )
                style.labelstyle.scale = 0.0
                styles[key] = style
            obj.style = styles[key]
    # A KMZ is a ZIP whose first member is doc.kml (what savekmz writes).
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("doc.kml", kml.kml())
    return buf.getvalue()
