# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""OSeMOSYS capital-cost conventions and their exact gtopt equivalent.

OSeMOSYS (``src/osemosys.txt``) charges a build of ``NewCapacity`` in
year ``y`` (index ``k = y - y0``, horizon of ``n`` years):

* the whole ``CapitalCost * CRF * PvAnnuity`` (= ``C``) at the START of
  year ``y`` (``DiscountFactor = (1+r)^k``), and
* credits a salvage value at the end of the horizon (discounted with
  ``(1+r)^n``) for the life left after the last year:
  ``SV = C * (1 - ((1+r)^(n-k) - 1) / ((1+r)^L - 1))`` (sinking fund,
  ``DepreciationMethod = 1``, ``r > 0``; SV1 of the model), or
  ``SV = C * (1 - (n-k)/L)`` (straight line: ``DepreciationMethod = 2``
  or ``r = 0``; SV2).

Operating and fixed costs are discounted to the middle of each year
(``DiscountFactorMid = (1+r)^(k+0.5)``).

gtopt charges an expansion with an annuity paid in every stage the
build is in service.  With the stage ``discount_factor`` set to the
mid-year factor ``(1+r)^-(k+0.5)``, an annuity-due

    A = C * r (1+r)^(L-1) / ((1+r)^L - 1) * (1+r)^0.5

paid in each in-horizon service year ``k .. min(n, k+L) - 1`` has
exactly the present value of the OSeMOSYS lump sum minus the
discounted salvage (sinking fund).  The ``(1+r)^0.5`` moves the
mid-year stage discount back to the start of the year.  With ``r = 0``
the straight-line salvage gives ``A = C / L``.  The build must retire
after ``L`` years (``CarrierProcess.lifetime``) so the annuity stops.
"""

from __future__ import annotations


def discount_factor_mid(rate: float, k: int) -> float:
    """gtopt stage ``discount_factor`` of model year index ``k``."""
    return float((1.0 + rate) ** -(k + 0.5))


def annuity_due_factor(rate: float, life: float) -> float:
    """``A / C`` of an annuity-due over ``life`` years at ``rate``."""
    if rate == 0.0:
        return 1.0 / life
    g = 1.0 + rate
    return float(rate * g ** (life - 1) / (g**life - 1.0))


def gtopt_annual_capcost(capital: float, rate: float, life: float) -> float:
    """``annual_capcost`` [$/unit-year] that reproduces OSeMOSYS capital.

    Paid in mid-year discounted stages, hence the ``(1+r)^0.5``.
    """
    return float(capital * annuity_due_factor(rate, life) * (1.0 + rate) ** 0.5)


def osemosys_salvage(
    capital: float,
    rate: float,
    life: float,
    k: int,
    n_years: int,
    depreciation_method: int = 1,
) -> float:
    """OSeMOSYS ``SalvageValue`` (undiscounted) of one unit built in year k."""
    if k + life <= n_years:
        return 0.0
    left = n_years - k  # years in service inside the horizon
    if depreciation_method == 1 and rate > 0.0:
        g = 1.0 + rate
        return float(capital * (1.0 - (g**left - 1.0) / (g**life - 1.0)))
    return float(capital * (1.0 - left / life))


def osemosys_capital_pv(
    capital: float,
    rate: float,
    life: float,
    k: int,
    n_years: int,
    depreciation_method: int = 1,
) -> float:
    """Present value (base year) of the OSeMOSYS capital of one unit."""
    g = 1.0 + rate
    salvage = osemosys_salvage(capital, rate, life, k, n_years, depreciation_method)
    return float(capital / g**k - salvage / g**n_years)


def gtopt_capital_pv(
    capital: float, rate: float, life: float, k: int, n_years: int
) -> float:
    """Present value of the gtopt annuity of one unit built in year ``k``."""
    annual = gtopt_annual_capcost(capital, rate, life)
    last = min(n_years, k + int(round(life)))
    return float(sum(annual * discount_factor_mid(rate, j) for j in range(k, last)))


def capital_multiplier(rate: float, rate_idv: float, life: float) -> float:
    """``CapitalRecoveryFactor(rate_idv) * PvAnnuity(rate)`` (1 when equal).

    OSeMOSYS multiplies CapitalCost by both; they cancel unless a
    technology has its own ``DiscountRateIdv``.
    """
    if rate_idv == rate:
        return 1.0
    gi = 1.0 + rate_idv
    g = 1.0 + rate
    crf = (1.0 - gi**-1) / (1.0 - gi**-life) if rate_idv else 1.0 / life
    pva = (1.0 - g**-life) * g / rate if rate else life
    return float(crf * pva)
