# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic Explorador Solar and Open-Meteo replies (no network).

One "true" weather (a clear-sky cycle times a daily cloud factor shared
by every point, a seasonal + diurnal temperature with a shared daily
anomaly) is served twice: by the fake Explorador as is, and by the fake
ERA5 with a known bias (GHI × 1.1, temperature − 1.5 °C)."""

from __future__ import annotations

import json
import urllib.parse
from datetime import datetime, timedelta

import numpy as np

from gtopt_weather import _pv

GHI_FACTOR = 1.1
T_SHIFT = -1.5


def truth(lat: float, lon: float, times: list[datetime]) -> dict[str, np.ndarray]:
    """True hourly weather at UTC hour-start ``times``."""
    cosz, _, e0 = _pv.sun_position(times, lat, lon)
    day = np.array([(t - datetime(2000, 1, 1)).days for t in times])
    rng = np.random.default_rng(7)
    cloud_by_day = rng.uniform(0.3, 1.0, 20000)
    anom_by_day = rng.normal(0.0, 2.0, 20000)
    cloud = cloud_by_day[day]
    ghi = np.maximum(0.75 * e0 * np.maximum(cosz, 0.0) * cloud, 0.0)
    doy = np.array([t.timetuple().tm_yday for t in times])
    hour = np.array([(t.hour - 4) % 24 for t in times])
    temp = (
        15.0
        + 6.0 * np.cos(2 * np.pi * (doy - 15) / 365.0)
        - 0.1 * abs(lat + 30)
        + 6.0 * np.sin(2 * np.pi * (hour - 9) / 24.0)
        + anom_by_day[day]
    )
    dhi = ghi * (1.2 - cloud) * 0.5
    dni = np.where(cosz > 0.1, (ghi - dhi) / np.maximum(cosz, 0.1), 0.0)
    wind = 3.0 + np.sin(2 * np.pi * hour / 24.0)
    return {"ghi": ghi, "dhi": dhi, "dni": dni, "temperature": temp, "wind": wind}


def _hours(start: datetime, end: datetime) -> list[datetime]:
    n = int((end - start).total_seconds() // 3600)
    return [start + timedelta(hours=h) for h in range(n)]


def solar_csv(lat: float, lon: float, first: int = 2004, last: int = 2006) -> str:
    """An hourly DHC_E file (local UTC−4 stamps, hour-centre label)."""
    local = _hours(datetime(first, 1, 1), datetime(last + 1, 1, 1))
    utc = [t + timedelta(hours=4) for t in local]
    w = truth(lat, lon, utc)
    lines = [
        "VERSION DEL MODELO,synthetic",
        f"LATITUD,{lat}",
        f"LONGITUD,{lon}",
        "",
        "VARIABLE,UNIDAD,DESCRIPCION",
        "ghi,W/m2,global horizontal",
        "",
        "Fecha/Hora,ghi,dni,difh,temp,vel",
    ]
    for k, t in enumerate(local):
        lines.append(
            f"{t:%Y-%m-%d %H:%M:%S},{w['ghi'][k]:.2f},{w['dni'][k]:.2f},"
            f"{w['dhi'][k]:.2f},{w['temperature'][k]:.3f},{w['wind'][k]:.2f}"
        )
    return "\n".join(lines) + "\n"


def era5_json(url: str) -> bytes:
    """An Open-Meteo archive reply for the URL's points and year."""
    q = urllib.parse.parse_qs(urllib.parse.urlparse(url).query)
    lats = [float(x) for x in q["latitude"][0].split(",")]
    lons = [float(x) for x in q["longitude"][0].split(",")]
    year = int(q["start_date"][0][:4])
    times = _hours(datetime(year, 1, 1), datetime(year + 1, 1, 1))
    out = []
    for la, lo in zip(lats, lons):
        # Open-Meteo radiation at t is the mean over the PRECEDING hour
        w = truth(la, lo, [t - timedelta(hours=1) for t in times])
        wt = truth(la, lo, times)
        hourly = {
            "time": [f"{t:%Y-%m-%dT%H:%M}" for t in times],
            "temperature_2m": list(wt["temperature"] + T_SHIFT),
            "surface_pressure": [1000.0] * len(times),
            "wind_speed_10m": list(wt["wind"] * 1.3),
            "wind_speed_100m": list(wt["wind"] * 1.8),
            "wind_direction_10m": [200.0] * len(times),
            "wind_direction_100m": [210.0] * len(times),
            "shortwave_radiation": list(w["ghi"] * GHI_FACTOR),
            "direct_normal_irradiance": list(w["dni"] * GHI_FACTOR),
            "diffuse_radiation": list(w["dhi"] * GHI_FACTOR),
        }
        out.append({"latitude": la, "longitude": lo, "hourly": hourly})
    return json.dumps(out if len(out) > 1 else out[0]).encode()


class FakeGet:  # pylint: disable=too-few-public-methods
    """Routes the URLs of both sources; counts the requests."""

    def __init__(self, first: int = 2004, last: int = 2006) -> None:
        self.calls: list[str] = []
        self.first, self.last = first, last

    def __call__(self, url: str) -> bytes:
        self.calls.append(url)
        if "python-router" in url:
            body = json.loads(urllib.parse.unquote(url.split("/python-router/", 1)[1]))
            d = body["datos"]
            return json.dumps({"response": f"{d['lat']}_{d['lon']}.csv"}).encode()
        if "/temp/" in url:
            name = url.rsplit("/", 1)[1][: -len(".csv")]
            la, lo = (float(x) for x in name.split("_"))
            return solar_csv(la, lo, self.first, self.last).encode()
        return era5_json(url)
