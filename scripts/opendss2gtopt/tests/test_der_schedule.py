# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Customer-side DER schedules (opendss2gtopt.der_schedule), incl. the
T3 C&I / cliente-libre / genset subcases of the DER design."""

from __future__ import annotations

import numpy as np
import pytest

from opendss2gtopt import der_schedule as ds

CAL = ds.Calendar.days(6, 1)  # one June day: inside the punta season
# C&I load with its own peak in the punta window (18–21)
CI = np.array(
    [50.0] * 7 + [80.0] * 4 + [120.0] * 6 + [100.0] + [150.0] * 4 + [60.0] * 2
)
# a cliente libre whose OWN peak is at midday (11–16), not in 18–21
CL = np.array(
    [60.0] * 8 + [100.0] * 3 + [200.0] * 6 + [100.0] + [110.0] * 4 + [60.0] * 2
)
# feeder background load: evening peak (coincident with CI)
FEEDER = np.array([400.0] * 8 + [500.0] * 9 + [700.0] * 5 + [450.0] * 2)


def _bat(**kw: float) -> ds.BatterySpec:
    spec = {"e_max": 200.0, "p_max": 60.0, "soc0": 1.0, "soc_min": 0.0}
    spec.update(kw)
    return ds.BatterySpec(**spec)


def test_calendar_and_billing_metrics() -> None:
    cal = ds.Calendar.days(7, 2)
    assert len(cal) == 48
    with pytest.raises(ValueError):
        ds.Calendar(months=(1,), hours=(0, 1))
    with pytest.raises(ValueError):
        ds.Calendar(months=(1,), hours=(0,), working=(True, False))
    grid = np.arange(24.0)
    assert ds.BillingPeak("m", 1.0).value(grid, CAL) == 23.0
    top = ds.BillingPeak("t", 1.0, metric="top_n_mean", n=2)
    assert top.metric == "mean_top_n"
    assert top.value(grid, CAL) == pytest.approx(22.5)
    co = ds.BillingPeak("c", 1.0, metric="coincident", coincident_hours=(0, 2, 99))
    assert co.window(CAL) == [0, 2]
    assert co.value(grid, CAL) == pytest.approx(1.0)
    summer = ds.BillingPeak("s", 1.0, months=frozenset({1}))
    assert summer.value(grid, CAL) == 0.0
    with pytest.raises(ValueError):
        ds.BillingPeak("x", 1.0, metric="bogus")
    with pytest.raises(ValueError):
        ds.BillingPeak("x", 1.0, metric="mean_top_n", n=0)
    # exports never count as demand
    assert ds.BillingPeak("m", 1.0).value(-grid, CAL) == 0.0


def test_working_days_window() -> None:
    working = tuple([True] * 24 + [False] * 24)
    cal = ds.Calendar(months=(6,) * 48, hours=tuple(range(24)) * 2, working=working)
    pk = ds.cliente_libre(n=4)[0]
    assert pk.working_days_only
    assert pk.window(cal) == [18, 19, 20, 21]
    assert cal.is_working(30) is False


def test_presets() -> None:
    at = ds.at43()
    assert [p.name for p in at] == ["punta", "leida"]
    assert at[0].hours == frozenset(range(18, 22))
    cl = ds.cliente_libre(dx_max_price=2.0, dx_punta_price=5.0)
    assert [p.name for p in cl] == ["suficiencia", "dx_punta", "dx_max"]
    assert cl[0].n == 52
    co = ds.cliente_libre(control_hours=(18, 19))
    assert co[0].metric == "coincident"
    m26 = ds.cliente_libre(months=frozenset(range(4, 9)))
    assert 9 not in m26[0].months


def test_bill_components() -> None:
    gen = ds.GensetSpec(p_max=10.0, fuel_cost=0.3)
    tar = ds.Tariff.flat(0.1, 24, export_credit=0.05, peaks=ds.at43())
    grid = np.full(24, 10.0)
    grid[12] = -5.0
    b = ds.bill(grid, tar, CAL, genset=gen, genset_kw=np.ones(24))
    assert b["energy"] == pytest.approx(0.1 * 230 - 0.05 * 5)
    assert b["punta"] == pytest.approx(9.0 * 10)
    assert b["fuel"] == pytest.approx(0.3 * 24)
    assert b["total"] == pytest.approx(sum(v for k, v in b.items() if k != "total"))
    assert ds.Tariff.flat(0.1, 3).export_credit is None


def test_rule_modes() -> None:
    load = np.array([1.0] * 8 + [0.5] * 8 + [2.0] * 8)
    pv = np.array([0.0] * 8 + [2.0] * 8 + [0.0] * 8)
    bat = ds.BatterySpec(e_max=4.0, p_max=2.0, soc0=0.0, soc_min=0.0, eta_c=1, eta_d=1)
    sc = ds.self_consumption(load, pv, bat)
    assert sc.charge[:8].sum() == 0.0  # never charges from the grid
    assert sc.charge[8:16].sum() == pytest.approx(4.0)
    assert sc.discharge[16:].sum() == pytest.approx(4.0)
    assert np.all(sc.grid >= -12.0)
    el = ds.export_limited(load, pv, bat, export_limit=1.0)
    # only the 0.5 kW above the 1 kW export limit is stored
    assert el.charge[8:16].sum() == pytest.approx(4.0)
    assert el.charge[8] == pytest.approx(0.5)
    price = np.array([0.05] * 8 + [0.1] * 8 + [0.3] * 8)
    tou = ds.time_of_use(load, None, bat, price)
    assert tou.charge[:8].sum() > 0.0
    assert tou.discharge[16:].sum() > 0.0
    with pytest.raises(ValueError):
        ds.self_consumption(load, pv[:3], bat)
    assert ds._step(bat, 1.0, 0.0) == (0.0, 0.0, 1.0)  # pylint: disable=protected-access


def test_t3_at43_peak_shaving_reduces_billed_demand() -> None:
    tar = ds.Tariff.flat(0.1, 24, peaks=ds.at43())
    before = ds.bill(CI, tar, CAL)
    shave = ds.peak_shave(CI, None, CAL, tar.peaks[0], battery=_bat())
    after = shave.bill(tar, CAL)
    assert after["punta"] < before["punta"]
    assert ds.at43()[0].value(shave.grid, CAL) < 150.0 - 40.0
    opt = ds.optimal_under_tariff(CI, None, CAL, tar, battery=_bat(), cyclic=False)
    # customer optimum is never costlier than the rule
    assert opt.bill(tar, CAL)["total"] <= after["total"] + 1e-6


def test_t3_feeder_peak_effect_needs_coincidence() -> None:
    tar = ds.Tariff.flat(0.1, 24, peaks=ds.at43())
    peak_before = float((FEEDER + CI).max())
    shave = ds.peak_shave(CI, None, CAL, tar.peaks[0], battery=_bat())
    # coincident customer peak (evening): the feeder peak falls
    assert float((FEEDER + shave.grid).max()) < peak_before - 30.0
    # non-coincident: a midday customer shaving its own (leída) peak
    leida = ds.BillingPeak("leida", 2.0)
    own = ds.peak_shave(CL, None, CAL, leida, battery=_bat(), recharge_cap=110.0)
    assert float(own.grid.max()) < float(CL.max())
    # … leaves the evening feeder peak where it was
    assert float((FEEDER + own.grid).max()) >= float((FEEDER + CL).max()) - 1e-6


def test_t3_cliente_libre_targets_the_control_window() -> None:
    peaks = ds.cliente_libre(n=4)
    tar = ds.Tariff.flat(0.1, 24, peaks=peaks)
    sch = ds.peak_shave(CL, None, CAL, peaks[0], battery=_bat())
    win = peaks[0].window(CAL)
    assert win == [18, 19, 20, 21]
    # discharge only in the control window, not at the own (midday) peak
    assert sch.discharge[win].sum() > 0.0
    assert sch.discharge[11:17].sum() == 0.0
    assert sch.bill(tar, CAL)["suficiencia"] < ds.bill(CL, tar, CAL)["suficiencia"]
    co = ds.cliente_libre(control_hours=(19, 20))
    tco = ds.Tariff.flat(0.1, 24, peaks=co)
    opt = ds.optimal_under_tariff(CL, None, CAL, tco, battery=_bat())
    assert opt.grid[[19, 20]].mean() < CL[[19, 20]].mean()


def test_t3_battery_vs_genset_vs_both() -> None:
    peaks = ds.cliente_libre(n=4)
    tar = ds.Tariff.flat(0.1, 24, peaks=peaks)
    gen = ds.GensetSpec(p_max=60.0, fuel_cost=0.3, p_min=0.3, min_run=2, max_hours=6)
    small = _bat(e_max=60.0)
    base = ds.bill(CL, tar, CAL)["total"]
    only_b = ds.optimal_under_tariff(CL, None, CAL, tar, battery=small, cyclic=False)
    only_g = ds.optimal_under_tariff(CL, None, CAL, tar, genset=gen)
    both = ds.optimal_under_tariff(
        CL, None, CAL, tar, battery=small, genset=gen, cyclic=False
    )
    cost_b = only_b.bill(tar, CAL)["total"]
    cost_g = only_g.bill(tar, CAL, gen)["total"]
    cost_both = both.bill(tar, CAL, gen)["total"]
    assert cost_b < base and cost_g < base
    assert cost_both <= min(cost_b, cost_g) + 1e-6
    # the genset covers what the small battery cannot
    assert both.genset.sum() > 0.0
    # genset limits: min load and max run hours
    on = only_g.genset > 1e-6
    assert on.sum() <= 6
    assert np.all(only_g.genset[on] >= 0.3 * 60.0 - 1e-6)
    # greedy genset-only shaving within its allowed window
    rule = ds.peak_shave(
        CL,
        None,
        CAL,
        peaks[0],
        genset=ds.GensetSpec(p_max=60.0, fuel_cost=0.3, hours=frozenset(range(17, 22))),
    )
    assert rule.genset[18:22].sum() > 0.0
    assert rule.genset[:18].sum() == 0.0
    with pytest.raises(ValueError):
        ds.peak_shave(CL, None, CAL, peaks[0])


def test_genset_without_milp_and_fuel_price() -> None:
    gen = ds.GensetSpec(
        p_max=50.0,
        fuel_cost=ds.fuel_cost_per_kwh(1.0),
        max_hours=2,
        hours=frozenset(range(18, 22)),
    )
    assert gen.fuel_cost == pytest.approx(0.27)
    tar = ds.Tariff.flat(0.1, 24, peaks=ds.at43())
    sch = ds.optimal_under_tariff(CI, None, CAL, tar, genset=gen)
    assert sch.genset[:18].sum() == 0.0
    assert sch.genset.sum() / 50.0 <= 2.0 + 1e-6


def test_optimal_export_limit_curtails_pv() -> None:
    load = np.full(24, 1.0)
    pv = np.zeros(24)
    pv[10:14] = 5.0
    tar = ds.Tariff.flat(0.1, 24, export_credit=0.08)
    sch = ds.optimal_under_tariff(load, pv, CAL, tar, export_limit=2.0)
    assert sch.grid.min() == pytest.approx(-2.0)
    assert sch.curtail[10:14] == pytest.approx(np.full(4, 2.0))
    with pytest.raises(ValueError):
        ds.optimal_under_tariff(load, pv, ds.Calendar.days(6, 2), tar)


def test_failed_optimisation_raises() -> None:
    lp = ds._Lp()  # pylint: disable=protected-access
    x = lp.cols(1, 1.0, 1.0)
    lp.row({x[0]: 1.0}, 2.0, 2.0)
    with pytest.raises(RuntimeError):
        lp.solve()


def test_payback() -> None:
    assert ds.payback_years(100.0, 12000.0) == pytest.approx(10.0)
    assert ds.payback_years(100.0, 12000.0, opex_per_year=1200.0) == float("inf")
