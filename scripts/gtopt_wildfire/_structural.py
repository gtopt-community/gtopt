# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Structural (static) wildfire risk class of each span.

Reference map: CONAF, *Analisis Nacional de Amenaza y Riesgo por
Incendios Forestales* (December 2024 update), one GeoTIFF per region,
10 m cells, EPSG:32719 (WGS 84 / UTM 19S), classes 0 Nulo, 1 Bajo,
2 Medio, 3 Alto, 4 Muy alto (no-data 15).  Any single-band class raster
in any projected or geographic CRS works: points are transformed
explicitly from WGS84 to the raster CRS with pyproj and read cell by cell
(windowed, tiled reads -- a regional raster is never loaded whole).

Each span is sampled every ``step_m`` metres (both towers included) and
the cell classes are aggregated per span:

``max`` (default)
    the worst class anywhere on the span (a single ignition point
    suffices for a fire);
``mean``
    the rounded mean class of the samples;
``weighted``
    the mean of the class *weights* of the samples (length-weighted,
    since samples are equally spaced); the reported class is the max.

Needs the optional ``wildfire`` extra (``rasterio``, ``pyproj``).
"""

from __future__ import annotations

import logging
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from types import TracebackType
from typing import Any

import numpy as np
import numpy.typing as npt

from gtopt_wildfire._route import SpanGeom

logger = logging.getLogger("gtopt_wildfire")

AGGREGATIONS = ("max", "mean", "weighted")
DEFAULT_CLASS_WEIGHTS: dict[int, float] = {0: 0.0, 1: 1.0, 2: 2.0, 3: 4.0, 4: 8.0}
CONAF_CLASSES = {0: "nulo", 1: "bajo", 2: "medio", 3: "alto", 4: "muy_alto"}
CONAF_SOURCE = (
    "CONAF, Analisis Nacional de Amenaza y Riesgo por Incendios Forestales "
    "(dic. 2024), https://www.conaf.cl/incendios/"
    "analisis-nacional-de-riesgo-de-incendios-forestales/"
)
NO_CLASS = -1


def _geo_libs() -> tuple[Any, Any]:
    try:
        import pyproj  # pylint: disable=import-outside-toplevel
        import rasterio  # pylint: disable=import-outside-toplevel
    except ImportError as exc:
        raise SystemExit(
            "gtopt-wildfire structural needs rasterio and pyproj: "
            'pip install "gtopt-scripts[wildfire]"'
        ) from exc
    return rasterio, pyproj


class ClassRasters:
    """One or more class rasters, sampled in order (first one with data wins)."""

    def __init__(self, paths: Sequence[Path]) -> None:
        rasterio, pyproj = _geo_libs()
        self._ds = [rasterio.open(p) for p in paths]
        self._tf = [
            pyproj.Transformer.from_crs("EPSG:4326", ds.crs.to_wkt(), always_xy=True)
            for ds in self._ds
        ]
        self.paths = list(paths)

    def close(self) -> None:
        """Close the datasets."""
        for ds in self._ds:
            ds.close()

    def __enter__(self) -> ClassRasters:
        return self

    def __exit__(
        self,
        typ: type[BaseException] | None,
        exc: BaseException | None,
        tb: TracebackType | None,
    ) -> None:
        self.close()

    def sample(
        self, lats: Sequence[float], lons: Sequence[float]
    ) -> npt.NDArray[np.int64]:
        """Class of each point, ``NO_CLASS`` where no raster has data."""
        out = np.full(len(lats), NO_CLASS, dtype=np.int64)
        for ds, tf in zip(self._ds, self._tf):
            todo = np.flatnonzero(out == NO_CLASS)
            if todo.size == 0:
                break
            xs, ys = tf.transform(
                np.asarray(lons, float)[todo], np.asarray(lats, float)[todo]
            )
            left, bottom, right, top = ds.bounds
            inside = (xs >= left) & (xs < right) & (ys > bottom) & (ys <= top)
            idx = todo[inside]
            if idx.size == 0:
                continue
            vals = np.array(
                [v[0] for v in ds.sample(zip(xs[inside], ys[inside]), indexes=1)],
                dtype=np.int64,
            )
            nodata = ds.nodata
            ok = vals != nodata if nodata is not None else np.ones(len(vals), bool)
            out[idx[ok]] = vals[ok]
        return out


@dataclass(frozen=True)
class SpanClass:
    """Structural class and weight of one span."""

    line: str
    span: int
    length_m: float
    cls: int
    weight: float
    nodata_fraction: float


def class_weight(cls: int, weights: Mapping[int, float]) -> float:
    """Weight of a class (``NO_CLASS`` and unknown classes weigh 0)."""
    return float(weights.get(int(cls), 0.0))


def aggregate(
    classes: npt.NDArray[np.int64],
    how: str,
    weights: Mapping[int, float],
) -> tuple[int, float]:
    """(class, weight) of one span from its sample classes."""
    if how not in AGGREGATIONS:
        raise ValueError(f"aggregation must be one of {AGGREGATIONS}")
    valid = classes[classes != NO_CLASS]
    if valid.size == 0:
        return NO_CLASS, 0.0
    if how == "max":
        c = int(valid.max())
        return c, class_weight(c, weights)
    if how == "mean":
        c = int(np.floor(valid.mean() + 0.5))
        return c, class_weight(c, weights)
    return int(valid.max()), float(np.mean([class_weight(c, weights) for c in valid]))


def span_classes(
    spans: Sequence[SpanGeom],
    rasters: ClassRasters,
    *,
    step_m: float = 50.0,
    how: str = "max",
    weights: Mapping[int, float] | None = None,
) -> list[SpanClass]:
    """Structural class of every span (one batched raster read)."""
    if step_m <= 0:
        raise ValueError("step_m must be > 0")
    w = DEFAULT_CLASS_WEIGHTS if weights is None else weights
    pts = [s.points(step_m) for s in spans]
    flat = [p for ps in pts for p in ps]
    cls = rasters.sample([p[0] for p in flat], [p[1] for p in flat])
    out: list[SpanClass] = []
    k = 0
    for s, ps in zip(spans, pts):
        c = cls[k : k + len(ps)]
        k += len(ps)
        agg_cls, agg_w = aggregate(c, how, w)
        out.append(
            SpanClass(
                s.line,
                s.span,
                s.length_m,
                agg_cls,
                agg_w,
                float(np.mean(c == NO_CLASS)),
            )
        )
    missing = sum(1 for o in out if o.cls == NO_CLASS)
    if missing:
        logger.warning("%d of %d spans outside every class raster", missing, len(out))
    return out


def parse_weights(text: str | None) -> dict[int, float]:
    """``"0:0,1:1,2:2,3:4,4:8"`` -> ``{0: 0.0, ...}`` (None -> defaults)."""
    if not text:
        return dict(DEFAULT_CLASS_WEIGHTS)
    out: dict[int, float] = {}
    for part in text.split(","):
        k, v = part.split(":")
        out[int(k)] = float(v)
    return out


def find_rasters(root: Path, pattern: str = "*riesgo*.tif") -> list[Path]:
    """Class rasters under ``root`` (a file is returned as is)."""
    if root.is_file():
        return [root]
    return sorted(root.rglob(pattern))
