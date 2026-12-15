# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tiny synthetic inputs: a class raster, live pages and a fake network."""

from __future__ import annotations

import json
from collections.abc import Callable
from datetime import date, datetime, timedelta
from pathlib import Path
from typing import Any

import numpy as np
from pyproj import Transformer
from rasterio.io import MemoryFile
from rasterio.transform import from_origin

import rasterio

# Raster origin: a point near Quillota (WGS84), cells of 10 m in UTM 19S.
LAT0, LON0 = -32.95, -71.30
CELL = 10.0
N = 200  # 2 km x 2 km


def utm_origin() -> tuple[float, float]:
    """UTM 19S (x, y) of (LAT0, LON0)."""
    tf = Transformer.from_crs("EPSG:4326", "EPSG:32719", always_xy=True)
    x, y = tf.transform(LON0, LAT0)
    return float(x), float(y)


def write_class_raster(path: Path, nodata_rows: int = 0) -> Path:
    """Classes: columns < 100 -> 1, columns >= 100 -> 4, the first
    ``nodata_rows`` rows no-data (15); the origin (LAT0, LON0) is the
    top-left corner."""
    x0, y0 = utm_origin()
    path.parent.mkdir(parents=True, exist_ok=True)
    a = np.ones((N, N), dtype=np.uint8)
    a[:, N // 2 :] = 4
    a[:nodata_rows, :] = 15
    with rasterio.open(
        path,
        "w",
        driver="GTiff",
        width=N,
        height=N,
        count=1,
        dtype="uint8",
        crs="EPSG:32719",
        transform=from_origin(x0, y0, CELL, CELL),
        nodata=15,
        tiled=True,
        blockxsize=64,
        blockysize=64,
    ) as ds:
        ds.write(a, 1)
    return path


def point_at(col: float, row: float) -> tuple[float, float]:
    """(lat, lon) of cell centre (col, row) of the class raster."""
    x0, y0 = utm_origin()
    tf = Transformer.from_crs("EPSG:32719", "EPSG:4326", always_xy=True)
    lon, lat = tf.transform(x0 + (col + 0.5) * CELL, y0 - (row + 0.5) * CELL)
    return float(lat), float(lon)


def fwi_tiff(value: float, bbox: tuple[float, float, float, float]) -> bytes:
    """A float32 EPSG:4326 GeoTIFF of 8x8 cells, all ``value`` except a
    zero (sea) first column."""
    s, w, n, e = bbox
    a = np.full((8, 8), value, dtype=np.float32)
    a[:, 0] = 0.0
    with MemoryFile() as mf:
        with mf.open(
            driver="GTiff",
            width=8,
            height=8,
            count=1,
            dtype="float32",
            crs="EPSG:4326",
            transform=from_origin(w, n, (e - w) / 8, (n - s) / 8),
        ) as ds:
            ds.write(a, 1)
        return bytes(mf.read())


def _feature(
    name: str, lat: float, lon: float, props: dict[str, Any]
) -> dict[str, Any]:
    return {
        "type": "Feature",
        "properties": {"nombreEstacion": name, "colorTexto": "text1", **props},
        "geometry": {"type": "Point", "coordinates": [f"{lon:.5f}", f"{lat:.5f}"]},
    }


def dmc_page(
    stations: list[tuple[str, float, float, float, float, float]],
    generated: str | None = "04-12-2026 18:03",
    layers: tuple[str, ...] = (
        "temperaturaMaxima",
        "humedadMinima",
        "vientoIntensidadMaxima",
    ),
) -> str:
    """A DMC risk page with one ``var capa`` per layer.

    ``stations`` = (name, lat, lon, tmax, rhmin, wind)."""
    idx = {"temperaturaMaxima": 3, "humedadMinima": 4, "vientoIntensidadMaxima": 5}
    parts = ["<html><body>"]
    if generated:
        parts.append(f'<h5 class="x">Informe generado el {generated}</h5>')
    for lay in layers:
        feats = [
            _feature(st[0], st[1], st[2], {lay: f"{st[idx[lay]]}"}) for st in stations
        ]
        capa = json.dumps({"type": "FeatureCollection", "features": feats})
        parts.append(f"<script> var map = 1; var capa = {capa}; var x = 2;</script>")
    parts.append("</body></html>")
    return "\n".join(parts)


def open_meteo_item(
    start: date, n_days: int, temp: float = 30.0, rh: float = 20.0, wind: float = 25.0
) -> dict[str, Any]:
    """Hourly Open-Meteo item (UTC) of constant dry weather, rain on day 2."""
    t0 = datetime(start.year, start.month, start.day)
    times = [t0 + timedelta(hours=h) for h in range(24 * n_days)]
    rain = [0.0] * len(times)
    if len(times) > 40:
        rain[30] = 5.0
    return {
        "hourly": {
            "time": [t.strftime("%Y-%m-%dT%H:%M") for t in times],
            "temperature_2m": [temp] * len(times),
            "relative_humidity_2m": [rh] * len(times),
            "wind_speed_10m": [wind] * len(times),
            "precipitation": rain,
        }
    }


class FakeNet:
    """``url -> bytes`` router recording the requested URLs."""

    def __init__(self, routes: dict[str, Callable[[str], bytes]]) -> None:
        self.routes = routes
        self.urls: list[str] = []

    def __call__(self, url: str) -> bytes:
        self.urls.append(url)
        for key, fn in self.routes.items():
            if key in url:
                return fn(url)
        raise OSError(f"no route for {url}")
