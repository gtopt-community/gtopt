# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""After-tax and levered layers of the cash-flow engine (hand-checked)."""

from __future__ import annotations

import pytest

from gtopt_private_eval.finance import (
    CashFlowResult,
    DebtConfig,
    TaxConfig,
    after_tax,
    build_cash_flows,
    crf,
    income_tax,
    irr,
    levered,
    npv,
    tax_depreciation,
)


def _cash(
    capex: float, ebitda: float | list[float], life: int, wacc: float = 0.10
) -> CashFlowResult:
    return build_cash_flows(
        capex=capex,
        life=life,
        wacc=wacc,
        revenues={"energy": ebitda},
        costs={},
        energy_mwh=1.0,
    )


# ── tax ─────────────────────────────────────────────────────────────


def test_after_tax_straight_line_hand_checked() -> None:
    # capex 100, EBITDA 40 for 4 y; 25 % tax, tax life 4 -> dep 25,
    # taxable 15, tax 3.75, after-tax flow 36.25; discount 10 % x 0.75
    cash = _cash(100.0, 40.0, 4)
    res = after_tax(cash, TaxConfig(rate=0.25, life=4))
    assert res.depreciation == [25.0] * 4
    assert res.taxable_income == [15.0] * 4
    assert res.tax == pytest.approx([3.75] * 4)
    assert res.flows == pytest.approx([-100.0] + [36.25] * 4)
    assert res.wacc == pytest.approx(0.075)
    annuity = (1 - 1.075**-4) / 0.075  # 3.349326
    assert res.npv == pytest.approx(-100 + 36.25 * annuity)
    assert res.npv == pytest.approx(21.413, abs=1e-3)
    assert res.irr is not None and npv(res.irr, res.flows) == pytest.approx(0, abs=1e-6)
    assert res.payback == pytest.approx(2 + 27.5 / 36.25)
    d = res.to_dict()
    assert d["years"][0]["tax"] == pytest.approx(3.75)
    assert d["years"][3]["cash_flow"] == pytest.approx(36.25)
    # the pre-tax view is untouched
    assert cash.flows == [-100.0] + [40.0] * 4
    assert cash.tax is None and "after_tax" not in cash.to_dict()


def test_accelerated_and_writeoff() -> None:
    cash = _cash(100.0, 40.0, 4)
    acc = TaxConfig(rate=0.25, life=10, method="accelerated")
    assert acc.depreciation_years == 3  # 10 // 3 (LIR art. 31 N°5)
    dep = tax_depreciation(cash, acc)
    assert dep == pytest.approx([100 / 3] * 3 + [0.0])
    res = after_tax(cash, acc)
    assert res.tax == pytest.approx([0.25 * (40 - 100 / 3)] * 3 + [10.0])
    # straight line over 10 y > life 4: 10/yr, the basis left (60) in year 4
    sl = tax_depreciation(cash, TaxConfig(rate=0.25, life=10))
    assert sl == pytest.approx([10.0, 10.0, 10.0, 70.0])
    # a normal life below 3 y has no accelerated regime
    assert TaxConfig(life=2, method="accelerated").depreciation_years == 2
    # the given after-tax WACC wins
    assert after_tax(cash, TaxConfig(wacc=0.05)).wacc == 0.05
    # accelerated depreciation is worth more than straight line
    assert res.npv > after_tax(cash, TaxConfig(rate=0.25, life=10)).npv


def test_loss_rules_hand_checked() -> None:
    taxable = [-90.0, 50.0, 50.0]
    cf = TaxConfig(rate=0.5, life=1)
    assert income_tax(taxable, cf) == ([0.0, 0.0, 5.0], [90.0, 40.0, 0.0])
    lost = TaxConfig(rate=0.5, life=1, losses="lost")
    assert income_tax(taxable, lost) == ([0.0, 25.0, 25.0], [0.0, 0.0, 0.0])
    grp = TaxConfig(rate=0.5, life=1, losses="group_relief")
    assert income_tax(taxable, grp)[0] == [-45.0, 25.0, 25.0]
    capped = TaxConfig(rate=0.5, life=1, loss_offset_limit=0.5)
    assert income_tax(taxable, capped) == ([0.0, 12.5, 12.5], [90.0, 65.0, 40.0])
    # through after_tax: capex 100 in year 1 (tax life 1), EBITDA 10/50/50
    res = after_tax(_cash(100.0, [10.0, 50.0, 50.0], 3), cf)
    assert res.taxable_income == [-90.0, 50.0, 50.0]
    assert res.tax == [0.0, 0.0, 5.0] and res.loss_carried == [90.0, 40.0, 0.0]


def test_tax_config_validation() -> None:
    with pytest.raises(ValueError, match="depreciation"):
        TaxConfig(method="double_declining")
    with pytest.raises(ValueError, match="losses"):
        TaxConfig(losses="forever")
    with pytest.raises(ValueError, match="life"):
        TaxConfig(life=0)
    with pytest.raises(ValueError, match="rate"):
        TaxConfig(rate=1.0)


def test_tax_with_lifecycle_items() -> None:
    # augmentation 30 paid in year 2 of 4 (tax life 2): depreciated in
    # years 3-4; decommissioning 8 in year 4 is deducted when paid
    cash = build_cash_flows(
        capex=100.0,
        life=4,
        wacc=0.1,
        revenues={"energy": 60.0},
        costs={},
        energy_mwh=1.0,
        investments={"augmentation": {2: 30.0}, "decommissioning": {4: 8.0}},
    )
    assert cash.years[1].investment == {"augmentation": 30.0}
    assert cash.flows == [-100.0, 60.0, 30.0, 60.0, 52.0]
    # book depreciation: 25/yr + augmentation 30 over the 2 years left
    assert [r.depreciation for r in cash.years] == [25.0, 25.0, 40.0, 40.0]
    tax = TaxConfig(rate=0.5, life=2)
    assert tax_depreciation(cash, tax) == [50.0, 50.0, 15.0, 15.0]
    res = after_tax(cash, tax)
    assert res.taxable_income == [10.0, 10.0, 45.0, 37.0]
    assert res.flows == pytest.approx([-100.0, 55.0, 25.0, 37.5, 33.5])
    d = cash.to_dict()["years"][3]
    assert d["investment"] == {"decommissioning": 8.0} and d["cash_flow"] == 52.0
    # an item paid in the last year is written off at once
    last = build_cash_flows(
        capex=0.0,
        life=2,
        wacc=0.1,
        revenues={},
        costs={},
        energy_mwh=1.0,
        investments={"overhaul": {2: 10.0}},
    )
    assert [r.depreciation for r in last.years] == [0.0, 10.0]
    assert tax_depreciation(last, TaxConfig(life=5)) == [0.0, 10.0]
    with pytest.raises(ValueError, match="outside"):
        build_cash_flows(
            capex=1.0,
            life=2,
            wacc=0.1,
            revenues={},
            costs={},
            energy_mwh=1.0,
            investments={"overhaul": {3: 1.0}},
        )


def test_lcoe_includes_lifecycle_investment() -> None:
    cash = build_cash_flows(
        capex=100.0,
        life=2,
        wacc=0.0,
        revenues={},
        costs={"fixed_om": 10.0},
        energy_mwh=[10.0, 5.0],
        investments={"overhaul": {1: 20.0}},
    )
    assert [r.energy_mwh for r in cash.years] == [10.0, 5.0]
    assert cash.lcoe() == pytest.approx((100 + 20 + 20) / 15)


# ── debt ────────────────────────────────────────────────────────────


def test_annuity_debt_hand_checked() -> None:
    # capex 100, 60 % debt at 10 % over 2 y, EBITDA 50 for 3 y, no tax
    cash = _cash(100.0, 50.0, 3)
    res = levered(cash, DebtConfig(share=0.6, tenor=2, rate=0.1))
    ds = 60 * crf(0.1, 2)  # 34.5714
    assert res.amount == pytest.approx(60.0)
    assert res.service == pytest.approx([ds, ds, 0.0])
    assert res.interest == pytest.approx([6.0, 0.1 * (60 - (ds - 6)), 0.0])
    assert res.balance[-1] == 0.0 and res.balance[1] == 0.0
    assert res.dscr[0] == pytest.approx(50 / ds) and res.dscr[2] is None
    assert res.min_dscr == pytest.approx(1.44628, abs=1e-5)
    assert res.avg_dscr == pytest.approx(50 / ds)
    assert res.equity_flows == pytest.approx([-40.0, 50 - ds, 50 - ds, 50.0])
    eq = res.equity_irr
    assert eq is not None and npv(eq, res.equity_flows) == pytest.approx(0, abs=1e-6)
    assert eq > (cash.irr or 0.0)  # leverage at 10 % < project IRR
    assert res.equity_npv is None
    assert res.tax is None and res.tax_shield == [0.0, 0.0, 0.0]
    d = res.to_dict()
    assert d["equity"] == pytest.approx(40.0)
    assert d["years"][0]["debt_service"] == pytest.approx(ds)
    assert d["years"][0]["tax"] is None


def test_linear_debt_and_equity_npv() -> None:
    cash = _cash(100.0, 50.0, 3)
    res = levered(
        cash,
        DebtConfig(
            share=0.6, tenor=2, rate=0.1, repayment="linear", cost_of_equity=0.12
        ),
    )
    assert res.principal == pytest.approx([30.0, 30.0, 0.0])
    assert res.service == pytest.approx([36.0, 33.0, 0.0])
    assert res.dscr[:2] == pytest.approx([50 / 36, 50 / 33])
    assert res.equity_npv == pytest.approx(npv(0.12, [-40.0, 14.0, 17.0, 50.0]))
    # tenor beyond the life is capped
    assert levered(cash, DebtConfig(tenor=30)).tenor == 3


def test_sculpted_debt_hand_checked() -> None:
    # CFADS 40 / 60, D = 60 at 10 %: PV = 85.9504, DSCR = PV / D = 1.43251
    cash = _cash(100.0, [40.0, 60.0], 2)
    res = levered(cash, DebtConfig(share=0.6, tenor=2, rate=0.1, repayment="sculpted"))
    pv = 40 / 1.1 + 60 / 1.21
    assert res.dscr == pytest.approx([pv / 60, pv / 60])
    assert res.service == pytest.approx([40 * 60 / pv, 60 * 60 / pv])
    assert res.balance == pytest.approx([60 - (40 * 60 / pv - 6), 0.0], abs=1e-9)
    # sized to a 1.6x DSCR: D = PV / 1.6 = 53.719 < 60
    sized = levered(
        cash,
        DebtConfig(share=0.6, tenor=2, rate=0.1, repayment="sculpted", target_dscr=1.6),
    )
    assert sized.amount == pytest.approx(pv / 1.6)
    assert sized.min_dscr == pytest.approx(1.6)
    with pytest.raises(ValueError, match="no positive CFADS"):
        levered(_cash(100.0, -1.0, 2), DebtConfig(repayment="sculpted"))


def test_debt_with_tax_shield_hand_checked() -> None:
    # capex 100, EBITDA 80 for 2 y; 25 % tax, tax life 2 (dep 50); annuity
    # debt 60 at 10 %: interest 6 / 3.14286 -> shield 1.5 / 0.78571
    cash = _cash(100.0, 80.0, 2)
    tax = TaxConfig(rate=0.25, life=2)
    res = levered(cash, DebtConfig(share=0.6, tenor=2, rate=0.1), tax)
    ds = 60 * crf(0.1, 2)
    i2 = 0.1 * (60 - (ds - 6))
    assert res.tax == pytest.approx([0.25 * 24, 0.25 * (30 - i2)])
    assert res.tax_shield == pytest.approx([1.5, 0.25 * i2])
    assert res.cfads == pytest.approx([74.0, 80 - 0.25 * (30 - i2)])
    assert res.dscr[0] == pytest.approx(74 / ds)
    unlevered = after_tax(cash, tax)
    assert unlevered.tax == pytest.approx([7.5, 7.5])
    # sculpted with tax: the fixed point gives a constant DSCR, repaid
    sc = levered(
        _cash(100.0, [60.0, 80.0, 90.0], 3),
        DebtConfig(share=0.7, tenor=3, rate=0.08, repayment="sculpted"),
        TaxConfig(rate=0.27, life=3),
    )
    dscr = [d for d in sc.dscr if d is not None]
    assert max(dscr) - min(dscr) == pytest.approx(0.0, abs=1e-6)
    assert sc.balance[-1] == pytest.approx(0.0, abs=1e-6)
    assert sum(sc.tax_shield) == pytest.approx(0.27 * sum(sc.interest))


def test_full_debt_and_validation() -> None:
    res = levered(_cash(100.0, 50.0, 3), DebtConfig(share=1.0, tenor=2, rate=0.1))
    assert res.equity_flows[0] == 0.0 and res.equity_irr is None
    zero = levered(_cash(100.0, 50.0, 2), DebtConfig(share=0.0, repayment="sculpted"))
    assert zero.service == [0.0, 0.0] and zero.min_dscr is None
    assert zero.avg_dscr is None
    assert irr(zero.equity_flows) == pytest.approx(_cash(100.0, 50.0, 2).irr)
    for bad, match in (
        ({"repayment": "balloon"}, "repayment"),
        ({"share": 1.5}, "share"),
        ({"tenor": 0}, "tenor"),
        ({"target_dscr": 0.0}, "target_dscr"),
    ):
        with pytest.raises(ValueError, match=match):
            DebtConfig(**bad)  # type: ignore[arg-type]


def test_cash_flow_result_to_dict_layers() -> None:
    cash = _cash(100.0, 40.0, 4)
    cash.tax = after_tax(cash, TaxConfig())
    cash.debt = levered(cash, DebtConfig(), TaxConfig())
    d = cash.to_dict()
    assert d["after_tax"]["rate"] == 0.27 and d["levered"]["tenor"] == 4
