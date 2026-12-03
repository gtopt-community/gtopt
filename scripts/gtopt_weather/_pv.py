# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Irradiance -> per-unit AC PV output, by role.

Two engines behind ``--pv-model``:

* ``pvlib`` -- ``re2gtopt._pv.pv_plant_cf`` (SPA sun position, DIRINT /
  source decomposition, Perez transposition, single-axis backtracking,
  Faiman cell temperature, PVWatts DC and inverter): the transmission
  PV model, reused as is.  Needs the optional ``pvlib`` package.
* ``simple`` -- a documented, dependency-free model (this module):

  1. sun position at the hour centre (label = hour start, UTC):
     Spencer (1971) declination and equation of time, the hour angle,
     zenith ``Z`` and azimuth ``A`` (from north, clockwise);
  2. beam and diffuse: the source's DNI / DHI, or the Erbs et al.
     (1982) diffuse fraction of the clearness index when absent;
  3. plane of array, isotropic sky (Liu & Jordan 1963):
     ``POA = DNI·cos θ + DHI·(1 + cos β)/2 + GHI·ρ·(1 − cos β)/2``;
     ``fixed`` mounting at tilt β facing ``azimuth`` (default: the
     equator), or ``single-axis`` (horizontal N-S axis, ideal rotation
     ``atan2(s_E, s_up)`` clipped at ±``max_angle``, no backtracking);
  4. Faiman cell temperature ``T_c = T_a + POA / (U0 + U1·v)``
     (U0 = 25, U1 = 6.84);
  5. PVWatts DC ``ILR · POA/1000 · (1 + γ (T_c − 25))``, γ = −0.35 %/K,
     times ``(1 − soiling)(1 − dc_loss)``;
  6. inverter efficiency and clipping at 1 p.u. AC, then
     ``(1 − ac_loss) · availability``.

  It overestimates the single-axis output at low sun (no backtracking,
  no shading) by a few percent of the annual energy; use ``pvlib`` for
  plant-level studies.

Role defaults (:data:`ROLE_DEFAULTS`): utility ``pv_plant`` tracks
(single-axis, ILR 1.3); ``pmgd`` is fixed at 20° (ILR 1.25); ``rooftop``
is fixed at 20° with more soiling and a small inverter ratio.  Location
overrides (``tracking, tilt, azimuth, dc_ac_ratio, soiling``) win.
"""

from __future__ import annotations

import importlib.util
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, replace
from datetime import datetime
from typing import Any

import numpy as np
import numpy.typing as npt

FloatArray = npt.NDArray[np.float64]

PV_MODELS = ("auto", "simple", "pvlib")
SOLAR_CONSTANT = 1361.0


@dataclass(frozen=True)
class SimplePV:
    """Assumptions of the simple model (see the module text)."""

    tracking: str = "single-axis"
    tilt: float | None = None  # fixed: default 20 deg
    azimuth: float | None = None  # fixed: default the equator
    max_angle: float = 60.0
    albedo: float = 0.2
    dc_ac_ratio: float = 1.3
    soiling: float = 0.03
    dc_loss: float = 0.07
    gamma_pdc: float = -0.0035
    u0: float = 25.0
    u1: float = 6.84
    inverter_efficiency: float = 0.98
    ac_loss: float = 0.01
    availability: float = 0.98

    def validate(self) -> None:
        """Raise on an invalid option."""
        if self.tracking not in ("fixed", "single-axis"):
            raise ValueError("pv tracking must be fixed or single-axis")
        for name in ("soiling", "dc_loss", "ac_loss"):
            if not 0.0 <= getattr(self, name) < 1.0:
                raise ValueError(f"pv {name} must be in [0, 1)")
        if self.dc_ac_ratio <= 0:
            raise ValueError("pv dc_ac_ratio must be > 0")
        if not 0.0 < self.availability <= 1.0:
            raise ValueError("pv availability must be in (0, 1]")


ROLE_DEFAULTS: dict[str, SimplePV] = {
    "pv_plant": SimplePV(),
    "pmgd": SimplePV(tracking="fixed", tilt=20.0, dc_ac_ratio=1.25),
    "rooftop": SimplePV(
        tracking="fixed", tilt=20.0, dc_ac_ratio=1.1, soiling=0.05, dc_loss=0.1
    ),
}


def role_options(role: str, overrides: Mapping[str, Any] | None = None) -> SimplePV:
    """The defaults of a PV role with the location overrides applied."""
    base = ROLE_DEFAULTS[role]
    over = {k: v for k, v in (overrides or {}).items() if v is not None}
    return replace(base, **over) if over else base


# ---------------------------------------------------------------------------
# Sun
# ---------------------------------------------------------------------------


def sun_position(
    times: Sequence[datetime], lat: float, lon: float, offset_min: float = 30.0
) -> tuple[FloatArray, FloatArray, FloatArray]:
    """cos(zenith), azimuth [deg from north, clockwise] and the
    extraterrestrial normal irradiance at ``t + offset_min`` (UTC)."""
    t64 = np.array(times, dtype="datetime64[m]") + np.timedelta64(int(offset_min), "m")
    year_start = t64.astype("datetime64[Y]")
    minutes = (t64 - year_start).astype(np.float64)
    doy = np.floor(minutes / 1440.0) + 1.0
    hour = (minutes % 1440.0) / 60.0
    g = 2.0 * np.pi / 365.0 * (doy - 1.0 + (hour - 12.0) / 24.0)
    eqt = 229.18 * (
        0.000075
        + 0.001868 * np.cos(g)
        - 0.032077 * np.sin(g)
        - 0.014615 * np.cos(2 * g)
        - 0.040849 * np.sin(2 * g)
    )
    decl = (
        0.006918
        - 0.399912 * np.cos(g)
        + 0.070257 * np.sin(g)
        - 0.006758 * np.cos(2 * g)
        + 0.000907 * np.sin(2 * g)
        - 0.002697 * np.cos(3 * g)
        + 0.00148 * np.sin(3 * g)
    )
    tst = hour * 60.0 + eqt + 4.0 * lon
    ha = np.radians(tst / 4.0 - 180.0)
    phi = np.radians(lat)
    cosz = np.sin(phi) * np.sin(decl) + np.cos(phi) * np.cos(decl) * np.cos(ha)
    az = np.degrees(
        np.arctan2(np.sin(ha), np.cos(ha) * np.sin(phi) - np.tan(decl) * np.cos(phi))
    )
    az = (az + 180.0) % 360.0
    e0 = SOLAR_CONSTANT * (1.0 + 0.033 * np.cos(2.0 * np.pi * doy / 365.0))
    return np.clip(cosz, -1.0, 1.0), az, e0


def erbs(
    ghi: FloatArray, cosz: FloatArray, e0: FloatArray
) -> tuple[FloatArray, FloatArray]:
    """Erbs et al. (1982): DNI and DHI from GHI."""
    mu = np.maximum(cosz, 0.065)
    kt = np.clip(np.where(cosz > 0, ghi / (e0 * mu), 0.0), 0.0, 1.0)
    kd = np.where(
        kt <= 0.22,
        1.0 - 0.09 * kt,
        np.where(
            kt <= 0.8,
            0.9511 - 0.1604 * kt + 4.388 * kt**2 - 16.638 * kt**3 + 12.336 * kt**4,
            0.165,
        ),
    )
    dhi = np.clip(kd * ghi, 0.0, ghi)
    dni = np.where(cosz > 0.065, (ghi - dhi) / mu, 0.0)
    return np.maximum(dni, 0.0), dhi


def _sun_vector(
    cosz: FloatArray, az: FloatArray
) -> tuple[FloatArray, FloatArray, FloatArray]:
    sinz = np.sqrt(np.maximum(1.0 - cosz**2, 0.0))
    a = np.radians(az)
    return sinz * np.sin(a), sinz * np.cos(a), cosz  # east, north, up


def surface(
    opt: SimplePV, lat: float, cosz: FloatArray, az: FloatArray
) -> tuple[FloatArray, FloatArray]:
    """cos(angle of incidence) and the surface tilt [rad] per hour."""
    se, sn, su = _sun_vector(cosz, az)
    if opt.tracking == "single-axis":
        theta = np.arctan2(se, np.where(su > 0, su, 1e-6))
        lim = np.radians(opt.max_angle)
        theta = np.clip(theta, -lim, lim)
        cos_aoi = se * np.sin(theta) + su * np.cos(theta)
        return np.clip(cos_aoi, 0.0, 1.0), np.abs(theta)
    beta = np.radians(opt.tilt if opt.tilt is not None else 20.0)
    gamma = np.radians(
        opt.azimuth if opt.azimuth is not None else (0.0 if lat < 0 else 180.0)
    )
    ne, nn, nu = (
        np.sin(beta) * np.sin(gamma),
        np.sin(beta) * np.cos(gamma),
        np.cos(beta),
    )
    cos_aoi = se * ne + sn * nn + su * nu
    return np.clip(cos_aoi, 0.0, 1.0), np.full_like(cosz, beta)


def simple_pv_cf(
    times: Sequence[datetime],
    ghi: FloatArray,
    temperature: FloatArray,
    lat: float,
    lon: float,
    opt: SimplePV,
    *,
    dni: FloatArray | None = None,
    dhi: FloatArray | None = None,
    wind_speed: FloatArray | None = None,
) -> FloatArray:
    """Per-unit AC output (hour-start labels, UTC times)."""
    opt.validate()
    ghi = np.maximum(np.asarray(ghi, dtype=float), 0.0)
    cosz, az, e0 = sun_position(times, lat, lon)
    if dni is None or dhi is None:
        dni, dhi = erbs(ghi, cosz, e0)
    dni = np.where(cosz > 0, np.maximum(dni, 0.0), 0.0)
    dhi = np.clip(dhi, 0.0, None)
    # hours whose centre is below the horizon but with irradiance (the
    # sunrise / sunset hour) keep their energy as diffuse
    dhi = np.where(cosz > 0, dhi, ghi)
    cos_aoi, beta = surface(opt, lat, cosz, az)
    poa = (
        dni * cos_aoi
        + dhi * (1.0 + np.cos(beta)) / 2.0
        + ghi * opt.albedo * (1.0 - np.cos(beta)) / 2.0
    )
    poa = np.maximum(poa, 0.0) * (1.0 - opt.soiling)
    wsp = (
        np.full_like(ghi, 1.0) if wind_speed is None else np.asarray(wind_speed, float)
    )
    t_cell = np.asarray(temperature, float) + poa / (
        opt.u0 + opt.u1 * np.maximum(wsp, 0.0)
    )
    dc = opt.dc_ac_ratio * poa / 1000.0 * (1.0 + opt.gamma_pdc * (t_cell - 25.0))
    dc = np.maximum(dc, 0.0) * (1.0 - opt.dc_loss)
    ac = np.minimum(dc * opt.inverter_efficiency, 1.0)
    return np.clip(ac * (1.0 - opt.ac_loss) * opt.availability, 0.0, 1.0)


# ---------------------------------------------------------------------------
# Engine choice
# ---------------------------------------------------------------------------


def have_pvlib() -> bool:
    """True when pvlib can be imported."""
    return importlib.util.find_spec("pvlib") is not None


def resolve_model(name: str) -> str:
    """``auto`` -> ``pvlib`` when installed, else ``simple``."""
    if name not in PV_MODELS:
        raise ValueError(f"pv model must be one of {PV_MODELS}")
    if name == "auto":
        return "pvlib" if have_pvlib() else "simple"
    if name == "pvlib" and not have_pvlib():
        raise RuntimeError("--pv-model pvlib needs pvlib: pip install pvlib")
    return name


def pv_cf(
    model: str,
    times: Sequence[datetime],
    weather: Mapping[str, FloatArray],
    lat: float,
    lon: float,
    opt: SimplePV,
) -> FloatArray:
    """Per-unit output with the resolved engine; ``weather`` holds
    ``ghi, temperature`` and optionally ``dni, dhi, wind_speed``."""
    if model == "pvlib":
        # pylint: disable=import-outside-toplevel
        from re2gtopt import _pv as rpv

        popt = rpv.PVOptions(
            tracking=opt.tracking,
            tilt=opt.tilt if opt.tracking == "fixed" and opt.tilt is not None else None,
            azimuth=opt.azimuth,
            max_angle=opt.max_angle,
            albedo=opt.albedo,
            dc_ac_ratio=opt.dc_ac_ratio,
            soiling=opt.soiling,
            dc_loss=opt.dc_loss,
            gamma_pdc=opt.gamma_pdc,
            inverter_efficiency=opt.inverter_efficiency,
            ac_loss=opt.ac_loss,
            availability=opt.availability,
            decomposition="source" if "dni" in weather and "dhi" in weather else "erbs",
        )
        return rpv.pv_plant_cf(
            times,
            weather["ghi"],
            lat,
            lon,
            popt,
            temperature_c=weather.get("temperature"),
            wind_speed=weather.get("wind_speed"),
            dni=weather.get("dni"),
            dhi=weather.get("dhi"),
        ).cf
    return simple_pv_cf(
        times,
        weather["ghi"],
        weather["temperature"],
        lat,
        lon,
        opt,
        dni=weather.get("dni"),
        dhi=weather.get("dhi"),
        wind_speed=weather.get("wind_speed"),
    )
