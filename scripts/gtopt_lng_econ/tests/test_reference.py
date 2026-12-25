# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The scipy reference reproduces every hand solution of the matrix."""

from __future__ import annotations

import copy

import pytest

import gtopt_lng_econ.cells as cells_mod
from gtopt_lng_econ.cells import NO_SURPLUS, all_cells, cell, with_mode
from gtopt_lng_econ.checks import (
    chain_recovery,
    degeneracy,
    lmp_floor,
    no_surplus_violations,
    outlet_bound,
    violations,
)
from gtopt_lng_econ.lp_ref import dual_intervals, solve
from gtopt_lng_econ.model import Case, Gen, Link, Terminal

from .conftest import close, get

CELLS = all_cells()


@pytest.mark.parametrize("c", CELLS, ids=[c.name for c in CELLS])
def test_hand_solution(c) -> None:
    """scipy HiGHS = the hand numbers of the README."""
    res = solve(c.case)
    for key, want in c.expect.items():
        assert close(get(res, key), want), (key, get(res, key), want)


@pytest.mark.parametrize("c", CELLS, ids=[c.name for c in CELLS])
def test_plausible(c) -> None:
    """Every feasible cell and variant passes the economic rules."""
    for case in [c.case, *c.variants.values()]:
        res = solve(case)
        if res.status == "optimal":
            assert not violations(case, res), case.name


def test_names_unique() -> None:
    """Cell names are unique and prefixed."""
    names = [c.name for c in CELLS]
    assert len(names) == len(set(names))
    assert all(n.startswith("lng_econ_") for n in names)


def test_lng_marginal_prices_at_cargo_cost() -> None:
    """LMP = VOM + HR × cargo price when the cargo is the marginal decision."""
    for name, price in (
        ("lng_econ_spot_marginal", 214.0),
        ("lng_econ_surplus_terminal", 214.0),
        ("lng_econ_gas_uncongested", 214.0),
    ):
        res = solve(cell(name).case)
        assert max(res.lmp["b1"]) == pytest.approx(3.0 + 0.3 * price)


def test_sunk_contract_does_not_set_price() -> None:
    """Scarce gas: value above the contract price; surplus: below it."""
    short = solve(cell("lng_econ_short_diesel").case)
    assert short.value["gnl"][1] > 214.0
    long_ = solve(cell("lng_econ_surplus_noterminal").case)
    assert long_.value["gnl"][0] == pytest.approx(0.0)


def test_renewables_only_displaced_under_hard_room() -> None:
    """Solar is curtailed only by the hard room bound."""
    hard = solve(cell("lng_econ_room_hard").case)
    assert hard.gen["solar"][0] < 300.0 - 1.0
    for name in ("lng_econ_room_reroute", "lng_econ_room_flare"):
        res = solve(cell(name).case)
        assert res.gen["solar"] == pytest.approx([300.0] * 3)
    noroom = solve(cell("lng_econ_surplus_noterminal").case)
    assert noroom.gen["solar"] == pytest.approx([100.0] * 3)


def test_outlet_bounds() -> None:
    """Room dual = −outlet cost; LMP floors per mode for a VOM-0 unit."""
    for name, room in (
        ("lng_econ_room_hard", -10.0),
        ("lng_econ_room_flare", -1.1),
    ):
        assert solve(cell(name).case).room["gnl"][1] == pytest.approx(room)
    # Net-back reroute (diversion_value ≥ diversion_cost): no negative
    # floor, the rerouted cargo is a sale, not a disposal cost.
    rer = cell("lng_econ_loss_reroute").case
    assert lmp_floor(rer) == pytest.approx(0.0)
    assert lmp_floor(cell("lng_econ_loss_flare").case) == pytest.approx(-0.33)
    assert min(solve(rer).lmp["lng"]) >= -1e-6


def test_flare_emissions_unpriced() -> None:
    """A CO₂ price on the plants leaves the flare objective unchanged."""
    a = solve(cell("lng_econ_room_flare").case)
    b = solve(cell("lng_econ_room_flare_co2").case)
    assert a.objective == pytest.approx(b.objective)


def test_chain_recovery() -> None:
    """Marginal spot cargo: zero rent; scarce gas: positive rent."""
    c = cell("lng_econ_spot_marginal")
    rec = chain_recovery(c.case, solve(c.case))["gnl"]
    assert rec["rent"] == pytest.approx(0.0, abs=1.0)
    c = cell("lng_econ_short_diesel")
    rec = chain_recovery(c.case, solve(c.case))["gnl"]
    assert rec["rent"] == pytest.approx(3541333.33, rel=1e-6)


def test_degeneracy_probe() -> None:
    """Timing degenerate in hard / flare; ecost breaks it, BOG partly.

    The boil-off is handled at the flare O&M (1.1 USD/m³): cheaper than
    burning against solar (10 USD/m³), so the hard + BOG trajectory stays
    unique (latest burn), but equal to the flare, so flare + BOG is
    degenerate again; a handling cost above the outlet cost makes the
    gas leave early.
    """
    for mode in ("hard", "flare"):
        c = cell(f"lng_econ_degenerate_{mode}")
        assert degeneracy(c.case)["gnl"] > 1000.0
        assert degeneracy(c.variants["ecost"])["gnl"] < 1.0
    hard = cell("lng_econ_degenerate_hard")
    assert degeneracy(hard.variants["bog"])["gnl"] < 1.0
    flare = cell("lng_econ_degenerate_flare")
    assert degeneracy(flare.variants["bog"])["gnl"] > 1000.0
    dear = copy.deepcopy(flare.variants["bog"])
    dear.terminals[0].boil_off_cost = 5.0
    assert degeneracy(dear)["gnl"] < 1.0
    assert solve(dear).flare["gnl"][0] > 100.0  # flared in week 1
    c = cell("lng_econ_degenerate_reroute")
    assert degeneracy(c.case)["gnl"] < 1.0
    twin = cell("lng_econ_hydro_twin")
    assert degeneracy(twin.case)["gnl"] == pytest.approx(
        degeneracy(twin.variants["reservoir"])["gnl"]
    )


def test_degeneracy_infeasible_probe_empty() -> None:
    """The probe returns nothing on an infeasible case."""
    assert degeneracy(cell("lng_econ_room_hard_infeasible").case) == {}


def test_violation_detection() -> None:
    """Each rule fires on a doctored solution."""
    c = cell("lng_econ_room_flare")
    res = solve(c.case)
    res.costs["gen:ccgt"] = -5.0
    res.lmp["b1"][0] = -5.0
    res.value["gnl"][0] = -50.0
    res.room["gnl"][1] = 3.0
    res.flare["gnl"][1] = 10.0
    res.release["gnl"] = [0.0, 0.5, 0.0]
    bad = " ".join(violations(c.case, res))
    for word in ("negative objective", "below the floor", "below −outlet", "room dual"):
        assert word in bad
    assert "releases a cargo" in bad
    assert violations(c.case, solve(cell("lng_econ_room_hard_infeasible").case))


def test_violation_marginal_cost_and_spot() -> None:
    """Withheld / loss-making unit, spot and release KKT, gas prices."""
    c = cell("lng_econ_spot_marginal")
    res = solve(c.case)
    res.lmp["b1"] = [100.0, 10.0, 67.2]
    res.spot["gnl"] = [1.0, 1.0, 1.0]
    res.value["gnl"][2] = 100.0
    bad = " ".join(violations(c.case, res))
    assert "withheld" in bad and "runs at a loss" in bad and "spot" in bad
    c = cell("lng_econ_room_reroute")
    res = solve(c.case)
    # The whole cargo is sold at the net-back (197.95 USD/m³); a landed
    # value above it contradicts the release.
    assert res.release["gnl"][1] == pytest.approx(1.0)
    res.value["gnl"][1] = 300.0
    assert "release" in " ".join(violations(c.case, res))
    res.flare["gnl"] = [5.0, 0.0, 0.0]
    assert "flares in reroute" in " ".join(violations(c.case, res))
    c = cell("lng_econ_gas_uncongested")
    res = solve(c.case)
    res.gas_price["PLANT"] = [400.0, -1.0, 356.0]
    res.gas_price["TERM"][2] = 300.0
    bad = " ".join(violations(c.case, res))
    assert "uncongested" in bad and "negative gas price" in bad
    assert "tank value / regas" in bad


def test_flare_interior_rule() -> None:
    """An interior flare needs value = −flare cost."""
    c = cell("lng_econ_room_flare")
    res = solve(c.case)
    res.value["gnl"][0] = -0.5
    assert "flare[0] interior" in " ".join(violations(c.case, res))


def test_pipe_reverse_rule() -> None:
    """Flow towards the cheaper node is flagged."""
    c = cell("lng_econ_gas_congested")
    res = solve(c.case)
    res.gas_price["PLANT"] = [100.0, 100.0, 100.0]
    assert "cheaper node" in " ".join(violations(c.case, res))


def test_outlet_bound_variants() -> None:
    """Resale (negative net cost) and holding cost shift the bound."""
    t = Terminal("t", 10, 0, [0], links=[Link("g", 0.5)], surplus_mode="reroute")
    case = Case("x", [[1.0]], 1.0, [Gen("g", 1, 2.0)], terminals=[t])
    assert outlet_bound(case, t) == pytest.approx(3.21)
    t.diversion_value = 10.0
    assert outlet_bound(case, t) == pytest.approx(4.0)
    t.ecost = 1.0
    t.surplus_mode = "hard"
    assert outlet_bound(case, t) == pytest.approx(4.0 + 1.0)


def test_case_helpers() -> None:
    """Broadcast and lookup errors."""
    case = cell("lng_econ_room_hard").case
    with pytest.raises(ValueError):
        case.per_block([1.0])
    with pytest.raises(KeyError):
        case.gen("nope")
    with pytest.raises(KeyError):
        cell("nope")


@pytest.mark.parametrize("name", NO_SURPLUS)
def test_no_surplus_prices_free_of_outlet_costs(name: str) -> None:
    """No surplus: the flare changes nothing (1.1 never priced).

    A net-back reroute is a sale option, not a surplus outlet: it may
    lower the cost (a cargo worth less than the net-back is sold), never
    raise it, and never creates a violation.
    """
    base_case = cell(name).case
    base = solve(base_case)
    assert not no_surplus_violations(base_case, base)
    for mode in ("flare", "reroute"):
        case = with_mode(base_case, mode)
        res = solve(case)
        if mode == "reroute" and cells_mod.REROUTE_NETBACK is not None:
            assert res.objective <= base.objective * (1 + 1e-9)
            assert min(min(v) for v in res.lmp.values()) >= -1e-6
            assert not violations(case, res)
            continue
        assert res.objective == pytest.approx(base.objective, rel=1e-9)
        assert close(res.lmp["b1"], base.lmp["b1"])
        assert not no_surplus_violations(case, res)
        assert not violations(case, res)


def test_no_surplus_detection() -> None:
    """A doctored room dual / value / LMP signature is reported."""
    case = with_mode(cell("lng_econ_spot_marginal").case, "flare")
    res = solve(case)
    res.room["gnl"][1] = -1.1
    res.value["gnl"][0] = -1.1
    res.lmp["b1"][2] = 3.0 - 0.3 * 1.1
    bad = " ".join(no_surplus_violations(case, res))
    assert "room dual" in bad and "value" in bad and "outlet cost" in bad
    flare = cell("lng_econ_room_flare")
    assert not no_surplus_violations(flare.case, solve(flare.case))


def test_reroute_netback_switch(monkeypatch: pytest.MonkeyPatch) -> None:
    """The redesign switch: every reroute carries the net-back, LMP ≥ 0."""
    monkeypatch.setattr(cells_mod, "REROUTE_NETBACK", cells_mod.NETBACK)
    cells = cells_mod.all_cells()
    names = {c.name for c in cells}
    assert not names & set(cells_mod.PURE_COST_REROUTE)
    seen = 0
    for c in cells:
        for case in [c.case, *c.variants.values()]:
            if not cells_mod.is_reroute(case):
                continue
            seen += 1
            assert all(t.diversion_value > 0 for t in case.terminals)
            res = solve(case)
            assert min(min(v) for v in res.lmp.values()) >= -1e-6, case.name
            assert not violations(case, res), case.name
        if cells_mod.is_reroute(c.case) and c.name != "lng_econ_resale":
            # Hand numbers written for NETBACK are checked by
            # test_hand_solution.
            assert "objective" in c.expect, c.name
    assert seen >= 8
    noroom = cells_mod.with_mode(
        cells_mod.cell("lng_econ_spot_marginal").case, "reroute"
    )
    assert noroom.terminals[0].diversion_value == cells_mod.NETBACK


def test_terminal_value_forward_variants() -> None:
    """The terminal value follows the forward price, not the sunk cargo."""
    c = cell("lng_econ_surplus_terminal")
    f8 = solve(c.variants["forward8"])
    assert f8.objective == pytest.approx(6530496.0)
    assert f8.lmp["b1"] == pytest.approx([40.0, 54.36, 40.0])
    f5 = solve(c.variants["forward5"])
    assert f5.objective == pytest.approx(5389440.0)
    assert f5.lmp["b1"] == pytest.approx([35.1, 40.0, 35.1])
    assert f5.gen["ccgt"] == pytest.approx([200.0, 400.0, 200.0])


def test_chain_recovery_resale_and_sales() -> None:
    """Resale net-back and gas-network sales enter the chain rent."""
    c = cell("lng_econ_resale")
    rec = chain_recovery(c.case, solve(c.case))["gnl"]
    assert rec["resale"] == pytest.approx(9409665.6, rel=1e-9)
    assert rec["rent"] == pytest.approx(-288900.0, abs=1e-3)
    g = cell("lng_econ_gas_uncongested")
    rec = chain_recovery(g.case, solve(g.case))["gnl"]
    assert rec["gas_sales"] == pytest.approx(rec["cargo"])
    f = cell("lng_econ_room_flare")
    assert chain_recovery(f.case, solve(f.case))["gnl"]["flare"] == pytest.approx(
        16500.0
    )


# ── dual intervals at degenerate optima ──────────────────────────────────


#: Weekly boil-off retention, 0.365 p.u./yr over 168 h.
K_WEEK = 1 - 0.365 / 8760 * 168


def _near(span: tuple[float, float], lo: float, hi: float) -> bool:
    return close([span[0], span[1]], [lo, hi])


def test_dual_interval_two_terminals() -> None:
    """Week 2: ccgt2 at its 400 MW cap with gnl1 empty.

    Monolithic: an extra MWh shifts gnl1 gas from week 1 to week 2 (BOG
    k = 0.993) and ccgt2 replaces it in week 1: LMP ∈ [83, 3 + 80 / k =
    83.564] USD/MWh, value ∈ [266.67, 268.55] USD/m³.  Phase-local (gnl1 empty
    at the start of week 2): the extra MWh comes from diesel, LMP ∈ [83,
    200] USD/MWh and the value has no upper bound (no gas to take back).
    """
    case = cell("lng_econ_two_terminals").case
    mono = dual_intervals(case)
    assert _near(mono["lmp"]["b1"][1], 83.0, 3.0 + 80.0 / K_WEEK)
    assert _near(mono["value"]["gnl1"][1], 266.6667, 268.5465)
    local = dual_intervals(case, solve(case).volume)
    assert _near(local["lmp"]["b1"][1], 83.0, 200.0)
    lo, hi = local["value"]["gnl1"][1]
    assert close(lo, 266.6667) and hi == float("inf")
    assert _near(local["lmp"]["b1"][0], 83.0, 83.0)


def test_dual_interval_kinks() -> None:
    """short_diesel week 3 and voll_late_ship week 2: tank empty, value
    between the next use and the BOG-stretched previous one."""
    sd = dual_intervals(cell("lng_econ_short_diesel").case)
    assert _near(sd["value"]["gnl"][2], 123.3333, 656.6667)
    assert _near(sd["lmp"]["b1"][1], 200.0, 200.0)
    vl = dual_intervals(cell("lng_econ_voll_late_ship").case)
    assert _near(vl["value"]["gnl"][1], 3323.3333, 3323.3333 / K_WEEK)
    assert not dual_intervals(cell("lng_econ_room_hard_infeasible").case)
    # a terminal absent from the states (written as a reservoir) is free
    twin = cell("lng_econ_hydro_twin").case
    assert dual_intervals(twin, {})["lmp"] == dual_intervals(twin)["lmp"]


def test_gas_price_floor_is_the_flare_cost() -> None:
    """Surplus gas may cost its flare O&M, never less."""
    c = cell("lng_econ_room_flare")
    res = solve(c.case)
    t = c.case.terminals[0]
    at_floor = -t.flare_cost() / t.regas_factor
    res.gas_price["gnl_gas"] = [at_floor] * len(c.case.durations)
    assert "negative gas price" not in " ".join(violations(c.case, res))
    res.gas_price["gnl_gas"][0] = at_floor * 1.5
    assert "negative gas price" in " ".join(violations(c.case, res))
