# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The OSeMOSYS capital + salvage convention equals the gtopt annuity."""

from __future__ import annotations

import pytest

from osemosys2gtopt._costs import (
    annuity_due_factor,
    capital_multiplier,
    discount_factor_mid,
    gtopt_annual_capcost,
    gtopt_capital_pv,
    osemosys_capital_pv,
    osemosys_salvage,
)


@pytest.mark.parametrize("rate", [0.0, 0.03, 0.05, 0.1])
@pytest.mark.parametrize("life", [1, 2, 10, 15, 30, 40, 100])
def test_annuity_equals_lump_sum_minus_salvage(rate: float, life: int) -> None:
    n_years = 21  # UTOPIA 1990-2010
    for k in range(n_years):
        ose = osemosys_capital_pv(1000.0, rate, life, k, n_years)
        gto = gtopt_capital_pv(1000.0, rate, life, k, n_years)
        assert gto == pytest.approx(ose, rel=1e-12, abs=1e-9)


def test_straight_line_salvage_at_zero_rate() -> None:
    # r = 0: SV2 (straight line), A = C / L.
    assert annuity_due_factor(0.0, 4) == 0.25
    assert osemosys_salvage(100.0, 0.0, 4, k=19, n_years=21) == pytest.approx(50.0)
    assert osemosys_salvage(
        100.0, 0.05, 4, k=19, n_years=21, depreciation_method=2
    ) == (pytest.approx(50.0))
    assert osemosys_salvage(100.0, 0.05, 2, k=3, n_years=21) == 0.0


def test_formulas() -> None:
    assert discount_factor_mid(0.05, 0) == pytest.approx(1.05**-0.5)
    assert discount_factor_mid(0.05, 20) == pytest.approx(1.05**-20.5)
    # one-year life: the whole cost in the build year, start of year
    assert gtopt_annual_capcost(100.0, 0.05, 1) == pytest.approx(100.0 * 1.05**0.5)
    assert capital_multiplier(0.05, 0.05, 30) == 1.0
    # CRF(idv) * PvAnnuity(r) with idv != r
    mult = capital_multiplier(0.05, 0.1, 10)
    crf = (1 - 1.1**-1) / (1 - 1.1**-10)
    pva = (1 - 1.05**-10) * 1.05 / 0.05
    assert mult == pytest.approx(crf * pva)
    assert capital_multiplier(0.0, 0.1, 10) == pytest.approx(
        (1 - 1.1**-1) / (1 - 1.1**-10) * 10
    )
    assert capital_multiplier(0.05, 0.0, 10) == pytest.approx(
        0.1 * (1 - 1.05**-10) * 1.05 / 0.05
    )
