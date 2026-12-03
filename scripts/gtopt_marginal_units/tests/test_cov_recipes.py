# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Recipe builder branches: negative LMP, per-bus overrides, edge kinds."""

from __future__ import annotations

import math

import pandas as pd
import pytest

from gtopt_canonical_feed import Generator, Topology
from gtopt_marginal_units._reconstruct import ZoneR3Result
from gtopt_marginal_units._recipes import (
    _explain_em,
    _explain_lmp,
    _formula_data,
    build_recipes_for_cell,
)
from gtopt_marginal_units.constants import Confidence, FormulaKind

_CELL = (1, 1, 1, None, None, "simulated")


def _gen(uid: int, mc: float = 20.0, kind: str = "thermal", bus: int = 1):
    return Generator(
        uid=uid,
        name=f"g{uid}",
        bus_uid=bus,
        pmin=0.0,
        pmax=100.0,
        declared_MC=mc,
        kind=kind,
        emission_rate=0.4,
    )


def _zr(kind: str, uids: list[int], lam: float = 20.0, zone: int = 0):
    return ZoneR3Result(
        zone_id=zone,
        lambda_z=lam,
        formula_kind=kind,
        marginal_gen_uids=uids,
        confidence=Confidence.MERIT_ORDER,
        degenerate=False,
        reason="test",
        clamped=False,
    )


def _build(gens, zone_of, zres, **kw):
    return build_recipes_for_cell(
        cell_key=_CELL,
        topology=Topology(buses=[], generators=gens, lines=[]),
        zone_of=zone_of,
        zone_results=zres,
        **kw,
    )


def test_buses_or_gens_outside_zones_are_skipped():
    price, _ = _build(
        [_gen(1), _gen(2, bus=9)],
        {1: 0, 2: 5},
        {0: _zr(FormulaKind.SINGLE_UNIT.value, [1])},
    )
    assert [r.bus_uid for r in price] == [1]


def test_negative_lmp_storage_marginal_kept_by_default():
    price, em = _build(
        [_gen(1, mc=0.0, kind="hydro")],
        {1: 0},
        {0: _zr(FormulaKind.HYDRO_MARGINAL.value, [1], lam=-5.0)},
    )
    assert price[0].formula_kind == FormulaKind.HYDRO_MARGINAL.value
    assert price[0].recomputed_value == pytest.approx(-5.0)
    assert em[0].recomputed_value == 0.0
    assert em[0].negative_lmp_kind == "storage_marginal"
    assert em[0].to_dict("emission")["negative_lmp_kind"] == "storage_marginal"


def test_negative_lmp_storage_marginal_uses_bus_lmp_by_default():
    price, _ = _build(
        [_gen(1, mc=0.0, kind="battery")],
        {1: 0},
        {0: _zr(FormulaKind.SINGLE_UNIT.value, [1], lam=-5.0)},
        lmp_by_bus={1: -7.5},
    )
    assert price[0].formula_kind == FormulaKind.SINGLE_UNIT.value
    assert price[0].recomputed_value == pytest.approx(-7.5)


def test_negative_lmp_storage_marginal_is_clamped_on_request():
    price, em = _build(
        [_gen(1, mc=0.0, kind="hydro")],
        {1: 0},
        {0: _zr(FormulaKind.HYDRO_MARGINAL.value, [1], lam=-5.0)},
        clamp_negative_lmp=True,
    )
    assert price[0].formula_kind == FormulaKind.HYDRO_MARGINAL.value
    assert price[0].recomputed_value == 0.0
    assert em[0].recomputed_value == 0.0
    assert em[0].negative_lmp_kind == "storage_clamped"


def test_negative_lmp_without_storage_has_no_marginal():
    price, em = _build(
        [_gen(1)],
        {1: 0},
        {0: _zr(FormulaKind.SINGLE_UNIT.value, [1], lam=-5.0)},
    )
    assert price[0].formula_kind == FormulaKind.NO_MARGINAL_NEG_LMP.value
    assert price[0].marginal_gen_uids == []
    # Default: the negative price is kept; the constant carries it so
    # ``recompute_lmp`` (no marginal uids -> constant) reproduces it.
    assert price[0].recomputed_value == pytest.approx(-5.0)
    assert price[0].formula_constant == pytest.approx(-5.0)
    assert "no marginal unit" in price[0].formula_explanation
    assert em[0].recomputed_value == 0.0
    assert em[0].negative_lmp_kind == "no_marginal"
    # negative LMP with no marginal uid at all, bus dual available
    price, _ = _build(
        [],
        {1: 0},
        {0: _zr(FormulaKind.UNATTRIBUTED.value, [], lam=-5)},
        lmp_by_bus={1: -6.0},
    )
    assert price[0].formula_kind == FormulaKind.NO_MARGINAL_NEG_LMP.value
    assert price[0].recomputed_value == pytest.approx(-6.0)


def test_negative_lmp_without_storage_clamped_on_request():
    price, em = _build(
        [_gen(1)],
        {1: 0},
        {0: _zr(FormulaKind.SINGLE_UNIT.value, [1], lam=-5.0)},
        lmp_by_bus={1: -6.0},
        clamp_negative_lmp=True,
    )
    assert price[0].formula_kind == FormulaKind.NO_MARGINAL_NEG_LMP.value
    assert price[0].recomputed_value == 0.0
    assert price[0].formula_constant == 0.0
    assert em[0].recomputed_value == 0.0
    assert em[0].negative_lmp_kind == "no_marginal"


def test_negative_zone_lmp_bus_at_demand_fail_keeps_dfc():
    # Multi-bus zone: zone lambda is negative but this bus sits at the
    # rationing price -> demand_fail override wins, not the negative.
    price, _ = _build(
        [_gen(1)],
        {1: 0},
        {0: _zr(FormulaKind.SINGLE_UNIT.value, [1], lam=-5.0)},
        lmp_by_bus={1: 1000.0},
        demand_fail_cost=1000.0,
    )
    assert price[0].formula_kind == FormulaKind.DEMAND_FAIL.value
    assert price[0].recomputed_value == pytest.approx(1000.0)


# ---------------------------------------------------------------------------
# ``neg_lmp_emissions="zero"``: negative energy LMP = surplus / spilled
# renewable at the margin -> ε = 0 for every regime, clamp on or off.
# Default ``"walk_up"`` keeps the normal attribution.  The zone also holds an idle thermal
# with headroom, so a consequential walk-up WOULD find a backfill unit.
# ---------------------------------------------------------------------------


def _neg_case(marginal_kind: str, formula: str):
    gens = [
        _gen(1, mc=0.0, kind=marginal_kind),
        _gen(2, mc=50.0, kind="thermal"),
    ]
    return gens, {0: _zr(formula, [1], lam=-5.0)}


@pytest.mark.parametrize("clamp", [False, True])
@pytest.mark.parametrize(
    ("marginal_kind", "formula", "label"),
    [
        ("battery", FormulaKind.SINGLE_UNIT.value, "storage"),
        ("hydro", FormulaKind.HYDRO_MARGINAL.value, "storage"),
        ("thermal", FormulaKind.SINGLE_UNIT.value, "no_marginal"),
    ],
)
def test_negative_lmp_emission_is_zero_in_every_regime(
    marginal_kind, formula, label, clamp
):
    gens, zres = _neg_case(marginal_kind, formula)
    price, em = _build(
        gens,
        {1: 0},
        zres,
        dispatch_by_uid={1: 50.0, 2: 0.0},
        clamp_negative_lmp=clamp,
        neg_lmp_emissions="zero",
    )
    expected_kind = (
        "no_marginal"
        if label == "no_marginal"
        else ("storage_clamped" if clamp else "storage_marginal")
    )
    row = em[0]
    assert row.negative_lmp_kind == expected_kind
    assert row.emission_zero_reason == "neg_lmp_renewable_spill"
    assert row.recomputed_value == 0.0
    assert row.consequential_co2eq == 0.0
    assert row.consequential_gen_uid is None
    assert row.marginal_gen_uids == []
    assert row.formula_constant == 0.0
    assert "renewable spill" in row.formula_explanation
    d = row.to_dict("emission")
    assert d["effective_emission_intensity_t_per_mwh"] == 0.0
    assert d["consequential_co2eq_t_per_mwh"] == 0.0
    assert d["emission_zero_reason"] == "neg_lmp_renewable_spill"
    # The price keeps the negative value unless clamped.
    assert price[0].recomputed_value == pytest.approx(0.0 if clamp else -5.0)


@pytest.mark.parametrize("clamp", [False, True])
def test_negative_lmp_storage_walks_up_by_default(clamp):
    gens, zres = _neg_case("hydro", FormulaKind.HYDRO_MARGINAL.value)
    price, em = _build(
        gens,
        {1: 0},
        zres,
        dispatch_by_uid={1: 50.0, 2: 0.0},
        clamp_negative_lmp=clamp,
    )
    row = em[0]
    assert row.emission_zero_reason == ""
    assert row.marginal_gen_uids == [1]
    assert row.recomputed_value == 0.0  # hydro direct ε is 0
    assert row.consequential_gen_uid == 2
    assert row.consequential_co2eq == pytest.approx(0.4)
    d = row.to_dict("emission")
    assert d["effective_emission_intensity_t_per_mwh"] == pytest.approx(0.4)
    assert price[0].recomputed_value == pytest.approx(0.0 if clamp else -5.0)


def test_negative_lmp_battery_direct_emission_kept_by_default():
    gens, zres = _neg_case("battery", FormulaKind.SINGLE_UNIT.value)
    _, em = _build(gens, {1: 0}, zres, dispatch_by_uid={1: 50.0, 2: 0.0})
    assert em[0].negative_lmp_kind == "storage_marginal"
    assert em[0].recomputed_value == pytest.approx(0.4)
    assert em[0].emission_zero_reason == ""


def test_negative_lmp_no_marginal_walk_up_unchanged():
    gens, zres = _neg_case("thermal", FormulaKind.SINGLE_UNIT.value)
    _, em = _build(gens, {1: 0}, zres, dispatch_by_uid={1: 50.0, 2: 0.0})
    assert em[0].negative_lmp_kind == "no_marginal"
    assert em[0].recomputed_value == 0.0
    assert em[0].marginal_gen_uids == []
    assert em[0].emission_zero_reason == ""


def test_invalid_neg_lmp_emissions_mode_rejected():
    with pytest.raises(ValueError, match="neg_lmp_emissions"):
        _build(
            [_gen(1)],
            {1: 0},
            {0: _zr(FormulaKind.SINGLE_UNIT.value, [1])},
            neg_lmp_emissions="bogus",
        )


def test_positive_lmp_storage_keeps_consequential_walkup():
    # Control: same zone, positive LMP -> walk-up still finds gen 2.
    gens = [_gen(1, mc=0.0, kind="battery"), _gen(2, mc=50.0)]
    _, em = _build(
        gens,
        {1: 0},
        {0: _zr(FormulaKind.HYDRO_MARGINAL.value, [1], lam=5.0)},
        dispatch_by_uid={1: 50.0, 2: 0.0},
    )
    assert em[0].emission_zero_reason == ""
    assert em[0].consequential_co2eq == pytest.approx(0.4)
    assert em[0].to_dict("emission")["effective_emission_intensity_t_per_mwh"] == (
        pytest.approx(0.4)
    )


def test_negative_lmp_emission_zero_in_consumer_outputs(tmp_path):
    from gtopt_marginal_units._io import write_dataset  # noqa: PLC0415
    from gtopt_marginal_units.consumer import MarginalUnitDataset  # noqa: PLC0415

    gens, zres = _neg_case("battery", FormulaKind.SINGLE_UNIT.value)
    price, em = _build(
        gens,
        {1: 0},
        zres,
        dispatch_by_uid={1: 50.0, 2: 0.0},
        neg_lmp_emissions="zero",
    )
    per_bus = pd.DataFrame(
        [
            {
                "scenario": 1,
                "stage": 1,
                "block": 1,
                "bus_uid": 1,
                "zone_lmp": -5.0,
            }
        ]
    )
    write_dataset(
        tmp_path,
        per_bus=per_bus,
        per_zone=pd.DataFrame(),
        merit_ladder=[],
        price_recipe=price,
        emission_recipe=em,
        extras={"carbon_price_usd_per_ton": 50.0},
    )
    ds = MarginalUnitDataset(tmp_path)
    assert ds.bus_emission_intensity()["emission_intensity_t_per_mwh"].tolist() == [0.0]
    # Even an alternative emission catalogue that gives the storage a
    # rate cannot re-attribute emissions to the negative-LMP cell.
    alt = ds.recompute_emission({1: 0.9, 2: 0.9})
    assert alt["emission_intensity_recomputed"].tolist() == [0.0]
    both = ds.bus_lmp_and_emission()
    assert both["carbon_adder_usd_per_mwh"].tolist() == [0.0]
    assert both["lmp_with_carbon"].tolist() == [pytest.approx(-5.0)]
    lmp = ds.recompute_lmp({1: 0.0, 2: 50.0})
    assert lmp["carbon_adder_usd_per_mwh"].tolist() == [0.0]


def test_empty_island_zero_price():
    price, em = _build([], {1: 0}, {0: _zr(FormulaKind.EMPTY_ISLAND.value, [], 0.0)})
    assert price[0].recomputed_value == 0.0 and em[0].recomputed_value == 0.0


def test_bus_lmp_near_demand_fail_cost_overrides_kind():
    price, _ = _build(
        [_gen(1)],
        {1: 0},
        {0: _zr(FormulaKind.SINGLE_UNIT.value, [1])},
        lmp_by_bus={1: 1010.0},
        demand_fail_cost={1: 1000.0},
    )
    assert price[0].formula_kind == FormulaKind.DEMAND_FAIL.value
    assert price[0].recomputed_value == pytest.approx(1010.0)
    assert price[0].formula_constant == pytest.approx(1010.0)


def test_unattributed_recovers_bus_lmp():
    price, _ = _build(
        [],
        {1: 0},
        {0: _zr(FormulaKind.UNATTRIBUTED.value, [])},
        lmp_by_bus={1: 33.0},
    )
    assert price[0].recomputed_value == pytest.approx(33.0)


def test_unknown_marginal_uid_with_bus_lmp():
    price, em = _build(
        [_gen(1)],
        {1: 0},
        {0: _zr(FormulaKind.SINGLE_UNIT.value, [77])},
        lmp_by_bus={1: 20.0},
    )
    assert price[0].recomputed_value == pytest.approx(20.0)
    assert math.isnan(price[0].marginal_data[0])
    assert em[0].recomputed_value == 0.0


def test_cross_island_marginal_without_reference_lmp():
    price, em = _build(
        [_gen(1, bus=2), _gen(3, bus=1)],
        {1: 0, 2: 1},
        {
            0: _zr(FormulaKind.SINGLE_UNIT.value, [1], zone=0),
            1: _zr(FormulaKind.SINGLE_UNIT.value, [1], zone=1),
        },
        lmp_by_bus={1: 20.0, 2: 0.0},
    )
    row = next(r for r in em if r.bus_uid == 1)
    assert row.loss_factor_status == "cross_island"
    assert row.loss_factor_raw == 1.0
    assert price


def test_formula_explanations_forced_pmin():
    kind = FormulaKind.FORCED_PMIN_MARGINAL.value
    assert "forced-pmin g[4]" in _explain_lmp(kind, [4])
    assert "forced-pmin g4" in _explain_em(kind, [4])
    assert _formula_data(kind, [], {}) == ([], [], [])
