# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Typical parameters by voltage class and plausibility ranges.

Used (always logged and counted) when a ficha value is missing or the
certification policy rejects it, and to flag implausible per-km values.
The figures are textbook overhead-line / transformer values for 50 Hz
networks (single conductor up to 154 kV, bundles above), not CEN data.
"""

from __future__ import annotations

from dataclasses import dataclass


@dataclass(frozen=True, slots=True)
class LineClass:
    """Typical positive-sequence overhead-line data of one voltage class."""

    kv: float
    r_ohm_km: float
    x_ohm_km: float
    b_us_km: float
    ampacity_ka: float


#: Ordered from the highest class down.
LINE_CLASSES: tuple[LineClass, ...] = (
    LineClass(500.0, 0.020, 0.320, 5.20, 2.80),
    LineClass(345.0, 0.030, 0.330, 5.00, 1.80),
    LineClass(220.0, 0.060, 0.400, 4.10, 1.00),
    LineClass(154.0, 0.100, 0.420, 3.90, 0.70),
    LineClass(110.0, 0.150, 0.410, 3.00, 0.60),
    LineClass(66.0, 0.200, 0.400, 2.90, 0.40),
    LineClass(33.0, 0.350, 0.400, 2.80, 0.30),
    LineClass(0.0, 0.450, 0.380, 3.00, 0.25),
)


def line_class(kv: float | None) -> LineClass:
    """Class of a nominal voltage (nearest class at or below ``kv``)."""
    k = kv or 0.0
    for c in LINE_CLASSES:
        if k >= c.kv * 0.9:
            return c
    return LINE_CLASSES[-1]


@dataclass(frozen=True, slots=True)
class Range:
    """Closed plausibility interval."""

    lo: float
    hi: float

    def contains(self, v: float) -> bool:
        """``lo <= v <= hi``."""
        return self.lo <= v <= self.hi


#: Plausible positive-sequence per-km values of overhead lines by class
#: (lower bound of R lowered for bundles; cables are flagged, not fixed).
PLAUSIBLE_R = {500: Range(0.005, 0.06), 220: Range(0.01, 0.25), 0: Range(0.02, 1.5)}
PLAUSIBLE_X = {500: Range(0.22, 0.40), 220: Range(0.20, 0.55), 0: Range(0.10, 0.60)}
PLAUSIBLE_B = {500: Range(3.5, 6.5), 220: Range(2.0, 6.0), 0: Range(1.5, 6.0)}
#: Insulated cables (XLPE, 0.1-1 uF/km): low X, high B, kept as given.
#: A larger B (e.g. a total entered as per km) is not a cable value.
CABLE_X = Range(0.05, 0.25)
CABLE_B = Range(15.0, 400.0)


def _bucket(kv: float | None) -> int:
    k = kv or 0.0
    if k >= 300:
        return 500
    if k >= 100:
        return 220
    return 0


def plausible(kind: str, kv: float | None, value: float) -> bool:
    """Whether a per-km value (``r`` Ω/km, ``x`` Ω/km, ``b`` µS/km) fits
    the overhead-line range of its voltage class."""
    table = {"r": PLAUSIBLE_R, "x": PLAUSIBLE_X, "b": PLAUSIBLE_B}[kind]
    return table[_bucket(kv)].contains(value)


def transformer_z_pct(kv_hv: float | None) -> float:
    """Typical short-circuit impedance [%] on the rated power."""
    k = kv_hv or 0.0
    if k >= 300:
        return 12.0
    if k >= 200:
        return 11.0
    if k >= 100:
        return 10.0
    if k >= 50:
        return 8.0
    return 7.0


def transformer_x_over_r(kv_hv: float | None) -> float:
    """Typical X/R of a power transformer."""
    k = kv_hv or 0.0
    if k >= 200:
        return 40.0
    if k >= 100:
        return 25.0
    return 12.0


#: Power factor assumed when a unit sheet gives none.
DEFAULT_PF = 0.9
#: Power factor assumed for inverter-based (PV / wind / BESS) units.
DEFAULT_PF_INVERTER = 0.95

#: NTSyCS (CNE, Sept. 2020) Art. 3-7: synchronous units are designed
#: for a nominal lagging power factor of 0.92.
NTSYCS_PF_SYNCHRONOUS = 0.92
#: NTSyCS Art. 3-9: wind and PV parks deliver and absorb at the point
#: of connection the Q of a 0.95 power factor at 95 % of their nominal
#: power (I.c / II.c), i.e. +-0.95 * tan(acos 0.95) = +-0.312 Pnom.
#: BESS are not named there; the converter applies the same rule.
NTSYCS_PF_INVERTER = 0.95
NTSYCS_P_SHARE_INVERTER = 0.95
