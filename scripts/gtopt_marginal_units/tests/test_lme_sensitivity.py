# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Sensitivity (PTDF participation-factor) LME — ``_lme`` and its wiring.

Reference: the 3-bus triangle of the internal literature review on
marginal units, §2 (equal reactances, line 3–2 at its limit, A at bus 1 with c = 20, B at
bus 2 with c = 50): α_3 = (A: +2, B: −1), LMP_3 = −10, LME_3 = +1.6
(A coal, B gas) or −1.0 (A biomass, B coal).
"""

from __future__ import annotations

import json
import math
from pathlib import Path

import pandas as pd
import pytest

from gtopt_canonical_feed import Bus, Generator, Line, Topology
from gtopt_marginal_units import _lme
from gtopt_marginal_units._lme import (
    LME_STATUS_DEGENERATE_UNIQUE,
    LME_STATUS_EXACT,
    LME_STATUS_FALLBACK,
    LmeCellInputs,
    REASON_DEGENERATE,
    REASON_ILL_CONDITIONED,
    REASON_INFEASIBLE,
    REASON_NO_MARGINAL,
    REASON_NO_PRICE,
    REASON_NO_PTDF,
    REASON_PRICE_MISMATCH,
    SensitivityLme,
    select_marginal_set,
)
from gtopt_marginal_units._reconstruct import ZoneR3Result
from gtopt_marginal_units._recipes import build_recipes_for_cell
from gtopt_marginal_units.constants import (
    EXIT_OK,
    EXIT_UNATTRIBUTED,
    Confidence,
    FormulaKind,
    Tolerances,
)
from gtopt_marginal_units.main import cli

_CELL = (1, 1, 1, None, None, "simulated")


# ---------------------------------------------------------------------------
# Fixtures / builders.
# ---------------------------------------------------------------------------


def _gen(uid, bus, mc, rate, kind="thermal", pmax=200.0):
    return Generator(
        uid=uid,
        name=f"g{uid}",
        bus_uid=bus,
        pmin=0.0,
        pmax=pmax,
        declared_MC=mc,
        kind=kind,
        emission_rate=rate,
    )


def _line(uid, a, b, x=0.1, tmax=500.0):
    return Line(
        uid=uid, bus_a_uid=a, bus_b_uid=b, tmax_ab=tmax, tmax_ba=tmax, reactance=x
    )


def _triangle(rate_a: float, rate_b: float, reactance: float | None = 0.1) -> Topology:
    return Topology(
        buses=[Bus(uid=u, name=f"b{u}") for u in (1, 2, 3)],
        generators=[_gen(1, 1, 20.0, rate_a), _gen(2, 2, 50.0, rate_b)],
        lines=[
            _line(1, 1, 2, x=reactance),
            _line(2, 1, 3, x=reactance),
            _line(3, 3, 2, x=reactance, tmax=30.0),
        ],
    )


_TRI_LMP = {1: 20.0, 2: 50.0, 3: -10.0}
_TRI_DISPATCH = {1: 90.0, 2: 30.0}
_TRI_LINE_RC = {3: -90.0}


def _compute(topo, **kw):
    args = {
        "buses": [b.uid for b in topo.buses],
        "lmp_by_bus": _TRI_LMP,
        "dispatch_by_uid": _TRI_DISPATCH,
        "line_rc_by_uid": _TRI_LINE_RC,
        "gen_rc_by_uid": {},
    }
    args.update(kw)
    return SensitivityLme.for_topology(topo).compute(**args)


def _recipes(**kw):
    """``build_recipes_for_cell`` with the LME inputs as flat kwargs."""
    lme = LmeCellInputs(
        method=kw.pop("lme_method", "zone"),
        line_rc_by_uid=kw.pop("line_rc_by_uid", {}),
        gen_rc_by_uid=kw.pop("gen_rc_by_uid", None),
        line_flow_by_uid=kw.pop("line_flow_by_uid", {}),
    )
    return build_recipes_for_cell(lme=lme, **kw)


def _zr(kind, uids, lam, zone=0):
    return ZoneR3Result(
        zone_id=zone,
        lambda_z=lam,
        formula_kind=kind,
        marginal_gen_uids=uids,
        confidence=Confidence.MERIT_ORDER,
        degenerate=False,
        reason="interior_rc_zero_lp_dual",
        clamped=False,
    )


def _tri_recipes(rate_a, rate_b, **kw):
    """The zone method on the triangle (one zone, mean λ > 0, A marginal)."""
    topo = _triangle(rate_a, rate_b)
    zone_of = {1: 0, 2: 0, 3: 0}
    zres = {0: _zr(FormulaKind.SINGLE_UNIT.value, [1], lam=20.0)}
    return _recipes(
        cell_key=_CELL,
        topology=topo,
        zone_of=zone_of,
        zone_results=zres,
        dispatch_by_uid=_TRI_DISPATCH,
        lmp_by_bus=_TRI_LMP,
        line_rc_by_uid=_TRI_LINE_RC,
        gen_rc_by_uid={},
        **kw,
    )


# ---------------------------------------------------------------------------
# 1. The literature triangle.
# ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    ("rate_a", "rate_b", "lme3"),
    [(1.0, 0.4, 1.6), (0.0, 1.0, -1.0)],
    ids=["coal_gas", "biomass_coal"],
)
def test_triangle_lme(rate_a, rate_b, lme3):
    res = _compute(_triangle(rate_a, rate_b))
    r3 = res[3]
    assert r3.status == LME_STATUS_EXACT
    assert r3.ok
    assert r3.marginal_uids == (1, 2)
    assert r3.weights == pytest.approx((2.0, -1.0))
    assert r3.price == pytest.approx(-10.0)
    assert r3.lme == pytest.approx(lme3)
    # Buses with their own marginal unit get that unit's rate.
    assert res[1].lme == pytest.approx(rate_a)
    assert res[2].lme == pytest.approx(rate_b)


@pytest.mark.parametrize(
    ("rate_a", "rate_b", "lme3"), [(1.0, 0.4, 1.6), (0.0, 1.0, -1.0)]
)
def test_triangle_neg_lmp_sensitivity_recipe_rows(rate_a, rate_b, lme3):
    price, em = _tri_recipes(rate_a, rate_b, neg_lmp_emissions="sensitivity")
    by_bus = {r.bus_uid: r for r in em}
    pby_bus = {r.bus_uid: r for r in price}
    r3 = by_bus[3]
    assert r3.lme_method == "sensitivity"
    assert r3.lme_status == LME_STATUS_EXACT
    assert r3.recomputed_value == pytest.approx(lme3)
    assert r3.marginal_gen_uids == [1, 2]
    assert r3.marginal_weights == pytest.approx([2.0, -1.0])
    assert r3.marginal_data == pytest.approx([rate_a, rate_b])
    d = r3.to_dict("emission")
    assert d["lme_t_per_mwh"] == pytest.approx(lme3)
    assert d["effective_emission_intensity_t_per_mwh"] == pytest.approx(lme3)
    assert d["lme_status"] == LME_STATUS_EXACT
    # Shared sensitivity on the price row; the price is never clipped.
    p3 = pby_bus[3]
    assert p3.marginal_weights == pytest.approx([2.0, -1.0])
    assert p3.marginal_data == pytest.approx([20.0, 50.0])
    assert p3.recomputed_value == pytest.approx(-10.0)
    assert sum(w * c for w, c in zip(p3.marginal_weights, p3.marginal_data)) == (
        pytest.approx(-10.0)
    )
    # Positive buses keep the zone method under --neg-lmp-emissions.
    assert by_bus[1].lme_method == "zone"
    assert by_bus[1].lme_status == ""
    assert math.isnan(by_bus[1].lme_value)


def test_triangle_walk_up_and_zero_miss_the_kvl_negative_bus():
    """The zone rule gives bus 3 the zone unit's rate whatever the mode."""
    for mode in ("walk_up", "zero"):
        _, em = _tri_recipes(1.0, 0.4, neg_lmp_emissions=mode)
        r3 = next(r for r in em if r.bus_uid == 3)
        assert r3.to_dict("emission")["effective_emission_intensity_t_per_mwh"] == (
            pytest.approx(1.0)
        )
        assert r3.lme_status == ""


def test_lme_method_sensitivity_applies_to_every_bus():
    _, em = _tri_recipes(1.0, 0.4, lme_method="sensitivity")
    got = {r.bus_uid: r.recomputed_value for r in em}
    assert got == pytest.approx({1: 1.0, 2: 0.4, 3: 1.6})
    assert {r.lme_status for r in em} == {LME_STATUS_EXACT}
    assert {r.loss_factor_status for r in em} == {"n/a"}


def test_zero_mode_wins_on_zone_negative_cells():
    topo = _triangle(1.0, 0.4)
    _, em = _recipes(
        cell_key=_CELL,
        topology=topo,
        zone_of={1: 0, 2: 0, 3: 0},
        zone_results={0: _zr(FormulaKind.SINGLE_UNIT.value, [1], lam=-5.0)},
        dispatch_by_uid=_TRI_DISPATCH,
        lmp_by_bus=_TRI_LMP,
        line_rc_by_uid=_TRI_LINE_RC,
        neg_lmp_emissions="zero",
        lme_method="sensitivity",
    )
    assert {r.emission_zero_reason for r in em} == {"neg_lmp_renewable_spill"}
    assert {r.lme_status for r in em} == {""}


def test_clamp_negative_lmp_takes_precedence():
    _, em = _tri_recipes(
        1.0, 0.4, neg_lmp_emissions="sensitivity", clamp_negative_lmp=True
    )
    assert {r.lme_status for r in em} == {""}


def test_demand_fail_bus_is_not_re_attributed():
    _, em = _recipes(
        cell_key=_CELL,
        topology=_triangle(1.0, 0.4),
        zone_of={1: 0, 2: 0, 3: 0},
        zone_results={0: _zr(FormulaKind.DEMAND_FAIL.value, [], lam=1000.0)},
        dispatch_by_uid=_TRI_DISPATCH,
        lmp_by_bus={1: 1000.0, 2: 1000.0, 3: 1000.0},
        line_rc_by_uid={},
        lme_method="sensitivity",
    )
    assert {r.lme_status for r in em} == {""}


def test_invalid_lme_method_raises():
    with pytest.raises(ValueError, match="lme_method"):
        _tri_recipes(1.0, 0.4, lme_method="bogus")


# ---------------------------------------------------------------------------
# 2. Radial congestion = zone method.
# ---------------------------------------------------------------------------


def test_radial_congestion_matches_zone_method():
    """Chain 1–2–3, line 2–3 binding: buses 1, 2 → A, bus 3 → B."""
    topo = Topology(
        buses=[Bus(uid=u, name=f"b{u}") for u in (1, 2, 3)],
        generators=[_gen(1, 1, 20.0, 0.9), _gen(2, 3, 50.0, 0.3)],
        lines=[_line(1, 1, 2), _line(2, 2, 3, tmax=40.0)],
    )
    lmp = {1: 20.0, 2: 20.0, 3: 50.0}
    disp = {1: 100.0, 2: 10.0}
    zone_of = {1: 0, 2: 0, 3: 1}
    zres = {
        0: _zr(FormulaKind.SINGLE_UNIT.value, [1], lam=20.0, zone=0),
        1: _zr(FormulaKind.SINGLE_UNIT.value, [2], lam=50.0, zone=1),
    }
    common = {
        "cell_key": _CELL,
        "topology": topo,
        "zone_of": zone_of,
        "zone_results": zres,
        "dispatch_by_uid": disp,
        "lmp_by_bus": lmp,
        "line_rc_by_uid": {2: -30.0},
        "gen_rc_by_uid": {},
    }
    _, em_zone = _recipes(**common)
    _, em_sens = _recipes(**common, lme_method="sensitivity")
    zone_eff = {
        r.bus_uid: r.to_dict("e")["effective_emission_intensity_t_per_mwh"]
        for r in em_zone
    }
    sens_eff = {
        r.bus_uid: r.to_dict("e")["effective_emission_intensity_t_per_mwh"]
        for r in em_sens
    }
    assert sens_eff == pytest.approx(zone_eff)
    assert sens_eff == pytest.approx({1: 0.9, 2: 0.9, 3: 0.3})
    assert {r.lme_status for r in em_sens} == {LME_STATUS_EXACT}


# ---------------------------------------------------------------------------
# 3. No congestion / degenerate.
# ---------------------------------------------------------------------------


def _two_bus(rate1, rate2, mc2=20.0):
    return Topology(
        buses=[Bus(uid=1, name="b1"), Bus(uid=2, name="b2")],
        generators=[_gen(1, 1, 20.0, rate1), _gen(2, 2, mc2, rate2)],
        lines=[_line(1, 1, 2)],
    )


def test_no_congestion_single_marginal_unit():
    topo = _two_bus(0.7, 0.2, mc2=60.0)
    res = SensitivityLme.for_topology(topo).compute(
        buses=[1, 2],
        lmp_by_bus={1: 20.0, 2: 20.0},
        dispatch_by_uid={1: 50.0, 2: 0.0},
        line_rc_by_uid={},
        gen_rc_by_uid={2: 40.0},
    )
    for b in (1, 2):
        assert res[b].status == LME_STATUS_EXACT
        assert res[b].lme == pytest.approx(0.7)
        assert res[b].weights == pytest.approx((1.0,))


def test_degenerate_tie_with_equal_rates_is_unique():
    topo = _two_bus(0.5, 0.5)
    res = SensitivityLme.for_topology(topo).compute(
        buses=[1, 2],
        lmp_by_bus={1: 20.0, 2: 20.0},
        dispatch_by_uid={1: 50.0, 2: 50.0},
        line_rc_by_uid={},
    )
    assert res[1].status == LME_STATUS_DEGENERATE_UNIQUE
    assert res[1].lme == pytest.approx(0.5)
    assert sum(res[1].weights) == pytest.approx(1.0)


def test_degenerate_tie_with_different_rates_falls_back():
    topo = _two_bus(0.9, 0.1)
    res = SensitivityLme.for_topology(topo).compute(
        buses=[1, 2],
        lmp_by_bus={1: 20.0, 2: 20.0},
        dispatch_by_uid={1: 50.0, 2: 50.0},
        line_rc_by_uid={},
    )
    assert res[1].status == LME_STATUS_FALLBACK
    assert res[1].fallback_reason == REASON_DEGENERATE
    assert not res[1].ok
    assert math.isnan(res[1].lme)


def test_degenerate_fallback_keeps_zone_value_on_recipe_row():
    topo = _two_bus(0.9, 0.1)
    _, em = _recipes(
        cell_key=_CELL,
        topology=topo,
        zone_of={1: 0, 2: 0},
        zone_results={0: _zr(FormulaKind.TIED_UNITS.value, [1, 2], lam=20.0)},
        dispatch_by_uid={1: 50.0, 2: 50.0},
        lmp_by_bus={1: 20.0, 2: 20.0},
        line_rc_by_uid={},
        lme_method="sensitivity",
    )
    for r in em:
        d = r.to_dict("e")
        assert d["lme_status"] == LME_STATUS_FALLBACK
        assert d["lme_fallback_reason"] == REASON_DEGENERATE
        assert d["effective_emission_intensity_t_per_mwh"] == pytest.approx(0.5)
        assert r.marginal_weights == pytest.approx([0.5, 0.5])


# ---------------------------------------------------------------------------
# 4. Storage marginal.
# ---------------------------------------------------------------------------


def test_storage_marginal_uses_walk_up_rate():
    """Battery interior (basic), peaker idle with headroom: e* = 0.7."""
    topo = Topology(
        buses=[Bus(uid=1, name="b1")],
        generators=[
            _gen(1, 1, 0.0, 0.0, kind="battery", pmax=50.0),
            _gen(2, 1, 80.0, 0.7),
            _gen(3, 1, 10.0, 0.4),
        ],
        lines=[],
    )
    lmp = {1: 35.0}
    disp = {1: 20.0, 2: 0.0, 3: 200.0}  # g3 at pmax
    _, em = _recipes(
        cell_key=_CELL,
        topology=topo,
        zone_of={1: 0},
        zone_results={0: _zr(FormulaKind.HYDRO_MARGINAL.value, [1], lam=35.0)},
        dispatch_by_uid=disp,
        lmp_by_bus=lmp,
        line_rc_by_uid={},
        gen_rc_by_uid={2: 45.0, 3: -25.0},
        lme_method="sensitivity",
    )
    r = em[0]
    assert r.lme_status == LME_STATUS_EXACT
    assert r.marginal_gen_uids == [1]
    assert r.marginal_data == pytest.approx([0.7])
    assert r.to_dict("e")["effective_emission_intensity_t_per_mwh"] == pytest.approx(
        0.7
    )


def test_storage_rate_defaults_to_zero_without_callback():
    topo = Topology(
        buses=[Bus(uid=1, name="b1")],
        generators=[_gen(1, 1, 0.0, 0.0, kind="hydro", pmax=50.0)],
        lines=[],
    )
    res = SensitivityLme.for_topology(topo).compute(
        buses=[1],
        lmp_by_bus={1: 35.0},
        dispatch_by_uid={1: 20.0},
        line_rc_by_uid={},
        gen_rc_by_uid={},
    )
    assert res[1].ok
    assert res[1].lme == 0.0


# ---------------------------------------------------------------------------
# 5. Consistency-check failure and other fallbacks.
# ---------------------------------------------------------------------------


def test_price_mismatch_falls_back_to_walk_up():
    lmp = {1: 20.0, 2: 50.0, 3: -5.0}  # not the PTDF-consistent −10
    res = _compute(_triangle(1.0, 0.4), lmp_by_bus=lmp)
    assert res[3].status == LME_STATUS_FALLBACK
    assert res[3].fallback_reason == REASON_PRICE_MISMATCH
    assert res[3].price == pytest.approx(-10.0)
    assert res[1].ok  # the other buses still pass

    _, em_bad = _recipes(
        cell_key=_CELL,
        topology=_triangle(1.0, 0.4),
        zone_of={1: 0, 2: 0, 3: 0},
        zone_results={0: _zr(FormulaKind.SINGLE_UNIT.value, [1], lam=20.0)},
        dispatch_by_uid=_TRI_DISPATCH,
        lmp_by_bus=lmp,
        line_rc_by_uid=_TRI_LINE_RC,
        neg_lmp_emissions="sensitivity",
    )
    r3 = next(r for r in em_bad if r.bus_uid == 3)
    d = r3.to_dict("e")
    assert d["lme_status"] == LME_STATUS_FALLBACK
    assert d["lme_fallback_reason"] == REASON_PRICE_MISMATCH
    # walk-up / zone value stays (A's rate).
    assert d["effective_emission_intensity_t_per_mwh"] == pytest.approx(1.0)
    assert r3.marginal_gen_uids == [1]


def test_missing_binding_line_recovered_from_primal_flow():
    """rc stream misses the binding line; its flow at the limit adds it."""
    res = _compute(
        _triangle(1.0, 0.4),
        line_rc_by_uid={},
        line_flow_by_uid={1: 60.0, 2: 30.0, 3: 30.0},
    )
    assert res[3].status == LME_STATUS_EXACT
    assert res[3].lme == pytest.approx(1.6)


def test_inconsistent_system_without_flows():
    """Two binding lines but one marginal unit: no α satisfies S α = r."""
    topo = _triangle(1.0, 0.4)
    res = SensitivityLme.for_topology(topo).compute(
        buses=[3],
        lmp_by_bus=_TRI_LMP,
        dispatch_by_uid={1: 90.0, 2: 0.0},
        line_rc_by_uid={2: -5.0, 3: -90.0},
        gen_rc_by_uid={},
    )
    assert res[3].fallback_reason == REASON_INFEASIBLE


def test_no_ptdf_when_reactance_non_positive(caplog: pytest.LogCaptureFixture):
    """A KVL line with X <= 0 still has no PTDF (a missing X is a DC link)."""
    with caplog.at_level("WARNING", logger="gtopt_marginal_units._lme"):
        res = _compute(_triangle(1.0, 0.4, reactance=0.0))
    assert {r.fallback_reason for r in res.values()} == {REASON_NO_PTDF}
    assert "sensitivity LME: no PTDF" in caplog.text


def test_unknown_bus_is_no_ptdf():
    res = _compute(_triangle(1.0, 0.4), buses=[99])
    assert res[99].fallback_reason == REASON_NO_PTDF


def test_no_marginal_units():
    res = _compute(_triangle(1.0, 0.4), dispatch_by_uid={1: 200.0, 2: 0.0})
    assert {r.fallback_reason for r in res.values()} == {REASON_NO_MARGINAL}


def test_no_bus_price():
    res = _compute(_triangle(1.0, 0.4), lmp_by_bus={1: 20.0, 2: 50.0})
    assert res[3].fallback_reason == REASON_NO_PRICE


def test_ill_conditioned(monkeypatch):
    monkeypatch.setattr(_lme, "_COND_MAX", 0.5)
    topo = _triangle(1.0, 0.4)
    SensitivityLme.for_topology(topo)._cache.clear()
    res = _compute(topo)
    assert res[3].fallback_reason == REASON_ILL_CONDITIONED


def test_rationing_marginal_unit():
    """Bus 2 rationed at its demand-fail cost: a virtual unit (uid −2)."""
    topo = _triangle(1.0, 0.4)
    lmp = {1: 20.0, 2: 1000.0, 3: 2 * 20.0 - 1000.0}
    res = _compute(
        topo,
        lmp_by_bus=lmp,
        dispatch_by_uid={1: 90.0, 2: 200.0},  # B at pmax
        rationing_cost_by_bus={1: 1000.0, 2: 1000.0, 3: 0.0},
    )
    assert res[3].ok
    assert res[3].marginal_uids == (1, -2)
    assert res[3].weights == pytest.approx((2.0, -1.0))
    assert res[3].lme == pytest.approx(2.0)


# ---------------------------------------------------------------------------
# 6. Marginal-set selection and caching.
# ---------------------------------------------------------------------------


def test_select_marginal_set_filters():
    tol = Tolerances.default()
    gens = [
        _gen(1, 1, 20.0, 0.5),  # interior, rc 0, MC = LMP → in
        _gen(2, 1, 20.0, 0.5),  # rc ≠ 0 → out
        _gen(3, 1, 0.0, 0.0, kind="profile"),  # MC ≠ LMP (profile cap) → out
        _gen(4, 1, 99.0, 0.0, kind="battery"),  # storage: rc only → in
        _gen(5, 1, 20.0, 0.5),  # at pmax → out
    ]
    disp = {1: 50.0, 2: 50.0, 3: 50.0, 4: 10.0, 5: 200.0}
    got = select_marginal_set(
        gens,
        dispatch_by_uid=disp,
        lmp_by_bus={1: 20.0},
        gen_rc_by_uid={2: 3.0},
        tol=tol,
    )
    assert [g.uid for g in got] == [1, 4]
    # srmc_sol overrides the declared MC.
    got = select_marginal_set(
        gens[:1],
        dispatch_by_uid=disp,
        lmp_by_bus={1: 20.0},
        gen_srmc_by_uid={1: 25.0},
    )
    assert not got
    # No rc stream and no price → cannot tell; excluded.
    got = select_marginal_set(gens[:1], dispatch_by_uid=disp, lmp_by_bus={})
    assert not got
    # rc stream present, no price → rc decides.
    got = select_marginal_set(
        gens[:1], dispatch_by_uid=disp, lmp_by_bus={}, gen_rc_by_uid={}
    )
    assert [g.uid for g in got] == [1]


def test_engine_is_cached_per_topology_and_solves_are_reused():
    topo = _triangle(1.0, 0.4)
    eng = SensitivityLme.for_topology(topo)
    assert SensitivityLme.for_topology(topo) is eng
    eng._cache.clear()
    _compute(topo)
    assert len(eng._cache) == 1
    _compute(topo)
    assert len(eng._cache) == 1
    eng.max_cache = 1
    _compute(topo, line_rc_by_uid={})  # new key evicts the old one
    assert len(eng._cache) == 1
    eng.max_cache = 4096
    other = _triangle(1.0, 0.4)
    assert SensitivityLme.for_topology(other) is not eng


# ---------------------------------------------------------------------------
# 7. CLI wiring on a synthetic gtopt output (the triangle).
# ---------------------------------------------------------------------------


def _write_long(path: Path, values: dict[int, float]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    pd.DataFrame(
        {
            "scenario": [1] * len(values),
            "stage": [1] * len(values),
            "block": [1] * len(values),
            "uid": list(values),
            "value": list(values.values()),
        }
    ).to_csv(path, index=False)


@pytest.fixture
def triangle_case(tmp_path: Path) -> tuple[Path, Path]:
    planning = {
        "options": {"demand_fail_cost": 1000.0, "scale_objective": 1.0},
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1.0}],
            "stage_array": [{"uid": 1}],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "name": "tri",
            "bus_array": [{"uid": u, "name": f"b{u}"} for u in (1, 2, 3)],
            "generator_array": [
                {
                    "uid": 1,
                    "name": "A",
                    "bus": "b1",
                    "pmin": 0,
                    "pmax": 200,
                    "gcost": 20.0,
                    "emission_rate": 1.0,
                    "type": "thermal",
                },
                {
                    "uid": 2,
                    "name": "B",
                    "bus": "b2",
                    "pmin": 0,
                    "pmax": 200,
                    "gcost": 50.0,
                    "emission_rate": 0.4,
                    "type": "thermal",
                },
            ],
            "demand_array": [{"uid": 1, "name": "d2", "bus": "b2", "lmax": 120}],
            "line_array": [
                {
                    "uid": u,
                    "name": f"l{u}",
                    "bus_a": a,
                    "bus_b": b,
                    "reactance": 0.1,
                    "tmax_ab": t,
                    "tmax_ba": t,
                }
                for u, a, b, t in (
                    (1, "b1", "b2", 500),
                    (2, "b1", "b3", 500),
                    (3, "b3", "b2", 30),
                )
            ],
        },
    }
    plan = tmp_path / "planning.json"
    plan.write_text(json.dumps(planning))
    out = tmp_path / "out"
    _write_long(out / "Generator/generation_sol.csv", {1: 90.0, 2: 30.0})
    _write_long(out / "Generator/generation_cost.csv", {})
    _write_long(out / "Bus/balance_dual.csv", _TRI_LMP)
    _write_long(out / "Line/flow_sol.csv", {1: 60.0, 2: 30.0, 3: 30.0})
    _write_long(out / "Line/flow_cost.csv", {3: -90.0})
    _write_long(out / "Demand/load_sol.csv", {1: 120.0})
    return plan, out


@pytest.mark.parametrize(
    ("flag", "expected"),
    [
        (["--neg-lmp-emissions", "sensitivity"], {1: 1.0, 2: 1.0, 3: 1.6}),
        (["--lme-method", "sensitivity"], {1: 1.0, 2: 0.4, 3: 1.6}),
    ],
)
def test_cli_triangle(triangle_case, tmp_path, flag, expected, caplog):
    plan, out = triangle_case
    dest = tmp_path / "mu"
    caplog.set_level("INFO", logger="gtopt_marginal_units")
    code = cli(
        [
            "--input-kind",
            "gtopt-dir",
            "--mode",
            "simulated",
            "--planning",
            str(plan),
            "--output",
            str(out),
            "--out",
            str(dest),
            "--no-require-reduced-cost",
            *flag,
        ]
    )
    assert code == 0
    em = pd.read_parquet(dest / "bus_emission_intensity_recipe.parquet")
    got = dict(zip(em["bus_uid"], em["effective_emission_intensity_t_per_mwh"]))
    assert got == pytest.approx(expected)
    assert {"lme_method", "lme_status", "lme_fallback_reason", "lme_t_per_mwh"} <= set(
        em.columns
    )
    manifest = json.loads((dest / "manifest.json").read_text())
    blob = json.dumps(manifest)
    assert "sensitivity" in blob
    assert "sensitivity LME:" in caplog.text


def test_cli_fallback_summary(triangle_case, tmp_path, caplog):
    plan, out = triangle_case
    _write_long(out / "Bus/balance_dual.csv", {1: 20.0, 2: 50.0, 3: -5.0})
    dest = tmp_path / "mu"
    caplog.set_level("INFO", logger="gtopt_marginal_units")
    code = cli(
        [
            "--input-kind",
            "gtopt-dir",
            "--mode",
            "simulated",
            "--planning",
            str(plan),
            "--output",
            str(out),
            "--out",
            str(dest),
            "--no-require-reduced-cost",
            "--neg-lmp-emissions",
            "sensitivity",
        ]
    )
    assert code in (EXIT_OK, EXIT_UNATTRIBUTED)
    assert "'price_mismatch': 1" in caplog.text
    em = pd.read_parquet(dest / "bus_emission_intensity_recipe.parquet")
    row = em[em["bus_uid"] == 3].iloc[0]
    assert row["lme_fallback_reason"] == REASON_PRICE_MISMATCH


def test_engine_ignores_foreign_gens_lines_and_flows():
    """Gens on unknown buses, inactive lines and unknown flow uids."""
    topo = _triangle(1.0, 0.4)
    topo = Topology(
        buses=topo.buses,
        generators=[*topo.generators, _gen(9, 99, 20.0, 0.1)],
        lines=[
            *topo.lines,
            Line(
                uid=7,
                bus_a_uid=1,
                bus_b_uid=2,
                tmax_ab=10.0,
                tmax_ba=10.0,
                reactance=0.1,
                active=False,
            ),
        ],
    )
    res = _compute(topo, line_flow_by_uid={3: 30.0, 7: 10.0, 42: 1.0})
    assert res[3].lme == pytest.approx(1.6)
    assert res[3].marginal_uids == (1, 2)


def test_lme_summary_is_silent_without_sensitivity_rows(caplog):
    from gtopt_marginal_units import main as mu  # noqa: PLC0415

    caplog.set_level("INFO", logger="gtopt_marginal_units")
    _, em = _tri_recipes(1.0, 0.4)
    mu._log_lme_summary(em)  # pylint: disable=protected-access
    assert "sensitivity LME" not in caplog.text


# ---------------------------------------------------------------------------
# DC (reactance-less) links: AC triangle 1-2-3 plus a DC spur 3 -> 4.
#
# Line 3 (3-2) binding as in the triangle reference: α_3 = (A: +2, B: −1),
# LMP_3 = −10, LME_3 = 2·1.0 − 0.4 = +1.6.  A free DC link carries bus 3's
# price and LME to bus 4; a binding one fixes its flow, so bus 4 is served
# by its own marginal unit (or nothing).
# ---------------------------------------------------------------------------

_DC_UID = 4


def _dc_link(uid, a, b, tmax=100.0):
    return Line(
        uid=uid, bus_a_uid=a, bus_b_uid=b, tmax_ab=tmax, tmax_ba=tmax, reactance=None
    )


def _triangle_dc_spur(*, gen4: bool = False) -> Topology:
    tri = _triangle(1.0, 0.4)
    gens = list(tri.generators)
    if gen4:
        gens.append(_gen(4, 4, 80.0, 0.7))
    return Topology(
        buses=[Bus(uid=u, name=f"b{u}") for u in (1, 2, 3, 4)],
        generators=gens,
        lines=[*tri.lines, _dc_link(_DC_UID, 3, 4)],
    )


def test_dc_spur_free_link_passes_price_and_lme():
    """Regression: one DC link used to make every bus ``no_ptdf``."""
    topo = _triangle_dc_spur()
    res = _compute(topo, lmp_by_bus={**_TRI_LMP, 4: -10.0})
    assert all(r.status == LME_STATUS_EXACT for r in res.values()), res
    assert res[3].lme == pytest.approx(1.6)
    assert res[4].lme == pytest.approx(1.6)
    assert res[4].weights == pytest.approx((2.0, -1.0))
    assert res[4].price == pytest.approx(-10.0)
    assert res[1].lme == pytest.approx(1.0)
    assert res[2].lme == pytest.approx(0.4)


def test_dc_spur_binding_link_splits_price():
    """A binding DC link is fixed: bus 4 takes its own marginal unit."""
    topo = _triangle_dc_spur(gen4=True)
    res = _compute(
        topo,
        lmp_by_bus={**_TRI_LMP, 4: 80.0},
        dispatch_by_uid={**_TRI_DISPATCH, 4: 10.0},
        line_rc_by_uid={**_TRI_LINE_RC, _DC_UID: 90.0},
    )
    assert all(r.status == LME_STATUS_EXACT for r in res.values()), res
    assert res[4].lme == pytest.approx(0.7)
    assert res[4].price == pytest.approx(80.0)
    assert res[3].lme == pytest.approx(1.6)
    # bus 4's unit takes no part in the AC island's response
    assert dict(zip(res[3].marginal_uids, res[3].weights))[4] == pytest.approx(0.0)


def test_dc_spur_binding_link_without_unit_is_inconsistent():
    """Fixed DC flow and no marginal unit behind it: no response at bus 4."""
    topo = _triangle_dc_spur()
    res = _compute(
        topo,
        lmp_by_bus={**_TRI_LMP, 4: 1000.0},
        line_rc_by_uid={**_TRI_LINE_RC, _DC_UID: 1010.0},
    )
    assert res[4].fallback_reason == REASON_INFEASIBLE
    assert res[3].status == LME_STATUS_EXACT
    assert res[3].lme == pytest.approx(1.6)


def test_dc_spur_saturated_link_found_from_primal_flow():
    """A DC link at its limit with no reported dual is fixed on retry."""
    topo = _triangle_dc_spur(gen4=True)
    res = _compute(
        topo,
        lmp_by_bus={**_TRI_LMP, 4: 80.0},
        dispatch_by_uid={**_TRI_DISPATCH, 4: 10.0},
        line_flow_by_uid={_DC_UID: 100.0},
    )
    assert res[4].status == LME_STATUS_EXACT
    assert res[4].lme == pytest.approx(0.7)


def test_dc_link_inside_one_island_is_exact():
    """A free DC link that no binding row sees adds no null space."""
    topo = _two_bus(0.7, 0.2, mc2=60.0)
    topo = Topology(
        buses=topo.buses,
        generators=topo.generators,
        lines=[*topo.lines, _dc_link(9, 1, 2)],
    )
    res = SensitivityLme.for_topology(topo).compute(
        buses=[1, 2],
        lmp_by_bus={1: 20.0, 2: 20.0},
        dispatch_by_uid={1: 50.0, 2: 0.0},
        line_rc_by_uid={},
        gen_rc_by_uid={2: 40.0},
    )
    for b in (1, 2):
        assert res[b].status == LME_STATUS_EXACT
        assert res[b].lme == pytest.approx(0.7)


def test_dc_only_link_between_two_buses():
    """Two buses joined by a DC link only: two AC islands, one price."""
    topo = Topology(
        buses=[Bus(uid=1, name="b1"), Bus(uid=2, name="b2")],
        generators=[_gen(1, 1, 20.0, 0.9)],
        lines=[_dc_link(5, 1, 2)],
    )
    res = SensitivityLme.for_topology(topo).compute(
        buses=[1, 2],
        lmp_by_bus={1: 20.0, 2: 20.0},
        dispatch_by_uid={1: 50.0},
        line_rc_by_uid={},
        gen_rc_by_uid={},
    )
    for b in (1, 2):
        assert res[b].status == LME_STATUS_EXACT
        assert res[b].lme == pytest.approx(0.9)
