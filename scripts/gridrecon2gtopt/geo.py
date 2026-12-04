# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Small geodesy helpers (no GIS dependency).

A local equirectangular projection is accurate to well under 0.1 % over a
city or a feeder (tens of km), which is far below the reconstruction
error, so shapely / pyproj are not needed.
"""

from __future__ import annotations

import json
import math
from collections.abc import Iterator
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np

EARTH_RADIUS_M = 6_371_008.8


def haversine_m(lon1: float, lat1: float, lon2: float, lat2: float) -> float:
    """Great-circle distance [m] between two WGS84 points."""
    p1, p2 = math.radians(lat1), math.radians(lat2)
    dp = p2 - p1
    dl = math.radians(lon2 - lon1)
    a = math.sin(dp / 2) ** 2 + math.cos(p1) * math.cos(p2) * math.sin(dl / 2) ** 2
    return 2.0 * EARTH_RADIUS_M * math.asin(min(1.0, math.sqrt(a)))


@dataclass(frozen=True)
class LocalProjection:
    """Equirectangular projection about (lon0, lat0): metres east / north."""

    lon0: float
    lat0: float

    @property
    def kx(self) -> float:
        """Metres per degree of longitude at lat0."""
        return math.radians(1.0) * EARTH_RADIUS_M * math.cos(math.radians(self.lat0))

    @property
    def ky(self) -> float:
        """Metres per degree of latitude."""
        return math.radians(1.0) * EARTH_RADIUS_M

    def xy(self, lon: Any, lat: Any) -> tuple[Any, Any]:
        """Projected (x, y) [m]; works on scalars and numpy arrays."""
        return (
            (np.asarray(lon) - self.lon0) * self.kx,
            (np.asarray(lat) - self.lat0) * self.ky,
        )

    def lonlat(self, x: Any, y: Any) -> tuple[Any, Any]:
        """Inverse of :meth:`xy`."""
        return (
            np.asarray(x) / self.kx + self.lon0,
            np.asarray(y) / self.ky + self.lat0,
        )


def read_features(path: Path) -> list[dict[str, Any]]:
    """Features of a GeoJSON FeatureCollection."""
    with path.open(encoding="utf-8") as fh:
        data = json.load(fh)
    return list(data.get("features", []))


def iter_linestrings(
    features: list[dict[str, Any]],
) -> Iterator[tuple[list[tuple[float, float]], dict[str, Any]]]:
    """(coordinates, properties) of every LineString / MultiLineString."""
    for f in features:
        geom = f.get("geometry") or {}
        props = f.get("properties") or {}
        if geom.get("type") == "LineString":
            yield [tuple(c[:2]) for c in geom["coordinates"]], props
        elif geom.get("type") == "MultiLineString":
            for part in geom["coordinates"]:
                yield [tuple(c[:2]) for c in part], props


def centroid(coords: list[tuple[float, float]]) -> tuple[float, float]:
    """Vertex mean of a coordinate list (enough for small polygons)."""
    arr = np.asarray(coords, dtype=float)
    return float(arr[:, 0].mean()), float(arr[:, 1].mean())
