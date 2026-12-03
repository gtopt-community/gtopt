# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Hourly weather of every scenario at every location.

Sources (``SourceConfig.mode``):

* ``era5-bc`` (default) -- ERA5 from the Open-Meteo archive for every
  weather year, quantile-mapped per location, month and local hour onto
  the Explorador Solar hourly series on the overlap years (2004-2016 by
  default): one homogeneous method for every year 1940-present;
* ``era5`` -- ERA5 as is (no Explorador download);
* ``explorador-solar`` -- the Explorador Solar series itself (weather
  years 2004-2016 only): one source, no correction.

All fetching goes through ``gtopt_shared.weather_source`` (the clients
``dlr2gtopt`` and ``re2gtopt`` use) and a polite file cache; the
Explorador hourly download needs the user's download-profile
declaration (``--explorador-solar-profile``), never chosen here.

Labels: every series is on UTC hour-start labels (the value of t is the
mean over [t, t+1]); the local calendar is a fixed UTC offset (−4,
Chilean standard time, as PLP block maps).
"""

from __future__ import annotations

import logging
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from datetime import datetime, timedelta
from typing import Any

import numpy as np
import numpy.typing as npt

from gtopt_shared import explorador_solar as es
from gtopt_shared import weather_source as ws
from gtopt_weather import _biascorr as bc
from gtopt_weather import _pv
from gtopt_weather._locations import Location
from gtopt_weather._manifest import WeatherScenario

logger = logging.getLogger("gtopt_weather")

FloatArray = npt.NDArray[np.float64]
IntArray = npt.NDArray[np.int64]

MODES = ("era5-bc", "era5", "explorador-solar")
FIELDS = ("temperature", "ghi", "dni", "dhi", "wind_speed")
"""Hourly fields of a scenario [°C, W/m², W/m², W/m², m/s at 10 m]."""
WIND_HEIGHT = 10.0


class BuildError(ValueError):
    """A build cannot be made as asked."""


@dataclass(frozen=True)
class SourceConfig:
    """Where the weather comes from and how it is corrected."""

    mode: str = "era5-bc"
    era5_model: str = "era5"
    overlap_years: tuple[int, ...] = tuple(
        range(es.SOLAR_FIRST_YEAR, es.SOLAR_LAST_YEAR + 1)
    )
    solar_profile: str | None = None
    solar_profile_other: str | None = None
    api_key: str | None = None
    base_url: str | None = None
    utc_offset: float = -4.0
    n_q: int = 51
    window: int = 0
    bc_fields: tuple[str, ...] = ("temperature", "ghi")

    def validate(self, years: Sequence[int]) -> None:
        """Raise when the mode cannot give ``years``."""
        if self.mode not in MODES:
            raise BuildError(f"source mode must be one of {MODES}")
        if self.mode in ("era5-bc", "explorador-solar") and not self.solar_profile:
            raise BuildError(
                f"source mode {self.mode} needs the Explorador Solar hourly "
                "series: pass --explorador-solar-profile (the site's "
                "download-profile declaration; chosen by the user, no default)"
            )
        for f in self.bc_fields:
            if f not in bc.FIELD_KIND:
                raise BuildError(
                    f"bias-correction field must be in {sorted(bc.FIELD_KIND)}"
                )
        if self.mode == "explorador-solar":
            bad = [
                y for y in years if not es.SOLAR_FIRST_YEAR <= y <= es.SOLAR_LAST_YEAR
            ]
            if bad:
                raise BuildError(
                    f"weather years {bad} are outside the Explorador Solar "
                    f"record {es.SOLAR_FIRST_YEAR}-{es.SOLAR_LAST_YEAR}; use "
                    "--source era5-bc"
                )
        if self.mode == "era5-bc":
            bad = [
                y
                for y in self.overlap_years
                if not es.SOLAR_FIRST_YEAR <= y <= es.SOLAR_LAST_YEAR
            ]
            if bad or not self.overlap_years:
                raise BuildError(
                    f"overlap years must be within {es.SOLAR_FIRST_YEAR}-{es.SOLAR_LAST_YEAR}"
                )

    def sources_dict(self) -> dict[str, Any]:
        """Manifest ``sources`` (never the API key)."""
        out: dict[str, Any] = {"mode": self.mode}
        if self.mode in ("era5-bc", "era5"):
            cov = ws.coverage("open-meteo", self.era5_model)
            out["era5"] = {
                "model": self.era5_model,
                "resolution": cov.resolution,
                "endpoint": "customer" if self.api_key else (self.base_url or "free"),
                "url": cov.url,
                "licence": cov.licence,
                "attribution": "Contains modified Copernicus Climate Change "
                "Service information (ERA5); weather data by Open-Meteo.com "
                "(CC BY 4.0)",
                "wind_height_m": WIND_HEIGHT,
            }
        if self.mode in ("era5-bc", "explorador-solar"):
            cov = ws.coverage("explorador-solar", "hourly")
            out["explorador_solar"] = {
                "product": "DHC_E hourly",
                "period": [es.SOLAR_FIRST_YEAR, es.SOLAR_LAST_YEAR],
                "resolution": cov.resolution,
                "url": es.SOLAR_URL,
                "licence": es.LICENCE,
                "attribution": "Explorador Solar, Ministerio de Energia de "
                "Chile / DGF Universidad de Chile (Molina et al. 2017, "
                "doi:10.1038/s41598-017-13761-x)",
                "download_profile": self.solar_profile,
            }
        return out

    def bc_dict(self) -> dict[str, Any]:
        """Manifest ``bias_correction`` (without the fitted tables)."""
        if self.mode != "era5-bc":
            return {"method": "none", "version": None}
        return {
            "method": bc.BC_METHOD,
            "version": bc.BC_VERSION,
            "reference": "explorador_solar",
            "overlap_years": list(self.overlap_years),
            "fields": list(self.bc_fields),
            "quantiles": self.n_q,
            "hour_window": self.window,
            "components": "DNI, DHI scaled by the GHI correction ratio",
        }


def local_month_hour(
    times: Sequence[datetime], utc_offset: float
) -> tuple[IntArray, IntArray]:
    """Local (fixed offset) month 1-12 and hour 0-23 of UTC hour-start times."""
    t = np.array(times, dtype="datetime64[h]") + np.timedelta64(
        int(round(utc_offset)), "h"
    )
    month = (t.astype("datetime64[M]").astype(np.int64) % 12 + 1).astype(np.int64)
    hour = (t - t.astype("datetime64[D]")).astype(np.int64)
    return month, hour


@dataclass
class ScenarioWeather:
    """Hourly weather of one scenario: field -> (hours, locations), UTC."""

    scenario: WeatherScenario
    times: list[datetime]
    data: dict[str, FloatArray]
    pv_cf: dict[str, FloatArray] = field(default_factory=dict)  # location -> (hours,)


@dataclass
class WeatherSet:
    """Everything a build fetched and fitted."""

    locations: list[Location]
    scenarios: list[ScenarioWeather]
    tables: dict[str, dict[str, bc.QMTable]] = field(default_factory=dict)
    raw: dict[int, dict[str, FloatArray]] = field(default_factory=dict)
    provenance: dict[str, Any] = field(default_factory=dict)


def _rows_of_year(times: Sequence[datetime], year: int) -> IntArray:
    return np.array([i for i, t in enumerate(times) if t.year == year], dtype=np.int64)


def _common_rows(
    a: Sequence[datetime], b: Sequence[datetime]
) -> tuple[IntArray, IntArray]:
    ib = {t: i for i, t in enumerate(b)}
    pairs = [(i, ib[t]) for i, t in enumerate(a) if t in ib]
    if not pairs:
        raise BuildError("ERA5 and Explorador Solar share no hours")
    arr = np.array(pairs, dtype=np.int64)
    return arr[:, 0], arr[:, 1]


def fit_tables(
    era5: ws.PointWeather,
    solar: ws.PointWeather,
    locations: Sequence[Location],
    cfg: SourceConfig,
) -> dict[str, dict[str, bc.QMTable]]:
    """QM tables per location and field on the overlap hours."""
    keep = set(cfg.overlap_years)
    ie, isol = _common_rows(era5.times, solar.times)
    sel = np.array([era5.times[i].year in keep for i in ie], dtype=bool)
    ie, isol = ie[sel], isol[sel]
    month, hour = local_month_hour([era5.times[i] for i in ie], cfg.utc_offset)
    out: dict[str, dict[str, bc.QMTable]] = {}
    for j, loc in enumerate(locations):
        out[loc.name] = {}
        for f in cfg.bc_fields:
            out[loc.name][f] = bc.fit_qm(
                era5.data[f][ie, j],
                solar.data[f][isol, j],
                month,
                hour,
                field=f,
                n_q=cfg.n_q,
                window=cfg.window,
            )
    return out


def correct(
    data: Mapping[str, FloatArray],
    tables: Mapping[str, bc.QMTable],
    month: IntArray,
    hour: IntArray,
) -> dict[str, FloatArray]:
    """One location's hourly fields corrected (GHI components rescaled)."""
    out = {k: np.asarray(v, dtype=float).copy() for k, v in data.items()}
    if "temperature" in tables:
        out["temperature"] = bc.apply_qm(
            tables["temperature"], out["temperature"], month, hour
        )
    if "ghi" in tables:
        ghi_bc = bc.apply_qm(tables["ghi"], out["ghi"], month, hour)
        comps: dict[str, FloatArray] = {k: out[k] for k in ("dni", "dhi") if k in out}
        out.update(bc.rescale_components(out["ghi"], ghi_bc, comps))
        out["ghi"] = ghi_bc
    return out


def _points(locations: Sequence[Location]) -> list[tuple[float, float]]:
    return [(x.lat, x.lon) for x in locations]


def fetch_era5(
    cache: ws.Fetcher,
    locations: Sequence[Location],
    years: Sequence[int],
    cfg: SourceConfig,
) -> ws.PointWeather:
    """ERA5 (Open-Meteo archive) at the locations, one request per year."""
    return ws.open_meteo_points(
        cache,
        _points(locations),
        sorted(set(years)),
        model=cfg.era5_model,
        height=WIND_HEIGHT,
        api_key=cfg.api_key,
        base_url=cfg.base_url,
    )


def fetch_solar(
    cache: ws.Fetcher, locations: Sequence[Location], cfg: SourceConfig
) -> ws.PointWeather:
    """Explorador Solar hourly series at the locations (one per point)."""
    opt = es.SolarOptions(
        profile=cfg.solar_profile,
        profile_other=cfg.solar_profile_other,
        utc_offset=cfg.utc_offset,
    )
    return ws.solar_hourly_points(cache, _points(locations), opt, height=WIND_HEIGHT)


def _year_fields(
    pw: ws.PointWeather, year: int, j: int
) -> tuple[list[datetime], dict[str, FloatArray]]:
    rows = _rows_of_year(pw.times, year)
    if rows.size == 0:
        raise BuildError(f"no hours of {year} in the fetched weather")
    return [pw.times[i] for i in rows], {
        f: pw.data[f][rows, j] for f in FIELDS if f in pw.data
    }


def build_weather(
    cache: ws.Fetcher,
    locations: Sequence[Location],
    scenarios: Sequence[WeatherScenario],
    cfg: SourceConfig,
    *,
    pv_model: str = "auto",
    warming_year: int | None = None,
    keep_raw: bool = False,
) -> WeatherSet:
    """Fetch, correct and convert the hourly weather of every scenario.

    The scenario temperature is shifted by its warming at
    ``warming_year`` (default: the warming base year), before the PV
    model runs; block schedules re-apply the warming per stage year."""
    years = sorted({s.weather_year for s in scenarios})
    cfg.validate(years)
    engine = _pv.resolve_model(pv_model)
    era5 = solar = None
    tables: dict[str, dict[str, bc.QMTable]] = {}
    if cfg.mode in ("era5-bc", "era5"):
        need = years + (list(cfg.overlap_years) if cfg.mode == "era5-bc" else [])
        era5 = fetch_era5(cache, locations, need, cfg)
    if cfg.mode in ("era5-bc", "explorador-solar"):
        solar = fetch_solar(cache, locations, cfg)
    if cfg.mode == "era5-bc":
        if era5 is None or solar is None:
            raise RuntimeError("era5-bc needs both the ERA5 and the solar series")
        tables = fit_tables(era5, solar, locations, cfg)
    src = solar if cfg.mode == "explorador-solar" else era5
    if src is None:
        raise ValueError(f"unknown weather mode {cfg.mode!r}")
    out: list[ScenarioWeather] = []
    raw_keep: dict[int, dict[str, FloatArray]] = {}
    for sc in scenarios:
        times: list[datetime] = []
        data: dict[str, FloatArray] = {}
        raw_cols: dict[str, FloatArray] = {}
        pv: dict[str, FloatArray] = {}
        for j, loc in enumerate(locations):
            times, f = _year_fields(src, sc.weather_year, j)
            month, hour = local_month_hour(times, cfg.utc_offset)
            if keep_raw:
                for k in ("temperature", "ghi"):
                    raw_cols.setdefault(
                        k, np.full((len(times), len(locations)), np.nan)
                    )[:, j] = f[k]
            if tables:
                f = correct(f, tables[loc.name], month, hour)
            yr = warming_year if warming_year is not None else sc.warming.base_year
            shift = np.array([sc.warming.delta(yr, int(m)) for m in range(1, 13)])
            f["temperature"] = f["temperature"] + shift[month - 1]
            for k, v in f.items():
                data.setdefault(k, np.full((len(times), len(locations)), np.nan))[
                    :, j
                ] = v
            if loc.is_pv:
                opt = _pv.role_options(loc.role, loc.pv)
                pv[loc.name] = _pv.pv_cf(engine, times, f, loc.lat, loc.lon, opt)
        out.append(ScenarioWeather(sc, times, data, pv))
        if keep_raw:
            raw_keep[sc.uid] = raw_cols
    prov: dict[str, Any] = {
        "pv_model": engine,
        "requests": getattr(cache, "requests", None),
        "warming_year": warming_year,
    }
    if tables:
        prov["bias_correction_summary"] = {
            name: {f: t.summary() for f, t in per.items()}
            for name, per in tables.items()
        }
    return WeatherSet(list(locations), out, tables, raw_keep, prov)


# ---------------------------------------------------------------------------
# The 8760 h local year of a scenario
# ---------------------------------------------------------------------------


def local_year_index(times: Sequence[datetime], utc_offset: float) -> IntArray:
    """Row of each of the 8760 hours of the local standard-time year
    (non-leap calendar; 29 February dropped).

    The UTC year Y seen in local time starts with the last hours of
    local 31 December Y−1: those rows fill the matching slots of local
    31 December (night hours), so every slot is the same weather year
    and none is missing.  Up to 48 slots without data (a source in
    local time, cut at its first or last UTC hours) take the same hour
    of the neighbouring day."""
    hoy = np.full(8760, -1, dtype=np.int64)
    shift = timedelta(hours=utc_offset)
    cum = np.cumsum([0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31])
    for i, t in enumerate(times):
        loc = t + shift
        if loc.month == 2 and loc.day == 29:
            continue
        k = int((cum[loc.month - 1] + loc.day - 1) * 24 + loc.hour)
        if hoy[k] < 0 or loc.year == times[len(times) // 2].year:
            hoy[k] = i
    missing = np.flatnonzero(hoy < 0)
    if missing.size > 48:
        raise BuildError(f"{missing.size} local hours of the year have no data")
    # a source in local time (the Explorador Solar's first / last UTC
    # hours) lacks a few slots: the same hour of the day before (else after)
    for k in missing:
        for d in (-24, 24, -48, 48):
            if 0 <= k + d < 8760 and hoy[k + d] >= 0:
                hoy[k] = hoy[k + d]
                break
    return hoy
