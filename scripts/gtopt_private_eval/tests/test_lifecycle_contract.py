# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Lifecycle costs, the ``cl`` supply contract and the tax / debt wiring
through ``evaluate`` (hand-checked on the ``gen_case`` fixture).

``gen_case``: one year of two 4380-h blocks, prices 30 / 10 $/MWh, load
100 / 50 MW (mean 75), project ``g`` runs 50 MW in both blocks
(438,000 MWh/yr).
"""

from __future__ import annotations

import csv
import json
from pathlib import Path
from typing import Any, Callable

import pytest

from gtopt_private_eval.case_data import ProjectData, load_system
from gtopt_private_eval.defaults import DEFAULTS
from gtopt_private_eval.evaluate import (
    _cash,
    capex_parts,
    debt_config,
    evaluate,
    lifecycle,
    tax_config,
)
from gtopt_private_eval.finance import build_cash_flows
from gtopt_private_eval.main import main
from gtopt_private_eval.markets import EvalContext, get_market
from gtopt_private_eval.params import Params, deep_merge
from gtopt_private_eval.streams import evaluate_streams

from .conftest import golden

H = 4380.0
ENERGY = 50 * 8760.0


def _ctx(gen_case: Callable[..., Path], **over: Any) -> tuple[EvalContext, ProjectData]:
    sysd = load_system(gen_case())
    proj = sysd.projects[0]
    ctx = EvalContext(sysd=sysd, params=Params(deep_merge(DEFAULTS, over)))
    ctx.tech[proj.name] = "ocgt"
    ctx.life[proj.name] = 10
    ctx.wacc[proj.name] = 0.08
    ctx.capex[proj.name] = 50e6
    return ctx, proj


# ── lifecycle ───────────────────────────────────────────────────────


def test_lifecycle_off_by_default(gen_case: Callable[..., Path]) -> None:
    ctx, proj = _ctx(gen_case)
    life = lifecycle(ctx, proj, 50e6)
    assert life.capacity is None and not life.investments
    cash = _cash(ctx, proj, 50e6, {"energy": 100.0}, {})
    assert cash.tax is None and cash.debt is None
    assert all(not r.investment for r in cash.years)


def test_overhaul_and_decommissioning(gen_case: Callable[..., Path]) -> None:
    ctx, proj = _ctx(
        gen_case,
        finance={"overhauls": {"5": 0.1}, "decommissioning_pct_capex": 0.04},
    )
    life = lifecycle(ctx, proj, 50e6)
    assert life.investments == {
        "overhaul": {5: 5e6},
        "decommissioning": {10: 2e6},
    }
    cash = _cash(ctx, proj, 50e6, {"energy": 10e6}, {})
    assert cash.flows[5] == pytest.approx(5e6) and cash.flows[10] == 8e6
    # book depreciation 5 M$/yr + the overhaul over the 5 years left
    assert cash.years[5].depreciation == pytest.approx(5e6 + 1e6)
    assert cash.totals("investment") == {"overhaul": 5e6, "decommissioning": 2e6}
    # a technology / project block merges over finance
    ctx2, proj2 = _ctx(
        gen_case,
        finance={"overhauls": {"5": 0.1}},
        projects={"g": {"overhauls": {"8": 0.05}}},
    )
    assert lifecycle(ctx2, proj2, 1e6).investments == {"overhaul": {5: 1e5, 8: 5e4}}
    ctx3, proj3 = _ctx(gen_case, finance={"overhauls": {"11": 0.1}})
    with pytest.raises(ValueError, match="outside"):
        lifecycle(ctx3, proj3, 1e6)


def test_degradation_without_augmentation(gen_case: Callable[..., Path]) -> None:
    ctx, proj = _ctx(
        gen_case, finance={"degradation": {"enabled": True, "fade_pct_year": 0.1}}
    )
    life = lifecycle(ctx, proj, 50e6)
    assert life.capacity == pytest.approx([0.9**y for y in range(10)])
    assert not life.investments
    cash = _cash(
        ctx,
        proj,
        50e6,
        {"energy": 100.0, "contract_energy": 50.0},
        {"variable": 10.0, "fixed_om": 5.0},
    )
    y3 = cash.years[2]
    assert y3.revenues == pytest.approx({"energy": 81.0, "contract_energy": 50.0})
    assert y3.costs == pytest.approx({"variable": 8.1, "fixed_om": 5.0})
    assert y3.energy_mwh == pytest.approx(ENERGY * 0.81)
    # only the listed components fade
    ctx2, proj2 = _ctx(
        gen_case,
        finance={
            "degradation": {
                "enabled": True,
                "fade_pct_year": 0.1,
                "components": ["energy"],
            }
        },
    )
    c2 = _cash(ctx2, proj2, 50e6, {"energy": [100.0, 100.0]}, {"variable": 10.0})
    assert c2.years[1].revenues["energy"] == pytest.approx(90.0)
    assert c2.years[1].costs["variable"] == 10.0


def test_degradation_top_up_and_schedule(gen_case: Callable[..., Path]) -> None:
    deg = {
        "enabled": True,
        "fade_pct_year": 0.1,
        "augmentation": "top_up",
        "top_up_threshold": 0.85,
        "top_up_to": 1.0,
        "cost_factor": 0.5,
    }
    ctx, proj = _ctx(gen_case, finance={"degradation": deg})
    life = lifecycle(ctx, proj, 50e6)
    # 1 -> 0.9 -> (0.81 < 0.85: +0.19 at the end of year 2) 1.0 -> 0.9 ...
    assert life.capacity == pytest.approx([1.0, 0.9] * 5)
    aug = life.investments["augmentation"]
    assert sorted(aug) == [2, 4, 6, 8]  # never in the last year
    assert aug[2] == pytest.approx(0.19 * 50e6 * 0.5)
    sched = {**deg, "augmentation": "schedule", "schedule": {"3": 0.25}}
    ctx2, proj2 = _ctx(gen_case, finance={"degradation": sched})
    life2 = lifecycle(ctx2, proj2, 50e6)
    assert life2.capacity[3] == pytest.approx(0.729 + 0.25)
    assert life2.investments["augmentation"] == {3: pytest.approx(0.25 * 25e6)}
    ctx3, proj3 = _ctx(
        gen_case, finance={"degradation": {**deg, "augmentation": "magic"}}
    )
    with pytest.raises(ValueError, match="augmentation"):
        lifecycle(ctx3, proj3, 50e6)


def test_battery_augmentation_prices_the_energy_part(
    gen_case: Callable[..., Path],
) -> None:
    ctx, _proj = _ctx(
        gen_case,
        projects={
            "b": {"overnight_capcost": 200000.0, "power_overnight_capcost": 100000.0}
        },
        finance={
            "degradation": {
                "enabled": True,
                "fade_pct_year": 0.5,
                "augmentation": "top_up",
                "top_up_threshold": 0.9,
            }
        },
    )
    bat = ProjectData(
        kind="Battery", name="b", uid=1, bus=1, new_mw=5.0, installed_mw=5.0
    )
    bat.new_mwh = 10.0
    assert capex_parts(ctx.params, bat, 10) == (2e6, 0.5e6)
    ctx.tech["b"], ctx.life["b"] = "bess", 3
    life = lifecycle(ctx, bat, 2.5e6)
    # capex 2.5 M$, energy share 0.8: top-up 0.5 of the MWh = 0.5 x 2 M$
    assert life.investments["augmentation"] == {
        1: pytest.approx(1e6),
        2: pytest.approx(1e6),
    }
    # an existing unit without costs: replacement cost of its technology
    old = ProjectData(
        kind="Battery",
        name="old_bess",
        uid=2,
        bus=1,
        new_mw=5.0,
        installed_mw=5.0,
        new_mwh=20.0,
        existing=True,
    )
    assert capex_parts(ctx.params, old, 15) == (180e3 * 20, 0.0)
    gen = ProjectData(
        kind="Generator",
        name="old_ocgt",
        uid=3,
        bus=1,
        new_mw=10.0,
        installed_mw=10.0,
        existing=True,
    )
    assert capex_parts(ctx.params, gen, 25) == (860e3 * 10, 0.0)


def test_streams_discount_lifecycle_with_the_capital() -> None:
    cash = build_cash_flows(
        capex=100.0,
        life=2,
        wacc=0.1,
        revenues={"energy": 80.0},
        costs={},
        energy_mwh=1.0,
        investments={"overhaul": {1: 10.0}},
    )
    res = evaluate_streams(cash, {"rates": {"energy": 0.2}})
    assert res.streams["capital"]["components"] == ["overhaul"]
    assert res.streams["capital"]["pv"] == pytest.approx(-10 / 1.1)
    assert res.npv == pytest.approx(-100 + 80 / 1.2 + 80 / 1.44 - 10 / 1.1)


# ── tax / debt wiring ───────────────────────────────────────────────


def test_tax_and_debt_config_resolution(gen_case: Callable[..., Path]) -> None:
    ctx, proj = _ctx(gen_case)
    assert tax_config(ctx, proj) is None and debt_config(ctx, proj) is None
    ctx, proj = _ctx(
        gen_case,
        finance={
            "tax": {"enabled": True},
            "debt": {"enabled": True, "target_dscr": 1.3, "cost_of_equity": 0.11},
        },
        technologies={"ocgt": {"tax": {"rate": 0.2}}},
        projects={"g": {"tax": {"losses": "lost", "wacc_after_tax": 0.05}}},
    )
    tax = tax_config(ctx, proj)
    assert tax is not None
    assert (tax.rate, tax.losses, tax.life, tax.wacc) == (0.2, "lost", 10, 0.05)
    debt = debt_config(ctx, proj)
    assert debt is not None and debt.target_dscr == 1.3
    assert debt.cost_of_equity == 0.11 and debt.share == 0.6
    # a technology without a tax life falls back to the economic life
    ctx.tech["g"] = "unlisted"
    tax2 = tax_config(ctx, proj)
    assert tax2 is not None and tax2.life == 10
    ctx.life["g"] = 7
    tax3 = tax_config(ctx, proj)
    assert tax3 is not None and tax3.life == 7
    ctx2, proj2 = _ctx(gen_case, finance={"tax": {"enabled": True, "life": 4}})
    tax4 = tax_config(ctx2, proj2)
    assert tax4 is not None and tax4.life == 4 and tax4.wacc is None


def test_evaluate_reports_after_tax_and_levered(gen_case: Callable[..., Path]) -> None:
    sysd = load_system(gen_case())
    base = {"projects": {"g": {"technology": "ocgt", "economic_life": 20}}}
    plain = evaluate(sysd, Params(deep_merge(DEFAULTS, base)), "cl")
    over = deep_merge(
        base,
        {
            "finance": {
                "tax": {"enabled": True, "depreciation": "accelerated"},
                "debt": {"enabled": True, "share": 0.7, "tenor": 12},
            }
        },
    )
    rep = evaluate(sysd, Params(deep_merge(DEFAULTS, over)), "cl")
    p, p0 = rep.projects[0], plain.projects[0]
    # the pre-tax headline is unchanged by the layers
    assert p.cash.npv == pytest.approx(p0.cash.npv)
    assert p0.cash.tax is None and "after_tax" not in p0.to_dict()
    tax = p.cash.tax
    assert tax is not None and tax.tax_life == 3 and tax.rate == 0.27
    assert tax.wacc == pytest.approx(p.wacc * 0.73)
    debt = p.cash.debt
    assert debt is not None and debt.amount == pytest.approx(0.7 * p.capex)
    assert debt.tenor == 12 and debt.tax is not None
    d = rep.to_dict()
    assert "after-tax view" in d["analysis"] and "levered view" in d["analysis"]
    assert d["projects"][0]["after_tax"]["tax_life"] == 3
    assert d["projects"][0]["levered"]["min_dscr"] == pytest.approx(debt.min_dscr)
    assert plain.to_dict()["analysis"] == (
        "pre-tax (EBIT): no income tax, no tax shield"
    )


# ── cl supply contract ──────────────────────────────────────────────

CL = {
    "capacity_price_usd_kw_month": 10.0,
    "prorate": "none",
    "sufficiency_factors": {"ocgt": 0.8},
    "ppa_withdrawal_share": 0.5,
    "withdrawal_charges_usd_mwh": 3.7,
}


def _contract(**over: Any) -> dict[str, Any]:
    return {
        **CL,
        "supply_contract": {"enabled": True, "energy_price_usd_mwh": 60.0, **over},
    }


def test_contract_flat_hand_checked(gen_case: Callable[..., Path]) -> None:
    ctx, proj = _ctx(gen_case)
    m = get_market("cl", _contract(profile="flat"))
    rev = m.revenues(ctx, proj)
    # 50 % of 438,000 MWh = 219,000 MWh = 25 MW baseload
    assert rev["contract_energy"] == pytest.approx(60.0 * 219_000)
    # bought at CMg in the balance: 25 MW x 4380 h x (30 + 10) $/MWh
    assert rev["contract_withdrawals_cmg"] == pytest.approx(-25 * H * 40.0)
    assert "contract_capacity" not in rev
    # spot injections + contract: 219,000 MWh at 60 $ + the 25 MW surplus
    # sold at CMg (25 x 4380 x 40)
    total = rev["energy"] + rev["contract_energy"] + rev["contract_withdrawals_cmg"]
    assert total == pytest.approx(60.0 * 219_000 + 25 * H * 40.0)
    cost = m.costs(ctx, proj)
    assert cost["withdrawal_charges"] == pytest.approx(3.7 * 219_000)
    det = m.details(ctx, proj)
    assert det["contract_mwh"] == pytest.approx(219_000)
    assert det["contract_peak_mw"] == pytest.approx(25.0)
    assert det["contract_price_usd_mwh"] == 60.0
    assert any("supply contract" in n for n in m.notes())
    # off: the same parameters give no contract lines (old behaviour)
    off = get_market("cl", CL)
    assert not {k for k in off.revenues(ctx, proj) if k.startswith("contract")}
    assert off.costs(ctx, proj)["withdrawal_charges"] == pytest.approx(3.7 * 219_000)
    assert all("supply contract" not in n for n in off.notes())


def test_contract_load_profile_and_capacity(gen_case: Callable[..., Path]) -> None:
    ctx, proj = _ctx(gen_case)
    m = get_market("cl", _contract(capacity_price_usd_kw_month="node"))
    assert m.mean_load(ctx) == pytest.approx(75.0)
    rev = m.revenues(ctx, proj)
    # w = 25 x L / 75: 33.33 MW at 30 $, 16.67 MW at 10 $
    w1, w2 = 25 * 100 / 75, 25 * 50 / 75
    assert rev["contract_energy"] == pytest.approx(60.0 * (w1 + w2) * H)
    assert rev["contract_withdrawals_cmg"] == pytest.approx(-H * (w1 * 30 + w2 * 10))
    # peak withdrawal 25 x 100 / 75 = 33.33 MW; node price both ways
    assert m.contract_peak_mw(ctx, proj) == pytest.approx(w1)
    assert rev["contract_capacity"] == pytest.approx(10.0 * 12_000 * w1)
    assert rev["contract_capacity_withdrawals"] == pytest.approx(-10.0 * 12_000 * w1)
    priced = get_market("cl", _contract(capacity_price_usd_kw_month=12.0))
    assert priced.revenues(ctx, proj)["contract_capacity"] == pytest.approx(
        12.0 * 12_000 * w1
    )
    fixed = get_market("cl", _contract(contract_peak_mw=40.0))
    assert fixed.contract_peak_mw(ctx, proj) == 40.0
    # no load in the case: the load profile is flat
    ctx.sysd.load = {}
    ctx.cache.clear()
    assert m.contract_peak_mw(ctx, proj) == pytest.approx(25.0)
    assert m.revenues(ctx, proj)["contract_withdrawals_cmg"] == pytest.approx(
        -25 * H * 40.0
    )


def test_contract_generation_profile_volumes_term(
    gen_case: Callable[..., Path],
) -> None:
    ctx, proj = _ctx(gen_case)
    gen = get_market("cl", _contract(profile="generation"))
    # pay-as-produced: w = 0.5 x 50 MW; peak = 0.5 x sufficiency 40 MW
    assert gen.revenues(ctx, proj)["contract_withdrawals_cmg"] == pytest.approx(
        -25 * H * 40.0
    )
    assert gen.contract_peak_mw(ctx, proj) == pytest.approx(20.0)
    for over, mwh in (
        ({"volume_mwh_year": 100_000.0}, 100_000.0),
        ({"contract_mw": 10.0}, 87_600.0),
        ({"share": 0.25}, 109_500.0),
    ):
        ctx.cache.clear()
        assert get_market("cl", _contract(**over)).contracted_mwh(
            ctx, proj
        ) == pytest.approx(mwh)
    ctx.cache.clear()
    idx = get_market(
        "cl", _contract(profile="flat", indexation_pct=0.02, years=3)
    ).revenues(ctx, proj)
    base = 60.0 * 219_000
    assert idx["contract_energy"] == pytest.approx(
        [base, base * 1.02, base * 1.0404, 0.0]
    )
    assert idx["contract_withdrawals_cmg"] == pytest.approx(
        [-25 * H * 40.0] * 3 + [0.0]
    )
    whole = get_market("cl", _contract(profile="flat", indexation_pct=0.02))
    assert len(whole.revenues(ctx, proj)["contract_energy"]) == 10
    flat_term = get_market("cl", _contract(profile="flat", years=2))
    assert flat_term.revenues(ctx, proj)["contract_energy"] == pytest.approx(
        [base, base, 0.0]
    )


def test_contract_errors_and_zero_energy(gen_case: Callable[..., Path]) -> None:
    ctx, proj = _ctx(gen_case)
    with pytest.raises(ValueError, match="energy_price_usd_mwh"):
        get_market("cl", _contract(energy_price_usd_mwh=None)).revenues(ctx, proj)
    with pytest.raises(ValueError, match="profile"):
        get_market("cl", _contract(profile="baseload")).revenues(ctx, proj)
    proj.rows = []
    m = get_market("cl", _contract(profile="generation"))
    assert m.withdrawals_at_cmg(ctx, proj) == 0.0
    assert m.contract_peak_mw(ctx, proj) == 0.0
    flat = get_market("cl", _contract(profile="flat"))
    ctx.cache.clear()
    assert flat.contract_peak_mw(ctx, proj) == 0.0
    assert flat.withdrawal_fn(ctx, proj)(None) == 0.0  # type: ignore[arg-type]


def test_contract_scarcity_capped(gen_case: Callable[..., Path]) -> None:
    ctx, proj = _ctx(gen_case)
    m = get_market("cl", {**_contract(profile="flat"), "scarcity_cap": 20.0})
    # block 1 price 30 is capped at 20 for the withdrawals
    assert m.withdrawals_at_cmg(ctx, proj) == pytest.approx(25 * H * (20 + 10))
    off = get_market("cl", {**_contract(profile="flat"), "scarcity_cap": None})
    assert off.withdrawals_at_cmg(ctx, proj) == pytest.approx(25 * H * 40)


def test_contract_guarantee_and_bond(gen_case: Callable[..., Path]) -> None:
    ctx, proj = _ctx(gen_case)
    prm = _contract(profile="flat", volume_mwh_year=876_000.0)
    prm["cen_guarantee"] = {"months": 3, "peak_month_factor": 1.0, "fee_pct": 0.01}
    prm["supply_contract_bond"] = {
        "uf_per_gwh": 600.0,
        "months": 51,
        "uf_usd": 44.0,
        "fee_pct": 0.01,
    }
    m = get_market("cl", prm)
    # q = 100 MW vs net 50 MW: energy deficit 50 x 4380 x 40 / 12 per
    # month; capacity (100 - 40) MW x 10 $/kW-month x 1000
    energy, capacity = 50 * H * 40 / 12, 60 * 10_000.0
    assert m.cen_guarantee_amount(ctx, proj) == pytest.approx(3 * (energy + capacity))
    # monthly stages: the single month holds the whole deficit
    ctx.cache.clear()
    ctx.sysd.stage_month = {1: 1}
    assert m.cen_guarantee_amount(ctx, proj) == pytest.approx(
        50 * H * 40 + 3 * capacity
    )
    # the supply bond follows the contracted volume (876 GWh)
    bond = m.supply_bond(ctx, proj)
    assert isinstance(bond, list)
    assert bond[0] == pytest.approx(600 * 876 * 44 * 0.01)


def test_contract_fuel_adjust(gen_case: Callable[..., Path]) -> None:
    ctx, proj = _ctx(gen_case)

    class Fuel:
        def __init__(self, none: bool = False) -> None:
            self.none = none
            self.seen: list[float] = []

        def energy(self, view: ProjectData, scen: str | None) -> list[float] | None:
            del scen
            self.seen = [r.net for r in view.rows]
            if self.none:
                return None
            base = sum(r.price * r.net * r.hours for r in view.rows)
            return [base * (1 + 0.1 * y) for y in range(3)]

    m = get_market("cl", _contract(profile="flat", years=2))
    rev = m.revenues(ctx, proj)
    fuel = Fuel()
    out = m.fuel_adjust(ctx, proj, rev, fuel)
    assert fuel.seen == [25.0, 25.0]
    w = 25 * H * 40
    assert out["contract_withdrawals_cmg"] == pytest.approx([-w, -1.1 * w, 0.0])
    life = get_market("cl", _contract(profile="flat"))
    assert life.fuel_adjust(ctx, proj, rev, fuel)[
        "contract_withdrawals_cmg"
    ] == pytest.approx([-w, -1.1 * w, -1.2 * w])
    assert m.fuel_adjust(ctx, proj, rev, Fuel(none=True)) is rev
    off = get_market("cl", CL)
    plain = off.revenues(ctx, proj)
    assert off.fuel_adjust(ctx, proj, plain, fuel) is plain


def test_contract_through_evaluate_with_fuel_and_risk(
    gen_case: Callable[..., Path],
) -> None:
    sysd = load_system(gen_case())
    cfg = {
        "projects": {"g": {"technology": "ocgt", "economic_life": 10}},
        "markets": {"cl": _contract(profile="flat")},
        "risk": {"mode": "cvar"},
    }
    rep = evaluate(sysd, Params(deep_merge(DEFAULTS, cfg)), "cl")
    y1 = rep.projects[0].cash.years[0]
    assert y1.revenues["contract_energy"] == pytest.approx(60.0 * 219_000)
    assert y1.revenues["contract_withdrawals_cmg"] < 0
    assert rep.projects[0].risk is not None


# ── CLI ─────────────────────────────────────────────────────────────


def test_cli_layers_print_json_csv(
    gen_case: Callable[..., Path], tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    jout, cout = tmp_path / "r.json", tmp_path / "r.csv"
    rc = main(
        [
            str(gen_case()),
            "--market",
            "cl",
            "--set",
            "projects.g.technology=ocgt",
            "--set",
            "finance.tax.enabled=true",
            "--set",
            "finance.debt.enabled=true",
            "--set",
            "finance.debt.cost_of_equity=0.12",
            "--set",
            'finance.overhauls={"2": 0.1}',
            "--json-out",
            str(jout),
            "--csv-out",
            str(cout),
        ]
    )
    assert rc == 0
    out = capsys.readouterr().out
    assert "after-tax view" in out and "levered view" in out
    assert "after tax (27.0%" in out and "equity IRR" in out
    assert "equity NPV" in out and "AT NPV" in out and "min DSCR" in out
    assert "lifecycle investments" in out
    data = json.loads(jout.read_text())
    assert data["projects"][0]["levered"]["cost_of_equity"] == 0.12
    rows = list(csv.DictReader(cout.open()))
    assert {"tax", "dscr", "equity_flow", "inv_overhaul"} <= set(rows[0])


def test_cli_mixed_projects_summary(capsys: pytest.CaptureFixture[str]) -> None:
    rdir = golden("invest_screening_1b/golden/lp")
    rc = main(
        [
            str(rdir),
            "--market",
            "energy_only",
            "--set",
            'projects.peak={"tax": {"enabled": true}, "debt": {"enabled": true}}',
        ]
    )
    assert rc == 0
    out = capsys.readouterr().out
    lines = [ln for ln in out.splitlines() if ln.strip().startswith("base ")]
    assert lines and lines[-1].rstrip().endswith("-")
    assert "AT NPV" in out and "eq. IRR" in out


def test_cli_help_lists_layers(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit):
        main(["--help"])
    out = " ".join(capsys.readouterr().out.split())
    assert "finance.tax.enabled=true" in out
    assert "markets.cl.supply_contract.enabled=true" in out
