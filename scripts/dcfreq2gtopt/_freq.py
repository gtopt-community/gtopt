# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Physics of the 25-MW AI data-center microgrid (DataPort ``10.21227/sfpe-q376``).

Clean-room formulas for the ERA5 wind/solar capacity factors, the two-path
liquid-cooling COP(T_a), the LM2500 part-load heat-rate curve and the
swing-equation fast-frequency-response (FFR) reserve screen, plus affine
``(inertia, contingency)`` reserve planes for gtopt's ``ReserveZone``.
"""

from __future__ import annotations

import math
from dataclasses import dataclass

F0_HZ = 60.0
S_BASE_MVA = 100.0
N_GEN = 4
UNIT_MW = 25.0
P_MIN_MW = 5.0
GAS_PRICE_USD_MMBTU = 4.50
HR_FULL_MMBTU_MWH = 9.20
NOLOAD_FRAC = 0.22
VOM_USD_MWH = 3.50
QUAD_WEAR_USD_MW2_H = 0.12
STARTUP_COST_USD = 1200.0


@dataclass(frozen=True)
class ElectromechProfile:
    """Electromechanical parameters of the LM2500 + GFM BESS plant."""

    inertia_s: float
    gov_slew_mw_s: float
    damping_pu_hz: float
    ffr_delay_s: float
    bess_lag_s: float = 0.25


PROFILES: dict[str, ElectromechProfile] = {
    "conservative": ElectromechProfile(
        inertia_s=3.5, gov_slew_mw_s=0.5, damping_pu_hz=0.30, ffr_delay_s=0.05
    ),
    "nominal": ElectromechProfile(
        inertia_s=5.0, gov_slew_mw_s=2.0, damping_pu_hz=1.25, ffr_delay_s=0.0
    ),
}


def wind_capacity_factor(wind_kmh: float) -> float:
    """ERA5 100-m wind speed [km/h] → available wind capacity factor."""
    v = wind_kmh / 3.6
    if v < 3.0 or v > 25.0:
        raw = 0.0
    elif v < 12.0:
        raw = ((v - 3.0) / 9.0) ** 3
    else:
        raw = 1.0
    return min(0.95, max(0.05, raw))


def solar_capacity_factor(ghi_w_m2: float) -> float:
    """ERA5 global horizontal irradiance [W/m²] → solar PV capacity factor."""
    return min(1.0, max(0.0, ghi_w_m2 / 1000.0 * 0.85))


def chiller_cop_two_path(ambient_c: float) -> float:
    """Active chiller / dry-cooler economizer COP at ambient *ambient_c* [°C]."""
    if ambient_c >= 15.0:
        return min(7.2, max(3.8, 6.2 - 0.095 * (ambient_c - 20.0)))
    cop_15 = 6.2 - 0.095 * (15.0 - 20.0)
    frac = min(1.0, max(0.0, (15.0 - ambient_c) / 15.0))
    return cop_15 + frac * (14.0 - cop_15)


def cooling_demand_mw(
    it_mw: float, ambient_c: float, *, pump_min_mw: float = 3.0, cap_mw: float = 26.0
) -> float:
    """Steady-state two-path liquid-cooling electrical demand [MW] at 24 °C coolant."""
    cop = chiller_cop_two_path(ambient_c)
    q_env = (ambient_c - 24.0) / 20.0
    q_heat = max(0.0, it_mw + q_env)
    return min(cap_mw, max(pump_min_mw, pump_min_mw + q_heat / cop))


def lm2500_heat_rate_curve(
    pmax_mw: float = UNIT_MW, n_segments: int = 4
) -> tuple[list[float], list[float], float, float, float]:
    """Convex PWL heat-rate curve of one LM2500 unit.

    The source part-load cost model is
    ``F(p) = f_nl*HR*pmax + (1 - f_nl)*HR*p + (quad/(2*gas_price))*p²``
    [MMBtu/h] plus VOM ``3.50 $/MWh``.  Segment ``k`` gets the exact secant
    slope of ``F`` over ``[(k-1)*pmax/K, k*pmax/K]`` [MMBtu/MWh].

    Returns ``(pmax_segments, heat_rate_segments, noload_cost, noload_fuel,
    vom_usd_mwh)``.
    """
    if n_segments <= 0 or pmax_mw <= 0.0:
        raise ValueError("pmax_mw and n_segments must be positive")
    step = pmax_mw / n_segments
    breakpoints = [step * k for k in range(1, n_segments + 1)]
    inc_hr = (1.0 - NOLOAD_FRAC) * HR_FULL_MMBTU_MWH
    quad_hr_slope = QUAD_WEAR_USD_MW2_H / (2.0 * GAS_PRICE_USD_MMBTU)
    lower = [0.0, *breakpoints[:-1]]
    segments = [
        inc_hr + quad_hr_slope * (lo + hi)
        for lo, hi in zip(lower, breakpoints, strict=True)
    ]
    noload_fuel = NOLOAD_FRAC * HR_FULL_MMBTU_MWH * pmax_mw
    noload_cost = noload_fuel * GAS_PRICE_USD_MMBTU
    return breakpoints, segments, noload_cost, noload_fuel, VOM_USD_MWH


def _swing_from_inertia_mws(
    p_trip_mw: float,
    i_post_mws: float,
    s_g_mw_s: float,
    profile: ElectromechProfile,
    df_lim_hz: float,
) -> float:
    m_sys = 2.0 * max(1e-3, i_post_mws) / F0_HZ
    d_eq = profile.damping_pu_hz * S_BASE_MVA / F0_HZ
    s_g = max(1e-4, s_g_mw_s)
    t_eff = max(0.0, profile.ffr_delay_s) + profile.bess_lag_s
    df_eff = max(0.05, df_lim_hz)
    p_net = max(0.0, p_trip_mw - d_eq * df_eff)
    e_avail = m_sys * df_eff - p_net * t_eff
    if e_avail < 0.0:
        return p_net

    b_lin = (d_eq * df_eff) / 3.0 - s_g * t_eff
    disc = max(0.0, b_lin * b_lin + 2.0 * s_g * e_avail)
    dp_max = max(0.0, -b_lin + math.sqrt(disc))
    return max(0.0, p_net - dp_max)


def swing_ffr_mw(
    p_trip_mw: float,
    n_surv: int,
    profile: ElectromechProfile,
    *,
    df_lim_hz: float = 1.0,
) -> float:
    """Minimum BESS FFR [MW] arresting the post-trip nadir above ``f0 - df_lim_hz``.

    Integrates ``M*ddf/dt + D_eq*df = -P_trip + P_m(t) + P_b(t)`` with
    ``M = 2*I_post/f0``, surviving governor slew ``S_g = n_surv*slew`` and
    first-order BESS response after the transport delay ``t_eff = t_d + tau_b``.
    Returns ``p_net`` when even full FFR cannot arrest above the threshold
    (inertially infeasible / delay-dominated beyond the hardware cap).
    """
    if p_trip_mw <= 0.0:
        return 0.0
    ns = max(1, n_surv)
    i_post = profile.inertia_s * (ns * UNIT_MW)
    return _swing_from_inertia_mws(
        p_trip_mw, i_post, ns * profile.gov_slew_mw_s, profile, df_lim_hz
    )


def ffr_requirement_planes(
    profile: ElectromechProfile,
    *,
    f_min_hz: float = 59.35,
    relay_margin_mw: float = 1.5,
    trip_grid_mw: tuple[float, ...] = (5.0, 15.0, 25.0),
    n_units: int = N_GEN,
) -> list[dict[str, float]]:
    """Affine ``ReserveZone.urreq_planes`` lower-bounding the swing FFR screen.

    Each plane has the form
    ``R_up >= alpha + inertia_coef * I_pre + contingency_coef * C``
    where ``I_pre = sum(H_j * S_j * u_j)`` [MW·s] and ``C`` [MW] is the
    largest online unit output.  Because post-trip inertia is
    ``I_post = I_pre - H_unit * S_unit`` for every online unit, tangents of
    the convex ``R_b(C, I_post)`` surface in ``I_post`` remain valid global
    lower bounds when expressed in ``I_pre``.  ``relay_margin_mw`` covers the
    gap between the algebraic swing screen and the filtered-relay Radau
    threshold (~1.3 MW at the conservative 3.5 s / 50 ms point).
    """
    if not 0.0 < f_min_hz < F0_HZ:
        raise ValueError(f"f_min_hz must lie in (0, {F0_HZ}), got {f_min_hz}")
    if len(trip_grid_mw) < 2:
        raise ValueError("trip_grid_mw needs at least two points")
    df_lim = F0_HZ - f_min_hz
    i_unit = profile.inertia_s * UNIT_MW
    eps_c = 0.05
    eps_i = 0.05
    planes: list[dict[str, float]] = []
    for n_on in range(2, n_units + 1):
        n_surv = n_on - 1
        s_g = n_surv * profile.gov_slew_mw_s
        i_post0 = n_surv * i_unit
        for c0 in trip_grid_mw:
            c_lo = max(0.1, c0 - eps_c)
            c_hi = c0 + eps_c
            r0 = _swing_from_inertia_mws(c0, i_post0, s_g, profile, df_lim)
            d_rc = (
                _swing_from_inertia_mws(c_hi, i_post0, s_g, profile, df_lim)
                - _swing_from_inertia_mws(c_lo, i_post0, s_g, profile, df_lim)
            ) / (c_hi - c_lo)
            d_ri = (
                _swing_from_inertia_mws(c0, i_post0 + eps_i, s_g, profile, df_lim)
                - _swing_from_inertia_mws(c0, i_post0 - eps_i, s_g, profile, df_lim)
            ) / (2.0 * eps_i)
            alpha = r0 + relay_margin_mw - d_rc * c0 - d_ri * i_post0
            planes.append(
                {
                    "alpha": round(alpha, 6),
                    "inertia_coef": round(d_ri, 8),
                    "contingency_coef": round(d_rc, 6),
                }
            )
    return planes
