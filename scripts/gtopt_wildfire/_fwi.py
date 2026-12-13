# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Canadian Forest Fire Weather Index (FWI) System, daily equations.

Pure-Python implementation of the six FWI System codes and indices of
Van Wagner (1987), *Development and structure of the Canadian Forest Fire
Weather Index System*, Canadian Forestry Service, Forestry Technical
Report 35, with the latitude-dependent day-length factors of the
Canadian Forest Service reference code (Wang, Anderson & Suddaby 2015,
*Updated source code for calculating fire danger indices in the Canadian
Forest Fire Weather Index System*, Information Report NOR-X-424; the
``cffdrs`` R package), which extends the DMC / DC day-length tables to
the southern hemisphere.

Inputs are the noon local-standard-time weather of each day: temperature
[deg C], relative humidity [%], 10 m wind speed [km/h] and the 24 h
precipitation ending at noon [mm].  The codes are recursive (yesterday's
FFMC / DMC / DC feed today's), so a run starts from the standard start-up
values (FFMC 85, DMC 6, DC 15) a few weeks before the days of interest.

Danger classes: the European Forest Fire Information System (EFFIS) FWI
class bounds, also used by GWIS: low < 5.2, moderate 5.2-11.2, high
11.2-21.3, very high 21.3-38.0, extreme 38.0-50.0, very extreme >= 50.0.
"""

from __future__ import annotations

import math
from collections.abc import Sequence
from dataclasses import dataclass

FFMC0 = 85.0
DMC0 = 6.0
DC0 = 15.0

# Effective day length for the DMC [h], per month (cffdrs dmcCalc).
_DMC_DAY_LENGTH = {
    "n_high": (6.5, 7.5, 9.0, 12.8, 13.9, 13.9, 12.4, 10.9, 9.4, 8.0, 7.0, 6.0),
    "n_low": (7.9, 8.4, 8.9, 9.5, 9.9, 10.2, 10.1, 9.7, 9.1, 8.6, 8.1, 7.8),
    "s_low": (10.1, 9.6, 9.1, 8.5, 8.1, 7.8, 7.9, 8.3, 8.9, 9.4, 9.9, 10.2),
    "s_high": (11.5, 10.5, 9.2, 7.9, 6.8, 6.2, 6.5, 7.4, 8.7, 10.0, 11.2, 11.8),
}
# Day-length adjustment for the DC, per month (cffdrs dcCalc).
_DC_DAY_FACTOR = {
    "north": (-1.6, -1.6, -1.6, 0.9, 3.8, 5.8, 6.4, 5.0, 2.4, 0.4, -1.6, -1.6),
    "south": (6.4, 5.0, 2.4, 0.4, -1.6, -1.6, -1.6, -1.6, -1.6, 0.9, 3.8, 5.8),
}

EFFIS_BOUNDS = (5.2, 11.2, 21.3, 38.0, 50.0)
EFFIS_CLASSES = (
    "low",
    "moderate",
    "high",
    "very_high",
    "extreme",
    "very_extreme",
)


def dmc_day_length(lat: float, month: int) -> float:
    """Effective day length of the DMC for ``lat`` [deg] and ``month``."""
    m = month - 1
    if lat > 30.0:
        return _DMC_DAY_LENGTH["n_high"][m]
    if lat > 10.0:
        return _DMC_DAY_LENGTH["n_low"][m]
    if lat >= -10.0:
        return 9.0
    if lat >= -30.0:
        return _DMC_DAY_LENGTH["s_low"][m]
    return _DMC_DAY_LENGTH["s_high"][m]


def dc_day_factor(lat: float, month: int) -> float:
    """Day-length adjustment of the DC for ``lat`` [deg] and ``month``."""
    if lat > 20.0:
        return _DC_DAY_FACTOR["north"][month - 1]
    if lat < -20.0:
        return _DC_DAY_FACTOR["south"][month - 1]
    return 1.4


def ffmc(prev: float, temp: float, rh: float, wind: float, rain: float) -> float:
    """Fine Fuel Moisture Code (Van Wagner 1987, eqs. 1-10)."""
    rh = min(max(rh, 0.0), 100.0)
    mo = 147.2 * (101.0 - prev) / (59.5 + prev)
    if rain > 0.5:
        rf = rain - 0.5
        wet = 42.5 * rf * math.exp(-100.0 / (251.0 - mo)) * (1 - math.exp(-6.93 / rf))
        if mo > 150.0:
            wet += 0.0015 * (mo - 150.0) ** 2 * math.sqrt(rf)
        mo = min(mo + wet, 250.0)
    shared = 11.0 * math.exp((rh - 100.0) / 10.0) + 0.18 * (21.1 - temp) * (
        1 - math.exp(-0.115 * rh)
    )
    ed = 0.942 * rh**0.679 + shared
    m = mo
    if mo > ed:
        kl = 0.424 * (1 - (rh / 100.0) ** 1.7) + 0.0694 * math.sqrt(wind) * (
            1 - (rh / 100.0) ** 8
        )
        kw = kl * 0.581 * math.exp(0.0365 * temp)
        m = ed + (mo - ed) / 10.0**kw
    elif mo < ed:
        ew = (
            0.618 * rh**0.753
            + 10.0 * math.exp((rh - 100.0) / 10.0)
            + 0.18 * (21.1 - temp) * (1 - math.exp(-0.115 * rh))
        )
        if mo < ew:
            dry = (100.0 - rh) / 100.0
            kl = 0.424 * (1 - dry**1.7) + 0.0694 * math.sqrt(wind) * (1 - dry**8)
            kw = kl * 0.581 * math.exp(0.0365 * temp)
            m = ew - (ew - mo) / 10.0**kw
    return min(max(59.5 * (250.0 - m) / (147.2 + m), 0.0), 101.0)


def dmc(
    prev: float, temp: float, rh: float, rain: float, lat: float, month: int
) -> float:
    """Duff Moisture Code (Van Wagner 1987, eqs. 11-17)."""
    t = max(temp, -1.1)
    rk = 1.894 * (t + 1.1) * (100.0 - rh) * dmc_day_length(lat, month) * 1e-4
    pr = prev
    if rain > 1.5:
        rw = 0.92 * rain - 1.27
        wmi = 20.0 + 280.0 / math.exp(0.023 * prev)
        if prev <= 33.0:
            b = 100.0 / (0.5 + 0.3 * prev)
        elif prev <= 65.0:
            b = 14.0 - 1.3 * math.log(prev)
        else:
            b = 6.2 * math.log(prev) - 17.2
        wmr = wmi + 1000.0 * rw / (48.77 + b * rw)
        pr = 43.43 * (5.6348 - math.log(wmr - 20.0))
    return max(max(pr, 0.0) + max(rk, 0.0), 0.0)


def dc(prev: float, temp: float, rain: float, lat: float, month: int) -> float:
    """Drought Code (Van Wagner 1987, eqs. 18-23)."""
    t = max(temp, -2.8)
    pe = max((0.36 * (t + 2.8) + dc_day_factor(lat, month)) / 2.0, 0.0)
    dr = prev
    if rain > 2.8:
        rw = 0.83 * rain - 1.27
        smi = 800.0 * math.exp(-prev / 400.0)
        dr = max(prev - 400.0 * math.log(1.0 + 3.937 * rw / smi), 0.0)
    return max(dr + pe, 0.0)


def isi(ffmc_today: float, wind: float) -> float:
    """Initial Spread Index (Van Wagner 1987, eqs. 24-26)."""
    fm = 147.2 * (101.0 - ffmc_today) / (59.5 + ffmc_today)
    sf = 19.115 * math.exp(-0.1386 * fm) * (1.0 + fm**5.31 / 4.93e7)
    return sf * math.exp(0.05039 * wind)


def bui(dmc_today: float, dc_today: float) -> float:
    """Buildup Index (Van Wagner 1987, eqs. 27a-b)."""
    if dmc_today <= 0.0 and dc_today <= 0.0:
        return 0.0
    if dmc_today <= 0.4 * dc_today:
        u = 0.8 * dc_today * dmc_today / (dmc_today + 0.4 * dc_today)
    else:
        u = dmc_today - (1.0 - 0.8 * dc_today / (dmc_today + 0.4 * dc_today)) * (
            0.92 + (0.0114 * dmc_today) ** 1.7
        )
    return max(u, 0.0)


def fwi(isi_today: float, bui_today: float) -> float:
    """Fire Weather Index (Van Wagner 1987, eqs. 28-30)."""
    if bui_today <= 80.0:
        bb = 0.1 * isi_today * (0.626 * bui_today**0.809 + 2.0)
    else:
        bb = 0.1 * isi_today * (1000.0 / (25.0 + 108.64 * math.exp(-0.023 * bui_today)))
    if bb <= 1.0:
        return bb
    return math.exp(2.72 * (0.434 * math.log(bb)) ** 0.647)


@dataclass(frozen=True)
class FwiDay:
    """The six FWI System outputs of one day."""

    ffmc: float
    dmc: float
    dc: float
    isi: float
    bui: float
    fwi: float


@dataclass(frozen=True)
class NoonWeather:
    """Noon weather of one day (rain = 24 h total ending at noon)."""

    month: int
    temp: float
    rh: float
    wind: float
    rain: float


def fwi_series(
    days: Sequence[NoonWeather],
    lat: float,
    start: tuple[float, float, float] = (FFMC0, DMC0, DC0),
) -> list[FwiDay]:
    """Run the FWI System over consecutive days from the start-up codes."""
    f, d, c = start
    out: list[FwiDay] = []
    for w in days:
        f = ffmc(f, w.temp, w.rh, w.wind, w.rain)
        d = dmc(d, w.temp, w.rh, w.rain, lat, w.month)
        c = dc(c, w.temp, w.rain, lat, w.month)
        i = isi(f, w.wind)
        b = bui(d, c)
        out.append(FwiDay(f, d, c, i, b, fwi(i, b)))
    return out


def effis_class(value: float) -> int:
    """EFFIS danger class index 0 (low) .. 5 (very extreme) of an FWI."""
    return sum(1 for b in EFFIS_BOUNDS if value >= b)
