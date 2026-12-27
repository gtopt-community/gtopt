# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Prosumer bundles attached to a case (opendss2gtopt.prosumer)."""

from __future__ import annotations

import copy
from typing import Any

import numpy as np
import pytest

from opendss2gtopt import der_schedule as ds
from opendss2gtopt import prosumer as pr

PV = [max(0.0, 1.0 - ((h + 0.5 - 12.5) / 6.0) ** 2) for h in range(24)]


def _case(nbus: int = 2) -> dict[str, Any]:
    buses = [{"uid": 1, "name": "s"}] + [
        {
            "uid": i + 2,
            "name": f"b{i}",
            "voltage": 4.16,
            "vmin_pu": 0.95,
            "vmax_pu": 1.05,
        }
        for i in range(nbus)
    ]
    return {
        "simulation": {
            "block_array": [{"uid": i + 1, "duration": 1} for i in range(24)],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 24}],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "bus_array": buses,
            "line_array": [
                {"uid": i + 1, "name": f"l{i}", "bus_a": "s", "bus_b": f"b{i}"}
                for i in range(nbus)
            ],
            "generator_array": [],
            "demand_array": [
                {"uid": i + 1, "name": f"d{i}", "bus": f"b{i}", "lmax": [[0.1] * 24]}
                for i in range(nbus)
            ]
            + [{"uid": 99, "name": "flat", "bus": "b0", "lmax": 0.02}],
        },
    }


def _names(case: dict[str, Any], arr: str) -> list[str]:
    return [e["name"] for e in case["system"].get(arr, [])]


def test_customers_and_allocation() -> None:
    cust = pr.customers_per_bus(_case(), kw_per_customer=2.0)
    assert cust == {"b0": 60, "b1": 50}
    uni = pr.allocate(cust, 0.5)
    assert uni == {"b0": 30, "b1": 25}
    clu = pr.allocate(cust, 0.4, cluster=0.5, seed=3)
    assert sum(clu.values()) == 44
    assert max(clu.values()) == 44 or min(clu.values()) < 22
    with pytest.raises(ValueError):
        pr.allocate(cust, 1.5)
    with pytest.raises(ValueError):
        pr.allocate(cust, 0.5, cluster=0.0)


def test_ev_cohort() -> None:
    ev = pr.EvCohort()
    p = ev.uncontrolled_kw(48)
    assert p.sum() == pytest.approx(16.0)
    assert p[18] == pytest.approx(7.0) and p[19] == pytest.approx(1.0)
    day = pr.EvCohort(arrival=9, departure=17)
    assert day.plugged(10) and not day.plugged(18)
    late = pr.EvCohort(arrival=22, kwh_per_day=20.0)
    # cyclic day: 22, 23 and then 00–06 of the same representative day
    assert late.uncontrolled_kw(24)[[22, 23, 0]].tolist() == [7.0, 7.0, 6.0]
    with pytest.raises(ValueError):
        pr.EvCohort(mode="bogus")
    with pytest.raises(ValueError):
        pr.Adoption(bat_mode="bogus")


@pytest.mark.parametrize("mode", pr.EV_MODES)
def test_attach_residential(mode: str) -> None:
    case = _case()
    s = pr.attach_prosumers(
        case,
        pr.Adoption(
            pv_share=0.5,
            ev_share=0.3,
            ev=pr.EvCohort(mode=mode),
            bat_share=0.2,
            export_limit_kw=2.0,
            import_limit_kw=8.0,
            pv_scost=5.0,
            inverter={"q_capability_pu": 0.44},
        ),
        PV,
        customers={"b0": 50, "b1": 0},
    )
    assert s["buses"] == {"b0": {"pv": 25, "ev": 15, "bat": 10}}
    assert s["pv_mw"] == pytest.approx(0.075)
    tie = next(ln for ln in case["system"]["line_array"] if ln["name"] == "b0_tie")
    assert tie["tmax_ba"] == pytest.approx(0.05) and tie["tmax_ab"] == pytest.approx(
        0.2
    )
    assert tie["resistance"] == 0.0 and tie["voltage"] == 4.16
    pros = next(b for b in case["system"]["bus_array"] if b["name"] == "b0_pros")
    assert pros["vmax_pu"] == 1.05
    dems = {d["name"]: d for d in case["system"]["demand_array"]}
    # half of b0's load moved behind the meter
    assert dems["d0_pros"]["lmax"][0][0] == pytest.approx(0.05)
    assert dems["d0"]["lmax"][0][0] == pytest.approx(0.05)
    pv = next(g for g in case["system"]["generator_array"] if g["name"] == "pv_b0")
    assert pv["bus"] == "b0_pros" and pv["q_capability_pu"] == 0.44
    assert case["system"]["generator_profile_array"][0]["scost"] == 5.0
    if mode == "uncontrolled":
        assert max(dems["ev_b0"]["lmax"][0]) == pytest.approx(15 * 7 / 1000)
    elif mode == "managed":
        assert dems["ev_b0"]["emin_period"] == "day"
        assert dems["ev_b0"]["emin"] == pytest.approx(15 * 8 / 1000)
        # idle chargers are not unserved load: a sink, not ``fcost: 0``
        assert dems["ev_b0"]["sink_price"] == 0.0
        assert "fcost" not in dems["ev_b0"]
    else:
        bat = case["system"]["battery_array"][0]
        assert sum(bat["offtake"][0]) == pytest.approx(15 * 8 / 1000)
        assert max(bat["soft_emin"][0]) == pytest.approx(0.8 * 15 * 50 / 1000)
    # self-consumption battery = fixed schedule (forced demand + gen)
    assert "bess_b0_chg" in dems and dems["bess_b0_chg"]["forced"]
    assert "bess_b0_dis" in _names(case, "generator_array")
    # idempotent prosumer bus
    assert pr._prosumer_bus(case, "b0", None, None) == "b0_pros"  # pylint: disable=protected-access


def test_attach_optimal_battery_no_tie() -> None:
    case = _case()
    s = pr.attach_prosumers(case, pr.Adoption(bat_share=0.5, bat_mode="optimal"), PV)
    assert s["bat_mwh"] > 0.0
    assert all(b["bus"].startswith("b") for b in case["system"]["battery_array"])
    assert "b0_tie" not in _names(case, "line_array")
    none = _case()
    s2 = pr.attach_prosumers(none, pr.Adoption(bat_share=0.5, bat_mode="none"), PV)
    assert s2["bat_mwh"] == 0.0 and "battery_array" not in none["system"]
    empty = _case()
    assert not pr.attach_prosumers(empty, pr.Adoption(), PV)["buses"]


def test_attach_ci_peak_shave_and_payback() -> None:
    cal = ds.Calendar.days(6, 1)
    load = tuple([50.0] * 18 + [150.0] * 4 + [60.0] * 2)
    tar = ds.Tariff.flat(0.1, 24, peaks=ds.at43())
    bat = ds.BatterySpec(e_max=200.0, p_max=60.0, soc0=1.0, soc_min=0.0)
    cust = pr.CiCustomer(
        name="mall",
        bus="b0",
        load_kw=load,
        pv_kw=tuple(50.0 * v for v in PV),
        battery=bat,
        export_limit_kw=20.0,
        battery_capex=1000.0,
    )
    case = _case()
    res = pr.attach_ci(case, cust, tar, cal, mode="peak_shave")
    assert res["adopted"] and res["saving"] > 0.0
    assert "mall_bess_dis" in _names(case, "generator_array")
    assert "mall_pv" in _names(case, "generator_array")
    assert "b0_pros" in [b["name"] for b in case["system"]["bus_array"]]
    # a slow payback rejects the investment: load + PV only
    dear = pr.CiCustomer(
        name="dear", bus="b1", load_kw=load, battery=bat, battery_capex=1e9
    )
    case2 = _case()
    res2 = pr.attach_ci(case2, dear, tar, cal, mode="optimal", max_payback=10.0)
    assert not res2["adopted"] and res2["schedule"] is None
    assert "dear_bess_dis" not in _names(case2, "generator_array")
    with pytest.raises(ValueError):
        pr.attach_ci(case2, dear, tar, cal, mode="bogus")
    plain = pr.attach_ci(
        _case(), pr.CiCustomer(name="p", bus="b0", load_kw=load), tar, cal, mode="none"
    )
    assert plain["saving"] == 0.0


def test_attach_ci_genset_schedule_and_backup() -> None:
    cal = ds.Calendar.days(6, 1)
    load = tuple([60.0] * 18 + [150.0] * 4 + [60.0] * 2)
    tar = ds.Tariff.flat(0.1, 24, peaks=ds.cliente_libre(n=4))
    gen = ds.GensetSpec(p_max=80.0, fuel_cost=0.3, emission_factor=0.0007)
    case = _case()
    res = pr.attach_ci(
        case, pr.CiCustomer(name="cl", bus="b0", load_kw=load, genset=gen), tar, cal
    )
    assert res["adopted"]
    g = next(
        g for g in case["system"]["generator_array"] if g["name"] == "cl_genset_dis"
    )
    assert g["type"] == "genset" and g["emission_rate"] == pytest.approx(0.7)
    b = pr.attach_backup_genset(
        case, "bk", "b1", 100.0, 300.0, [3, 4], emission_factor=0.7
    )
    assert b["pmax"][0][3] == pytest.approx(0.1) and b["pmax"][0][0] == 0.0
    assert b["emission_rate"] == 0.7


def test_fixed_schedule_skips_zero_and_pv_profile() -> None:
    case = _case()
    pr.fixed_schedule_elements(case, "z", "b0", [0.0] * 24, [0.0] * 24)
    assert "z_dis" not in _names(case, "generator_array")
    assert pr.pv_profile_from_glb([0.0, 500.0, 1500.0]) == pytest.approx(
        [0.0, 0.4, 1.0]
    )
    # scalar lmax demands are read as flat series
    assert pr._lmax_series({"lmax": 0.5}, 3).tolist() == [0.5] * 3  # pylint: disable=protected-access
    assert pr._lmax_series({"lmax": [0.1, 0.2]}, 2).tolist() == [0.1, 0.2]  # pylint: disable=protected-access
    copy.deepcopy(case)  # dict stays JSON-like
    assert np.isfinite(pr.customers_per_bus(case)["b0"])


def _two_stage_case() -> dict[str, Any]:
    """Two stages (years) of one representative day each."""
    case = _case()
    case["simulation"]["block_array"] = [
        {"uid": i + 1, "duration": 1} for i in range(48)
    ]
    case["simulation"]["stage_array"] = [
        {"uid": 1, "first_block": 0, "count_block": 24},
        {"uid": 2, "first_block": 24, "count_block": 24},
    ]
    for d in case["system"]["demand_array"]:
        d["lmax"] = [[0.1] * 24, [0.2] * 24]
    return case


@pytest.mark.parametrize("mode", pr.EV_MODES)
def test_multi_stage_adoption_path(mode: str) -> None:
    case = _two_stage_case()
    pr.attach_prosumers(
        case,
        pr.Adoption(
            pv_share=0.5,
            ev_share=0.4,
            ev=pr.EvCohort(mode=mode),
            bat_share=0.2,
            bat_mode="optimal",
            export_limit_kw=2.0,
            stage_scale=(0.5, 1.0),
        ),
        PV * 2,
        customers={"b0": 50, "b1": 0},
    )
    sysd = case["system"]
    dems = {d["name"]: d for d in sysd["demand_array"]}
    # one [block] row per stage; the stage-2 load (0.2) is read too
    assert [len(r) for r in dems["d0"]["lmax"]] == [24, 24]
    assert dems["d0_pros"]["lmax"][0][0] == pytest.approx(0.1 * 0.25)
    assert dems["d0_pros"]["lmax"][1][0] == pytest.approx(0.2 * 0.5)
    prof = sysd["generator_profile_array"][0]["profile"][0]
    noon = int(np.argmax(PV))
    assert prof[1][noon] == pytest.approx(2 * prof[0][noon])
    tie = next(ln for ln in sysd["line_array"] if ln["name"] == "b0_tie")
    assert tie["tmax_ba"][1][0] == pytest.approx(2 * tie["tmax_ba"][0][0])
    assert tie["tmax_ab"] == 1e4
    bat = next(b for b in sysd["battery_array"] if b["name"] == "bess_b0")
    assert bat["emax"][0][0] == pytest.approx(0.5 * bat["emax"][1][0])
    assert bat["eini"] == pytest.approx(0.25 * bat["capacity"])
    if mode == "managed":
        assert dems["ev_b0"]["emin"] == pytest.approx([0.08, 0.16])
    elif mode == "uncontrolled":
        assert max(dems["ev_b0"]["lmax"][1]) == pytest.approx(
            2 * max(dems["ev_b0"]["lmax"][0])
        )
    else:
        v2g = next(b for b in sysd["battery_array"] if b["type"] == "v2g")
        assert sum(v2g["offtake"][1]) == pytest.approx(2 * sum(v2g["offtake"][0]))


def test_stage_scale_length_checked() -> None:
    with pytest.raises(ValueError, match="stage_scale"):
        pr.attach_prosumers(
            _two_stage_case(),
            pr.Adoption(pv_share=0.5, stage_scale=(1.0,)),
            PV,
            customers={"b0": 10, "b1": 0},
        )
