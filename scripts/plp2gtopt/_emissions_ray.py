# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build a synthetic emissions ray (Benders-cut equivalent) for the
``--only-emissions`` LP horizon (issue #520).

In pure-emissions mode the dollar-denominated ``boundary_cuts.csv``
(cost-mode FCF) is dropped because the LP objective is in tCO2eq, not
$.  Without a terminal value the LP would drain every reservoir down
to ``emin`` under a finite horizon.

This module synthesises a SINGLE-ROW emissions ray in the same
``boundary_cuts.csv`` schema gtopt's cut machinery already loads.  gtopt
reads a row ``rhs, c_r`` as the cut ``α ≥ rhs + Σ_r c_r · v_r`` on the
horizon-end volumes ``v_r`` [hm³].

``mode = "volume"`` (default).  One hm³ kept in reservoir ``r`` and
released later through its cascade displaces

    value_r  =  EPF[r]            [MW / (m³/s)]
              · gas_em             [tCO2eq / MWh, default 0.5]
              · loss_mult          [dimensionless, default 0.95]
              · 10⁶ / 3600         [(m³/s)·h per hm³]
              [tCO2eq / hm³]

of replacement generation — the same figure the overlay writes as
``Reservoir.water_value`` / ``efin_cost``.  The ray is

    α  ≥  Σ_r value_r · (V_r − v_r)

with ``V_r`` the reservoir's reference volume (``emax``, else
``capacity``): coefficients ``c_r = −value_r`` and
``rhs = Σ_r value_r · V_r``, so α is the emissions of refilling the
reservoirs and every stored hm³ lowers it by ``value_r``.  A reservoir
without a numeric reference volume is left out of the ray (warning).

``mode = "legacy"`` reproduces the first implementation: coefficients
``+EPF · gas_em · loss_mult · 8760 · NPV(r, N)`` (a perpetual flow
value, not a per-volume one) and ``rhs = 0``.  Its sign makes stored
water *raise* the future cost; kept only so old cases can be rebuilt.

Caller responsibility (plp2gtopt's writer pipeline):

  1. Build the EPF map via ``gtopt_shared.hydro_epf.epf_per_reservoir``
     and the reference volumes via :func:`reference_volumes`.
  2. Write the CSV with :func:`write_emissions_ray_csv`.
  3. Stamp the FutureCost ``cuts_file`` with
     :func:`stamp_boundary_cuts_file_ref` so gtopt picks it up for
     every method.
"""

from __future__ import annotations

import logging
import math
from pathlib import Path
from typing import Any

from gtopt_shared.csv_io import write_csv
from gtopt_shared.future_cost import set_future_cost_fields

logger = logging.getLogger(__name__)


# ---------------------------------------------------------------------------
# Defaults — kept in sync with gtopt_shared.hydro_epf module
# ---------------------------------------------------------------------------

_DEFAULT_GAS_EM_TCO2_PER_MWH: float = 0.5
"""Long-term marginal-replacement emission rate (gas) for Chile."""

_DEFAULT_LOSS_MULT: float = 0.95
"""Efficiency / loss multiplier applied to the gas-equivalent rate."""

_HOURS_PER_YEAR: float = 8760.0
"""Hours in a year."""

_DEFAULT_DISCOUNT_RATE: float = 0.05
"""Annual discount rate (CNE reference for hydro least-cost dispatch)."""


def npv_factor(
    discount_rate: float = _DEFAULT_DISCOUNT_RATE,
    horizon_years: float | None = None,
) -> float:
    """Return the multi-year NPV multiplier for a unit annual cash flow.

    For a finite horizon ``N`` years (an annuity):
        NPV = Σ_{t=1..N} 1/(1+r)^t  =  (1 − (1+r)^-N) / r

    For an infinite horizon (perpetuity, ``horizon_years=None``):
        NPV → 1 / r   for r > 0

    Returns ``1.0`` when ``discount_rate <= 0`` and horizon is finite
    (the LP gets a "single-period" terminal value with no discounting).
    """
    if discount_rate <= 0.0:
        return float(horizon_years) if horizon_years else 1.0
    if horizon_years is None or horizon_years <= 0:
        return 1.0 / discount_rate
    return (1.0 - math.pow(1.0 + discount_rate, -horizon_years)) / discount_rate


HM3_IN_CUMEC_HOURS: float = 1.0e6 / 3600.0
"""(m³/s)·h of flow in one hm³ (≈ 277.78)."""

RAY_MODES: tuple[str, ...] = ("volume", "legacy")


def _as_volume(value: Any) -> float | None:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return float(value)


def reference_volumes(system: dict[str, Any]) -> dict[str, float]:
    """``{reservoir_name: V_ref}`` from numeric ``emax`` (else ``capacity``)."""
    out: dict[str, float] = {}
    for r in system.get("reservoir_array", []) or []:
        name = r.get("name")
        vref = _as_volume(r.get("emax"))
        if vref is None:
            vref = _as_volume(r.get("capacity"))
        if name is not None and vref is not None:
            out[str(name)] = vref
    return out


def build_emissions_ray(
    epf_by_reservoir: dict[str, float],
    *,
    reference_volume: dict[str, float] | None = None,
    mode: str = "volume",
    gas_em: float = _DEFAULT_GAS_EM_TCO2_PER_MWH,
    loss_mult: float = _DEFAULT_LOSS_MULT,
    discount_rate: float = _DEFAULT_DISCOUNT_RATE,
    horizon_years: float | None = None,
) -> tuple[float, dict[str, float]]:
    """Return ``(rhs, coefficients)`` of the synthetic emissions ray.

    Parameters
    ----------
    epf_by_reservoir
        ``{name: EPF}`` map in MW per (m³/s), produced by
        ``gtopt_shared.hydro_epf.epf_per_reservoir``.
    reference_volume
        ``{name: V_ref}`` [hm³] (``volume`` mode; see
        :func:`reference_volumes`).  Reservoirs without one are omitted.
    mode
        ``"volume"`` (default) or ``"legacy"`` — see the module docstring.
    gas_em
        Replacement emission rate in tCO2eq per MWh (default 0.5).
    loss_mult
        Round-trip / loss multiplier (default 0.95).
    discount_rate, horizon_years
        NPV factor of the ``legacy`` mode only.

    Returns
    -------
    (rhs, coefficients)
        CSV ``rhs`` and the per-reservoir coefficients ``c_r`` of the cut
        ``α ≥ rhs + Σ c_r v_r``.  Reservoirs with EPF=0 (no downstream
        turbines) are omitted.
    """
    if mode not in RAY_MODES:
        raise ValueError(f"emissions ray mode {mode!r} is not one of {RAY_MODES}")
    if mode == "legacy":
        npv = npv_factor(discount_rate=discount_rate, horizon_years=horizon_years)
        annual_em = gas_em * loss_mult * _HOURS_PER_YEAR  # tCO2eq / (m³/s) / yr
        return 0.0, {
            name: float(epf) * annual_em * npv
            for name, epf in epf_by_reservoir.items()
            if float(epf or 0.0) > 0.0
        }

    vref = reference_volume or {}
    rhs = 0.0
    coeffs: dict[str, float] = {}
    for name, epf in epf_by_reservoir.items():
        epf_f = float(epf or 0.0)
        if epf_f <= 0.0:
            continue
        if name not in vref:
            logger.warning(
                "emissions ray: reservoir %s has no numeric emax/capacity; "
                "left out of the terminal value",
                name,
            )
            continue
        value = epf_f * gas_em * loss_mult * HM3_IN_CUMEC_HOURS  # tCO2eq/hm³
        coeffs[name] = -value
        rhs += value * vref[name]
    return rhs, coeffs


def write_emissions_ray_csv(
    path: Path | str,
    epf_by_reservoir: dict[str, float],
    *,
    reference_volume: dict[str, float] | None = None,
    mode: str = "volume",
    reservoir_order: list[str] | None = None,
    gas_em: float = _DEFAULT_GAS_EM_TCO2_PER_MWH,
    loss_mult: float = _DEFAULT_LOSS_MULT,
    discount_rate: float = _DEFAULT_DISCOUNT_RATE,
    horizon_years: float | None = None,
) -> Path:
    """Compute + write a single-row emissions-ray CSV.

    Schema matches gtopt's ``boundary_cuts.csv``:

        iteration,scene,rhs,Reservoir1,Reservoir2,...
        1,0,<rhs>,<c_1>,<c_2>,...

    Reservoirs absent from the ray get zero coefficients — gtopt treats
    those terminal volumes as unpriced.  See :func:`build_emissions_ray`
    for the parameters.
    """
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    rhs, coeffs = build_emissions_ray(
        epf_by_reservoir,
        reference_volume=reference_volume,
        mode=mode,
        gas_em=gas_em,
        loss_mult=loss_mult,
        discount_rate=discount_rate,
        horizon_years=horizon_years,
    )
    if reservoir_order is None:
        reservoir_order = sorted(epf_by_reservoir)
    write_csv(
        [[1, 0, rhs, *(coeffs.get(r, 0.0) for r in reservoir_order)]],
        path,
        headers=["iteration", "scene", "rhs", *reservoir_order],
    )
    logger.info(
        "synthetic emissions ray written: %s (%d reservoirs, mode %s)",
        path,
        sum(1 for r in reservoir_order if coeffs.get(r, 0.0) != 0.0),
        mode,
    )
    return path


def stamp_boundary_cuts_file_ref(
    planning: dict[str, Any],
    csv_relative_path: str = "boundary_cuts.csv",
) -> None:
    """Set the FutureCost element's ``cuts_file`` so gtopt picks up the
    synthetic ray at solve time (``system.future_cost_array[0]``, created
    when absent).

    Idempotent.  Does not overwrite a user-set ``cuts_file``.
    """
    set_future_cost_fields(planning, {"cuts_file": csv_relative_path}, overwrite=False)


__all__ = [
    "HM3_IN_CUMEC_HOURS",
    "RAY_MODES",
    "build_emissions_ray",
    "reference_volumes",
    "write_emissions_ray_csv",
    "stamp_boundary_cuts_file_ref",
    "npv_factor",
]
