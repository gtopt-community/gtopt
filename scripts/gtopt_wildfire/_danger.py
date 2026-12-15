# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""LIVE, date-dependent fire-weather danger at each span.

Three sources, combined per (span, day) in a priority order (the first
source that covers a day wins):

``dmc``
    Direccion Meteorologica de Chile, *Mapa de riesgo de incendios*
    (https://climatologia.meteochile.gob.cl/application/diarioc/
    mapaRiesgoIncendiosHoy and ...Manana): forecast daily maximum
    temperature, minimum relative humidity and maximum wind at ~110
    stations (WRF-DMC model, runs 08:00 and 20:00 local time), today and
    tomorrow.  The danger is the number of 30-30-30 thresholds exceeded
    (T > 30 deg C, RH < 30 %, wind > 30 km/h) at the nearest station.
``gwis``
    GWIS / Copernicus EMS fire danger forecast: the Canadian Fire Weather
    Index from ECMWF forecasts (WMS layer ``ecmwf.fwi`` of
    https://maps.effis.emergency.copernicus.eu/gwis, GetMap as float32
    GeoTIFF, no account), about ten days ahead.
``openmeteo-fwi``
    The FWI computed here (:mod:`gtopt_wildfire._fwi`) from Open-Meteo
    hourly forecasts (temperature, humidity, 10 m wind, precipitation; up
    to 16 days) at each span midpoint, spun up over the previous weeks.
"""

from __future__ import annotations

import hashlib
import html
import json
import logging
import math
import re
import urllib.parse
from collections.abc import Callable, Mapping, Sequence
from dataclasses import dataclass, field
from datetime import date, datetime, timedelta, timezone
from typing import Any
from zoneinfo import ZoneInfo

import numpy as np

from dlr2gtopt._spans import haversine_m
from gtopt_wildfire import _fwi
from gtopt_wildfire._live import LiveCache, Provenance
from gtopt_wildfire._route import SpanGeom

logger = logging.getLogger("gtopt_wildfire")

SOURCES = ("dmc", "gwis", "openmeteo-fwi")
KIND_FWI = "fwi"
KIND_DMC = "dmc30"
CHILE_TZ = "America/Santiago"

DMC_URL = "https://climatologia.meteochile.gob.cl/application/diarioc/"
DMC_PAGES = {"hoy": "mapaRiesgoIncendiosHoy", "manana": "mapaRiesgoIncendiosManana"}
DMC_ATTRIBUTION = (
    "Direccion Meteorologica de Chile (DMC), mapa de riesgo de incendios "
    "(pronostico WRF-DMC)"
)
GWIS_WMS = "https://maps.effis.emergency.copernicus.eu/gwis"
GWIS_ATTRIBUTION = (
    "GWIS / Copernicus Emergency Management Service, fire danger forecast "
    "(FWI, ECMWF), (c) European Union"
)
OPEN_METEO_FORECAST = "https://api.open-meteo.com/v1/forecast"
OPEN_METEO_ATTRIBUTION = "Weather data by Open-Meteo.com (CC BY 4.0)"

DEFAULT_FWI_MULTIPLIERS = (0.0, 0.25, 0.5, 1.0, 2.0, 3.0)
DEFAULT_DMC_MULTIPLIERS = (0.0, 0.5, 1.0, 3.0)


class DangerSourceError(RuntimeError):
    """A live page or file is not in the expected format."""


@dataclass
class DangerSeries:
    """Daily danger of one source at each span (``nan`` = not covered)."""

    source: str
    kind: str
    days: list[date]
    values: dict[tuple[str, int], list[float]]
    provenance: list[Provenance] = field(default_factory=list)


def _span_key(s: SpanGeom) -> tuple[str, int]:
    return s.line, s.span


# ---------------------------------------------------------------------------
# DMC 30-30-30
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class Station:
    """A DMC station with its forecast daily extremes."""

    name: str
    lat: float
    lon: float
    tmax: float
    rhmin: float
    wind_max: float

    def exceed(self, t: float = 30.0, rh: float = 30.0, wind: float = 30.0) -> int:
        """Number of 30-30-30 thresholds exceeded (0..3)."""
        return int(self.tmax > t) + int(self.rhmin < rh) + int(self.wind_max > wind)


_CAPA = re.compile(r"var\s+capa\s*=\s*")
_GENERATED = re.compile(r"generado el\s+(\d{2})-(\d{2})-(\d{4})\s+(\d{1,2}):(\d{2})")
_DMC_FIELDS = {
    "temperaturaMaxima": "tmax",
    "humedadMinima": "rhmin",
    "vientoIntensidadMaxima": "wind_max",
}


def _num(x: Any) -> float:
    try:
        return float(str(x).replace(",", "."))
    except ValueError:
        return math.nan


def parse_dmc_page(text: str) -> tuple[datetime | None, list[Station]]:
    """Generation time (local, naive) and stations of a DMC risk page.

    The page embeds one GeoJSON ``var capa = {...}`` per variable; the
    three layers (temperature, humidity, wind) are merged by station name
    and position.  All three must be present."""
    layers: dict[str, dict[tuple[str, str, str], float]] = {}
    dec = json.JSONDecoder()
    for m in _CAPA.finditer(text):
        try:
            obj, _ = dec.raw_decode(text[m.end() :])
        except json.JSONDecodeError as exc:
            raise DangerSourceError(f"DMC page: bad capa GeoJSON ({exc})") from exc
        for feat in obj.get("features", []):
            props = feat.get("properties", {})
            lon, lat = feat.get("geometry", {}).get("coordinates", [None, None])[:2]
            key = (
                html.unescape(str(props.get("nombreEstacion", ""))).strip(),
                str(lat),
                str(lon),
            )
            for src, dst in _DMC_FIELDS.items():
                if src in props:
                    layers.setdefault(dst, {})[key] = _num(props[src])
    missing = [f for f in _DMC_FIELDS.values() if f not in layers]
    if missing:
        raise DangerSourceError(f"DMC page: layers missing: {', '.join(missing)}")
    keys = set(layers["tmax"]) & set(layers["rhmin"]) & set(layers["wind_max"])
    stations = [
        Station(
            k[0],
            float(k[1]),
            float(k[2]),
            layers["tmax"][k],
            layers["rhmin"][k],
            layers["wind_max"][k],
        )
        for k in sorted(keys)
    ]
    gen = None
    g = _GENERATED.search(text)
    if g:
        d, mo, y, hh, mm = (int(x) for x in g.groups())
        gen = datetime(y, mo, d, hh, mm)
    return gen, stations


def dmc_issue(now_local: datetime) -> datetime:
    """Latest WRF-DMC run (08:00 / 20:00 local) at or before ``now_local``."""
    day = now_local.replace(minute=0, second=0, microsecond=0)
    if now_local.hour >= 20:
        return day.replace(hour=20)
    if now_local.hour >= 8:
        return day.replace(hour=8)
    return (day - timedelta(days=1)).replace(hour=20)


def nearest_station(
    lat: float, lon: float, stations: Sequence[Station], max_km: float
) -> Station | None:
    """Nearest station within ``max_km`` (None when there is none)."""
    best: Station | None = None
    best_d = math.inf
    for st in stations:
        d = haversine_m(lat, lon, st.lat, st.lon)
        if d < best_d:
            best, best_d = st, d
    return best if best_d <= max_km * 1000.0 else None


def dmc_danger(
    spans: Sequence[SpanGeom],
    cache: LiveCache,
    *,
    now_local: datetime,
    max_km: float = 40.0,
    thresholds: tuple[float, float, float] = (30.0, 30.0, 30.0),
) -> DangerSeries:
    """30-30-30 exceedance count, today and tomorrow, nearest DMC station."""
    issue = dmc_issue(now_local).strftime("%Y-%m-%dT%H")
    days: list[date] = []
    per_day: list[list[Station]] = []
    prov: list[Provenance] = []
    for offset, (tag, page) in enumerate(DMC_PAGES.items()):
        got = cache.fetch(f"dmc_{tag}", issue, DMC_URL + page, ".html")
        gen, stations = parse_dmc_page(got.body.decode("utf-8", errors="replace"))
        base = (gen or now_local).date()
        days.append(base + timedelta(days=offset))
        per_day.append(stations)
        prov.append(
            Provenance(
                "dmc",
                page,
                got.issue if gen is None else f"{got.issue} (page {gen.isoformat()})",
                got.fetched_at,
                got.url,
                DMC_ATTRIBUTION,
            )
        )
    values: dict[tuple[str, int], list[float]] = {}
    for s in spans:
        lat, lon = s.mid
        row = []
        for stations in per_day:
            st = nearest_station(lat, lon, stations, max_km)
            row.append(math.nan if st is None else float(st.exceed(*thresholds)))
        values[_span_key(s)] = row
    return DangerSeries("dmc", KIND_DMC, days, values, prov)


# ---------------------------------------------------------------------------
# GWIS FWI forecast (WMS GetMap, float32 GeoTIFF)
# ---------------------------------------------------------------------------


def _bbox(spans: Sequence[SpanGeom], pad: float) -> tuple[float, float, float, float]:
    lats = [p for s in spans for p in (s.lat_a, s.lat_b)]
    lons = [p for s in spans for p in (s.lon_a, s.lon_b)]
    return min(lats) - pad, min(lons) - pad, max(lats) + pad, max(lons) + pad


def gwis_url(
    bbox: tuple[float, float, float, float],
    day: date,
    *,
    layer: str = "ecmwf.fwi",
    res_deg: float = 0.05,
    base: str = GWIS_WMS,
) -> str:
    """WMS 1.3.0 GetMap of the FWI layer as a float32 GeoTIFF (lat/lon axes)."""
    s, w, n, e = bbox
    width = max(1, round((e - w) / res_deg))
    height = max(1, round((n - s) / res_deg))
    params = {
        "SERVICE": "WMS",
        "VERSION": "1.3.0",
        "REQUEST": "GetMap",
        "LAYERS": layer,
        "STYLES": "",
        "CRS": "EPSG:4326",
        "BBOX": f"{s:.4f},{w:.4f},{n:.4f},{e:.4f}",
        "WIDTH": str(width),
        "HEIGHT": str(height),
        "FORMAT": "image/tiff",
        "TIME": day.isoformat(),
    }
    return base + "?" + urllib.parse.urlencode(params, safe=",:/")


def read_grid_tiff(body: bytes) -> tuple[np.ndarray, Any]:
    """(band 1, affine transform) of an in-memory GeoTIFF."""
    from rasterio.io import MemoryFile  # pylint: disable=import-outside-toplevel

    try:
        with MemoryFile(body) as mf, mf.open() as ds:
            return ds.read(1).astype(float), ds.transform
    except Exception as exc:  # rasterio raises its own error types
        raise DangerSourceError(f"not a GeoTIFF: {body[:120]!r}") from exc


def sample_grid(
    grid: np.ndarray,
    transform: Any,
    lat: float,
    lon: float,
    radius: int = 2,
) -> float:
    """Value of the cell under (lat, lon); a zero (sea / no data) cell takes
    the nearest non-zero cell within ``radius`` cells (0 when none)."""
    col, row = ~transform @ (lon, lat)
    r, c = int(math.floor(row)), int(math.floor(col))
    ny, nx = grid.shape
    if not (0 <= r < ny and 0 <= c < nx):
        return math.nan
    v = float(grid[r, c])
    if v != 0.0:
        return v
    best, best_d2 = 0.0, math.inf
    for dr in range(-radius, radius + 1):
        for dc in range(-radius, radius + 1):
            rr, cc = r + dr, c + dc
            if 0 <= rr < ny and 0 <= cc < nx and grid[rr, cc] != 0.0:
                d2 = dr * dr + dc * dc
                if d2 < best_d2:
                    best, best_d2 = float(grid[rr, cc]), d2
    return best


def gwis_danger(
    spans: Sequence[SpanGeom],
    cache: LiveCache,
    days: Sequence[date],
    *,
    issue: str,
    layer: str = "ecmwf.fwi",
    res_deg: float = 0.05,
    pad_deg: float = 0.1,
) -> DangerSeries:
    """GWIS FWI forecast at each span midpoint, one GetMap per day.

    A day whose tile is all zero is outside the forecast (no data)."""
    bbox = _bbox(spans, pad_deg)
    tag = hashlib.sha1(
        repr((bbox, layer, res_deg)).encode(), usedforsecurity=False
    ).hexdigest()[:10]
    values = {_span_key(s): [math.nan] * len(days) for s in spans}
    prov: list[Provenance] = []
    for j, day in enumerate(days):
        url = gwis_url(bbox, day, layer=layer, res_deg=res_deg)
        got = cache.fetch(f"gwis_{layer}_{day.isoformat()}_{tag}", issue, url, ".tif")
        grid, tf = read_grid_tiff(got.body)
        if not np.any(grid != 0.0):
            logger.info("GWIS %s: no data for %s", layer, day)
            continue
        prov.append(
            Provenance(
                "gwis",
                f"{layer} {day}",
                got.issue,
                got.fetched_at,
                url,
                GWIS_ATTRIBUTION,
            )
        )
        for s in spans:
            values[_span_key(s)][j] = sample_grid(grid, tf, *s.mid)
    return DangerSeries("gwis", KIND_FWI, list(days), values, prov)


# ---------------------------------------------------------------------------
# Open-Meteo -> FWI (computed here)
# ---------------------------------------------------------------------------


def open_meteo_fwi_url(
    points: Sequence[tuple[float, float]],
    *,
    past_days: int,
    forecast_days: int,
    model: str = "best_match",
    base: str = OPEN_METEO_FORECAST,
) -> str:
    """Hourly 2 m temperature, RH, 10 m wind [km/h] and precipitation, UTC."""
    params = {
        "latitude": ",".join(f"{p[0]:.4f}" for p in points),
        "longitude": ",".join(f"{p[1]:.4f}" for p in points),
        "hourly": "temperature_2m,relative_humidity_2m,wind_speed_10m,precipitation",
        "wind_speed_unit": "kmh",
        "timezone": "GMT",
        "past_days": str(past_days),
        "forecast_days": str(forecast_days),
        "models": model,
    }
    return base + "?" + urllib.parse.urlencode(params, safe=",")


def _hourly_noon(
    hourly: Mapping[str, Any], noon_utc: int
) -> list[tuple[date, _fwi.NoonWeather]]:
    times = [datetime.strptime(t, "%Y-%m-%dT%H:%M") for t in hourly["time"]]
    tmp = hourly["temperature_2m"]
    rh = hourly["relative_humidity_2m"]
    wind = hourly["wind_speed_10m"]
    rain = hourly["precipitation"]
    out: list[tuple[date, _fwi.NoonWeather]] = []
    for i, t in enumerate(times):
        if t.hour != noon_utc or i < 23:
            continue
        vals = (tmp[i], rh[i], wind[i])
        window = rain[i - 23 : i + 1]
        if any(v is None for v in vals):
            continue
        r = float(sum(x for x in window if x is not None))
        out.append(
            (
                t.date(),
                _fwi.NoonWeather(
                    t.month, float(tmp[i]), float(rh[i]), float(wind[i]), r
                ),
            )
        )
    return out


def fwi_from_open_meteo(
    item: Mapping[str, Any], lat: float, noon_utc: int = 16
) -> dict[date, float]:
    """Daily FWI of one Open-Meteo point (the series is the spin-up)."""
    days = _hourly_noon(item["hourly"], noon_utc)
    res = _fwi.fwi_series([w for _, w in days], lat)
    return {d: r.fwi for (d, _), r in zip(days, res)}


def openmeteo_fwi_danger(
    spans: Sequence[SpanGeom],
    cache: LiveCache,
    days: Sequence[date],
    *,
    issue: str,
    snap_deg: float = 0.1,
    past_days: int = 30,
    noon_utc: int = 16,
    batch: int = 50,
    model: str = "best_match",
) -> DangerSeries:
    """FWI from Open-Meteo forecasts at the span midpoints (snapped to
    ``snap_deg`` so neighbouring spans share one request point)."""
    last = max(days)
    today = datetime.now(timezone.utc).date()
    forecast_days = min(16, max(1, (last - today).days + 2))
    pts = {
        _span_key(s): (
            round(s.mid[0] / snap_deg) * snap_deg,
            round(s.mid[1] / snap_deg) * snap_deg,
        )
        for s in spans
    }
    uniq = list(dict.fromkeys(pts.values()))
    fwi_at: dict[tuple[float, float], dict[date, float]] = {}
    prov: list[Provenance] = []
    for k in range(0, len(uniq), batch):
        chunk = uniq[k : k + batch]
        url = open_meteo_fwi_url(
            chunk, past_days=past_days, forecast_days=forecast_days, model=model
        )
        tag = hashlib.sha1(url.encode(), usedforsecurity=False).hexdigest()[:12]
        got = cache.fetch(f"openmeteo_{tag}", issue, url, ".json")
        payload = json.loads(got.body)
        items = payload if isinstance(payload, list) else [payload]
        if len(items) != len(chunk):
            raise DangerSourceError("Open-Meteo: point count mismatch")
        for p, it in zip(chunk, items):
            fwi_at[p] = fwi_from_open_meteo(it, p[0], noon_utc)
        prov.append(
            Provenance(
                "openmeteo-fwi",
                f"{len(chunk)} points",
                got.issue,
                got.fetched_at,
                url,
                OPEN_METEO_ATTRIBUTION,
            )
        )
    values = {key: [fwi_at[p].get(d, math.nan) for d in days] for key, p in pts.items()}
    return DangerSeries("openmeteo-fwi", KIND_FWI, list(days), values, prov)


# ---------------------------------------------------------------------------
# Danger -> multiplier, source priority
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class DangerCell:
    """Danger of one span on one day, with the source that set it."""

    source: str
    kind: str
    value: float
    level: str
    g: float


def danger_level(kind: str, value: float) -> tuple[int, str]:
    """(index, label) of a danger value: EFFIS class or 30-30-30 count."""
    if kind == KIND_FWI:
        i = _fwi.effis_class(value)
        return i, _fwi.EFFIS_CLASSES[i]
    i = int(round(value))
    return i, f"dmc30_{i}"


def multiplier(
    kind: str,
    value: float,
    fwi_mult: Sequence[float] = DEFAULT_FWI_MULTIPLIERS,
    dmc_mult: Sequence[float] = DEFAULT_DMC_MULTIPLIERS,
) -> float:
    """g(danger): the weather multiplier of the span risk."""
    i, _ = danger_level(kind, value)
    table = fwi_mult if kind == KIND_FWI else dmc_mult
    return float(table[min(max(i, 0), len(table) - 1)])


def combine(
    series: Sequence[DangerSeries],
    spans: Sequence[SpanGeom],
    days: Sequence[date],
    *,
    fwi_mult: Sequence[float] = DEFAULT_FWI_MULTIPLIERS,
    dmc_mult: Sequence[float] = DEFAULT_DMC_MULTIPLIERS,
) -> dict[tuple[str, int], list[DangerCell | None]]:
    """Per span and day, the first source (in ``series`` order) with data."""
    index = [{d: j for j, d in enumerate(s.days)} for s in series]
    out: dict[tuple[str, int], list[DangerCell | None]] = {}
    for sp in spans:
        key = _span_key(sp)
        row: list[DangerCell | None] = []
        for d in days:
            cell: DangerCell | None = None
            for s, idx in zip(series, index):
                j = idx.get(d)
                vals = s.values.get(key)
                if j is None or vals is None or math.isnan(vals[j]):
                    continue
                v = vals[j]
                _, label = danger_level(s.kind, v)
                cell = DangerCell(
                    s.source,
                    s.kind,
                    v,
                    label,
                    multiplier(s.kind, v, fwi_mult, dmc_mult),
                )
                break
            row.append(cell)
        out[key] = row
    return out


def local_now(
    tz: str = CHILE_TZ, clock: Callable[[], datetime] | None = None
) -> datetime:
    """Naive local time in ``tz`` (``clock`` returns an aware UTC time)."""
    now = clock() if clock else datetime.now(timezone.utc)
    return now.astimezone(ZoneInfo(tz)).replace(tzinfo=None)


def parse_multipliers(text: str | None, default: Sequence[float]) -> tuple[float, ...]:
    """``"0,0.25,0.5,1,2,3"`` -> tuple (None -> default)."""
    if not text:
        return tuple(default)
    return tuple(float(x) for x in text.split(","))
