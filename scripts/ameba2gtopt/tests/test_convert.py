# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Conversion tests on the synthetic package."""

from __future__ import annotations

from pathlib import Path
from typing import Any

import numpy as np
import pytest

from ameba2gtopt.convert import ConvertOptions, ConvertResult, convert
from ameba2gtopt.reader import read_package
from ameba2gtopt.timegrid import crf


def _run(package_dir: Path, **kw: Any) -> ConvertResult:
    return convert(read_package(package_dir), ConvertOptions(name="tiny", **kw))


def _by_name(result: ConvertResult, array: str) -> dict[str, dict[str, Any]]:
    return {e["name"]: e for e in result.planning["system"].get(array, [])}


@pytest.fixture(scope="module")
def result(package_dir: Path) -> ConvertResult:
    """The default conversion, quarterly months, 6-hour blocks."""
    return _run(package_dir, months=[1, 4, 7, 10], hours_per_block=6)


def test_simulation(result: ConvertResult) -> None:
    sim = result.planning["simulation"]
    assert len(sim["stage_array"]) == 8
    assert len(sim["block_array"]) == 32
    stage = sim["stage_array"][0]
    assert stage["name"] == "2020-01"
    assert stage["month"] == "january"
    assert stage["period_hours"] == 24
    assert sim["block_array"][0]["duration"] == pytest.approx(90 * 6)
    assert sim["annual_discount_rate"] == 0.0
    assert sim["scenario_array"][0]["name"] == "H1"
    opts = result.planning["options"]["model_options"]
    assert opts["scale_objective"] == 1000.0
    assert opts["use_kirchhoff"] is False
    assert opts["periodic_storage"] is True


def test_buses_and_lines(result: ConvertResult) -> None:
    buses = _by_name(result, "bus_array")
    assert buses["North"]["reference_theta"] == 0.0
    assert "CSP_new_csp_bus" in buses
    lines = _by_name(result, "line_array")
    assert set(lines) == {"L_NS", "L_NS_late", "L_NSea", "L_NS_new"}
    assert lines["L_NS"]["tmax_ab"] == 500.0
    assert lines["L_NS"]["tmax_ba"] == 400.0
    assert lines["L_NS"]["line_losses_mode"] == "none"
    assert lines["L_NS_late"]["tmax_ab"] == "tmax_ab"
    new = lines["L_NS_new"]
    assert new["expmod"][:4] == [0.0] * 4
    assert new["expmod"][4] == 1000.0
    assert new["annual_capcost"] == pytest.approx(200 * 1000 * crf(0.06, 40))
    assert "reactance" not in new
    assert new["active"][:4] == [0, 0, 0, 0]


def test_lines_with_kvl_and_losses(package_dir: Path) -> None:
    res = _run(
        package_dir, network="kvl", line_losses="data", candidate_kvl="disjunctive"
    )
    lines = _by_name(res, "line_array")
    assert lines["L_NS"]["reactance"] == 0.01
    assert lines["L_NS"]["resistance"] == 0.001
    assert lines["L_NS_new"]["reactance"] == 0.02
    opts = res.planning["options"]["model_options"]
    assert opts["use_kirchhoff"] is True
    assert opts["candidate_line_kvl_disjunctive"] is True


def test_demands(result: ConvertResult) -> None:
    demands = _by_name(result, "demand_array")
    assert demands["L_North"]["lmax"] == "lmax"
    assert demands["L_North"]["fcost"] == 650.0
    assert demands["L_South"]["lmax"] == 50.0
    assert "fcost" not in demands["L_South"]
    assert "L_zero" not in demands
    table = result.tables[("Demand", "lmax")]
    north = table[table["uid"] == demands["L_North"]["uid"]]
    # hours 0..5 average 102.5; the projection factor is off by default
    last = north[north["stage"] == 5].sort_values("block")
    assert last["value"].iloc[0] == pytest.approx(102.5)


def test_demand_projection_and_loss_allowance(package_dir: Path) -> None:
    def first_2025(res: ConvertResult) -> float:
        table = res.tables[("Demand", "lmax")]
        uid = _by_name(res, "demand_array")["L_North"]["uid"]
        rows = table[(table["uid"] == uid) & (table["stage"] == 5)]
        return float(rows.sort_values("block")["value"].iloc[0])

    kw: dict[str, Any] = {"months": [1, 4, 7, 10], "hours_per_block": 6}
    # LoadProjection factor of 2025: 1.5
    assert first_2025(_run(package_dir, load_projection=True, **kw)) == pytest.approx(
        1.5 * 102.5
    )
    # AMEBA serves demand / 0.97: every load, also the static ones
    res = _run(package_dir, demand_loss_allowance=0.03, **kw)
    assert first_2025(res) == pytest.approx(102.5 / 0.97)
    assert _by_name(res, "demand_array")["L_South"]["lmax"] == pytest.approx(50 / 0.97)
    with pytest.raises(ValueError, match="loss allowance"):
        _run(package_dir, demand_loss_allowance=1.0, **kw)


def test_scenario_tuple_selection(package_dir: Path) -> None:
    res = _run(package_dir, scenario="H2", years=[2020], months=[1], hours_per_block=24)
    assert _by_name(res, "demand_array")["L_North"]["lmax"] == pytest.approx(121.5)
    assert res.planning["simulation"]["scenario_array"][0]["name"] == "H2"
    with pytest.raises(ValueError, match="scenario tuple"):
        _run(package_dir, scenario="H9")


def test_thermal_units(result: ConvertResult) -> None:
    gens = _by_name(result, "generator_array")
    coal = gens["Coal1"]
    assert coal["gcost"] == "gcost"
    assert coal["emissions"] == [{"zone": "co2_tax", "emission": "co2", "rate": 0.9}]
    table = result.tables[("Generator", "gcost")]
    rows = table[table["uid"] == coal["uid"]].sort_values("stage")
    assert rows["value"].iloc[0] == pytest.approx(1.5 + 0.4 * 60)
    assert rows["value"].iloc[-1] == pytest.approx(1.5 + 0.4 * 70)
    pmax = result.tables[("Generator", "pmax")]
    assert coal["pmax"] == pytest.approx(270.0)
    assert gens["Odd"]["gcost"] == pytest.approx(1.5 + 1.0)
    assert "emissions" not in gens["Odd"]
    gas = gens["Gas_new"]
    assert gas["capmax"] == 200.0
    assert gas["expmod"][4] == 200.0
    assert gas["annual_capcost"][0] == pytest.approx(900 * 1000 * crf(0.06, 25))
    assert gas["annual_capcost"][-1] == pytest.approx(850 * 1000 * crf(0.06, 25))
    assert gas["fixed_om_cost"] == pytest.approx(20000.0)
    for name in ("NoBus", "Offline", "TooLate"):
        assert name not in gens
    retired = pmax[pmax["uid"] == gens["Retired"]["uid"]]
    assert retired[retired["stage"] >= 5]["value"].max() == 0.0
    zone = _by_name(result, "emission_zone_array")["co2_tax"]
    assert zone["price"] == [0.0] * 4 + [5.0] * 4


def test_min_unit_mw_drops_small_units(package_dir: Path) -> None:
    res = _run(
        package_dir, years=[2020], months=[1], hours_per_block=24, min_unit_mw=60
    )
    gens = _by_name(res, "generator_array")
    assert "Odd" not in gens and "Coal1" in gens


def test_renewables(result: ConvertResult) -> None:
    gens = _by_name(result, "generator_array")
    profiles = _by_name(result, "generator_profile_array")
    assert gens["PV_old"]["capacity"] == 100.0
    assert profiles["PV_old_prof"]["profile"] == "profile"
    assert profiles["PV_static_prof"]["profile"] == pytest.approx(0.25 * 0.9)
    assert profiles["PV_none_prof"]["profile"] == pytest.approx(0.9)
    assert "PV_off" not in gens
    assert gens["PV_new"]["capmax"] == 500.0
    table = result.tables[("GeneratorProfile", "profile")]
    sun = table[table["uid"] == profiles["PV_old_prof"]["uid"]].sort_values("block")
    assert list(np.round(sun["value"].iloc[:4], 6)) == [0.0, 0.45, 0.45, 0.0]
    assert profiles["Wind_new_prof"]["profile"] == pytest.approx(0.36)


def test_csp(result: ConvertResult) -> None:
    gens = _by_name(result, "generator_array")
    assert gens["CSP_new_field"]["capmax"] == pytest.approx(250.0)
    assert gens["CSP_new"]["capmax"] == 100.0
    tes = _by_name(result, "battery_array")["CSP_new_tes"]
    assert tes["capmax"] == pytest.approx(600.0)
    conv = _by_name(result, "converter_array")["CSP_new_tes"]
    assert conv["generator"] == "CSP_new"
    assert conv["active"] == tes["active"]
    cons = _by_name(result, "user_constraint_array")
    assert "2.5 * generator('CSP_new').capainst" in cons["CSP_new_field"]["expression"]
    assert "6 * generator('CSP_new').capainst" in cons["CSP_new_tes"]["expression"]
    assert "CSP_old" not in gens and "CSP_nosto" not in gens
    assert "CSP_noprof" in gens


def test_batteries(result: ConvertResult) -> None:
    bats = _by_name(result, "battery_array")
    ess = bats["ESS_4h"]
    assert ess["energy_power_ratio"] == pytest.approx(4.0)
    assert ess["power_capmax"] == 100.0
    assert ess["capmax"] == 400.0
    assert "pmax_charge" not in ess
    assert ess["daily_cycle"] is True
    assert ess["power_fixed_om_cost"] == pytest.approx(8000.0)
    # start 2022-07: first build stage is the first of 2025
    assert ess["active"] == [0] * 4 + [1] * 4
    pump = bats["Bomb_33h"]
    assert pump["daily_cycle"] is False
    assert pump["use_state_variable"] is True
    assert pump["eini"] == 0.0
    old = bats["ESS_old"]
    assert old["emax"] == 40.0
    assert old["eini"] == 40.0
    assert old["pmax_charge"] == 20.0
    assert old["active"] == [0] * 4 + [1] * 4
    for name in ("ESS_gone", "ESS_late", "ESS_empty", "ESS_off", "ESS_nobus"):
        assert name not in bats


def test_hydro(result: ConvertResult, package_dir: Path) -> None:
    juncs = _by_name(result, "junction_array")
    assert juncs["MAR"]["drain"] is True
    assert juncs["HG_RoR"]["drain"] is True
    assert "drain" not in juncs["HG_Dam"]
    res = _by_name(result, "reservoir_array")
    big = res["Emb_Big"]
    # penalty 80000 -> 800 USD/((m³/s)·h) -> 800 / 0.0036 USD/hm³
    assert big["efin"] == 500.0
    assert big["efin_cost"] == pytest.approx(800.0 / 0.0036)
    assert big["spill_junction"] == "Node_Down"
    assert big["spill_crest"] == 900.0
    assert "efin" not in res["Emb_Sea"]
    seep = _by_name(result, "reservoir_seepage_array")
    assert seep["filt_Emb_Big"]["slope"] == 0.002
    assert seep["filt_Emb_Big"]["constant"] == 1.0
    assert seep["filt_Emb_Leak"]["constant"] == 0.1
    turb = _by_name(result, "turbine_array")
    assert turb["Hydro_Dam"]["junction_b"] == "Node_Down"
    assert "junction_b" not in turb["Hydro_RoR"]
    assert turb["Hid_new"]["active"] == [0] * 4 + [1] * 4
    ways = _by_name(result, "waterway_array")
    assert ways["rel"]["fmax"] == 500.0 and ways["rel"]["fmin"] == 1.0
    flows = _by_name(result, "flow_array")
    assert flows["Afl_Static->Node_Down"]["discharge"] == 3.0
    assert flows["Afl_Big->Emb_Big"]["discharge"] == "discharge"
    assert "Afl_Zero->Node_Down" not in flows
    rights = _by_name(result, "flow_right_array")
    assert rights["Irr_Canal"]["fcost"] == 100.0
    scaled = _by_name(
        _run(package_dir, irrigation_cost_scale=100.0), "flow_right_array"
    )
    assert scaled["Irr_Canal"]["fcost"] == pytest.approx(10000.0)
    assert "Irr_None" not in rights
    pump = _by_name(result, "pump_array")["BG_pump_pump"]
    assert pump["pump_factor"] == pytest.approx(1.0)
    assert "MAR_supply" in flows
    tech = result.technology.set_index("name")["technology"]
    assert tech["Hydro_RoR"] == "Minihydro"
    assert tech["Hydro_Dam"] == "Hydro"
    assert tech["Coal1"] == "Coal"
    assert tech["Gas_new"] == "LNG"
    assert tech["Odd"] == "Thermal"


def test_non_physical_inflow(package_dir: Path) -> None:
    res = _run(
        package_dir,
        years=[2020],
        months=[1],
        hours_per_block=24,
        non_physical_inflow=True,
    )
    flows = _by_name(res, "flow_array")
    # the published run caps water values at penalty / 100
    assert flows["Emb_Big_nonphysical"]["fcost"] == pytest.approx(800.0)
    # an uncapped priced slack (no discharge: before gtopt #1161 a
    # discharge next to fcost pinned the flow instead of capping it)
    assert "discharge" not in flows["Emb_Big_nonphysical"]


def test_reserves_and_penetration(result: ConvertResult, package_dir: Path) -> None:
    zones = _by_name(result, "reserve_zone_array")
    assert zones["SEN_primary"] == {
        **zones["SEN_primary"],
        "urreq": 20.0,
        "drreq": 10.0,
    }
    assert "SEN_secondary" not in zones
    provs = _by_name(result, "reserve_provision_array")
    prov = provs["Coal1_primary"]
    assert prov["reserve_zones"] == ["SEN_primary"]
    assert prov["ur_provision_factor"] == 1.0
    cons = _by_name(result, "user_constraint_array")
    assert "max_pv_penetration_2020" in cons
    assert (
        "generator('PV_new').expmod <= 50"
        in cons["max_pv_penetration_2020"]["expression"]
    )
    assert "max_pv_penetration_2025" not in cons
    assert not any(n.startswith("max_wind") for n in cons)
    bare = _run(
        package_dir,
        years=[2020],
        months=[1],
        hours_per_block=24,
        reserves=False,
        penetration_limits=False,
    )
    system = bare.planning["system"]
    assert "reserve_zone_array" not in system
    assert not any(
        n.startswith("max_") for n in _by_name(bare, "user_constraint_array")
    )


def test_modeled_weighting(package_dir: Path) -> None:
    fill = _run(package_dir, months=[1], hours_per_block=24)
    modeled = _run(
        package_dir,
        months=[1],
        hours_per_block=24,
        year_weighting="modeled",
        discount_rate=0.0,
    )
    f0 = fill.planning["simulation"]["stage_array"][0]["discount_factor"]
    m0 = modeled.planning["simulation"]["stage_array"][0]["discount_factor"]
    assert m0 == pytest.approx(1.0)
    assert f0 > 4.0
