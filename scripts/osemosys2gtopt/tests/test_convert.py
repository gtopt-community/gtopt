# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the OSeMOSYS -> gtopt mapping."""

from __future__ import annotations

import copy
import json
from typing import Any

import pytest

from osemosys2gtopt import ConvertOptions, OsemosysData, convert, parse_data
from osemosys2gtopt._convert import (
    PENALTY_THRESHOLD,
    _Ctx,
    _pampl_stage_set,
    real_marginal_cost,
)
from osemosys2gtopt._costs import gtopt_annual_capcost

from .conftest import CASE_DIR


def _by_name(items: list[dict[str, Any]]) -> dict[str, dict[str, Any]]:
    return {i["name"]: i for i in items}


def real_marginal_cost_of(data: OsemosysData, tech: str) -> float:
    """``real_marginal_cost`` of one UTOPIA technology."""
    ctx = _Ctx(
        data=data,
        opts=ConvertOptions(),
        region="UTOPIA",
        years=data.years,
        slices=[str(s) for s in data.sets["TIMESLICE"]],
        rate=data.get("DiscountRate", "UTOPIA"),
    )
    return real_marginal_cost(ctx, tech)


@pytest.fixture(scope="module")
def planning(utopia: OsemosysData) -> dict[str, Any]:
    return convert(utopia, ConvertOptions(name="osemosys_utopia"))


def test_simulation(planning: dict[str, Any]) -> None:
    sim = planning["simulation"]
    assert len(sim["stage_array"]) == 21
    assert len(sim["block_array"]) == 21 * 6
    assert sim["annual_discount_rate"] == 0.0
    first, last = sim["stage_array"][0], sim["stage_array"][-1]
    assert first["name"] == "1990"
    assert first["discount_factor"] == pytest.approx(1.05**-0.5)
    assert last["discount_factor"] == pytest.approx(1.05**-20.5)
    hours = sum(b["duration"] for b in sim["block_array"][:6])
    assert hours == pytest.approx(8760.0)
    assert sim["block_array"][0]["name"] == "1990_ID"


def test_nodes_and_buses(planning: dict[str, Any]) -> None:
    sys_ = planning["system"]
    assert sys_["bus_array"] == [{"uid": 1, "name": "ELC"}]
    names = [n["name"] for n in sys_["commodity_node_array"]]
    assert "ELC" not in names
    assert {"DSL", "HCO", "RH", "TX", "DAM"} <= set(names)
    assert planning["options"]["model_options"]["scale_objective"] == 1


def test_processes(planning: dict[str, Any], utopia: OsemosysData) -> None:
    procs = _by_name(planning["system"]["carrier_process_array"])
    sre = procs["SRE"]
    assert sre["inputs"] == [{"node_carrier": "commodity", "node": "OIL", "ratio": 1.0}]
    assert {(o["node"], o["ratio"]) for o in sre["outputs"]} == {
        ("DSL", 0.7),
        ("GSL", 0.3),
    }
    assert sre["capmin"][0] == 0.1
    assert sre["capmax"][0] == 0.1001
    assert sre["capmax"][-1] > 1e3  # 999999999 = unlimited

    e51 = procs["E51"]
    assert {(f["node"], f["mode"]) for f in e51["inputs"]} == {("DAM", 1), ("ELC", 2)}
    assert {(f["node"], f["mode"]) for f in e51["outputs"]} == {("ELC", 1), ("DAM", 2)}
    assert e51["capacity_to_activity"] == 31.536
    assert e51["capacity_factor"] == 0.17

    e01 = procs["E01"]
    assert e01["outputs"][0]["node_carrier"] == "electric"
    assert e01["lifetime"] == 40.0
    assert e01["annual_capcost"][0] == pytest.approx(
        gtopt_annual_capcost(1400.0, 0.05, 40)
    )
    assert e01["vcost"] == pytest.approx(0.3 / 8760)

    # free capacity (imports, RIV, slack technologies)
    for name in ("IMPDSL1", "RIV", "RHu"):
        assert "lifetime" not in procs[name]
        assert "expmod" not in procs[name]
    # unmet-service penalty (99999) capped at 100x the largest real cost
    assert procs["RHu"]["vcost"] == pytest.approx(
        100.0 * real_marginal_cost_of(utopia, "TXE") / 8760
    )
    # RL1: no capital cost, fixed cost on residual + new, 10-year life
    assert "annual_capcost" not in procs["RL1"]
    assert procs["RL1"]["lifetime"] == 10.0
    assert procs["RL1"]["annual_fixed_cost"] == 9.46
    # free disposal sinks
    assert procs["ELC_dump"]["inputs"][0]["node_carrier"] == "electric"
    assert "outputs" not in procs["DSL_dump"]


def test_demands_and_storage(planning: dict[str, Any], utopia: OsemosysData) -> None:
    sys_ = planning["system"]
    demands = _by_name(sys_["commodity_demand_array"])
    rh = demands["RH_demand"]
    assert rh["lmin"] == rh["lmax"]
    # The rates times the slice hours give back the annual demand [PJ].
    energy = sum(
        rate * utopia.get("YearSplit", sl, 1990)
        for rate, sl in zip(rh["lmax"][0], utopia.sets["TIMESLICE"], strict=True)
    )
    assert energy == pytest.approx(25.2, rel=1e-3)
    tx = demands["TX_annual_demand"]
    assert tx["min_energy"][0] == pytest.approx(5.2 * 8760)
    dam = sys_["commodity_storage_array"][0]
    assert dam["emax"] == pytest.approx(999 * 8760)
    assert dam["eini"] == pytest.approx(999 * 8760)


def test_reserve_margin(planning: dict[str, Any]) -> None:
    ucs = planning["system"]["user_constraint_array"]
    assert len(ucs) == 1
    expr = ucs[0]["expression"]
    assert "31.536 * carrier_process('E01').capainst" in expr
    assert "1.18 * carrier_process('E51').activity" in expr
    assert expr.endswith("for(stage in 1..21)")


def test_pampl_stage_set() -> None:
    assert _pampl_stage_set([3]) == "3..3"
    assert _pampl_stage_set([1, 2, 5]) == "{1, 2, 5}"


def test_options(utopia: OsemosysData) -> None:
    p = convert(
        utopia,
        ConvertOptions(reserve_margin=False, free_disposal=False, expmod=50.0),
    )
    sys_ = p["system"]
    assert "user_constraint_array" not in sys_
    names = [x["name"] for x in sys_["carrier_process_array"]]
    assert not any(n.endswith("_dump") for n in names)
    assert _by_name(sys_["carrier_process_array"])["E21"]["expmod"] == 50.0


def test_case_file_is_current(planning: dict[str, Any]) -> None:
    """cases/osemosys_utopia/osemosys_utopia.json is the converter output."""
    on_disk = json.loads((CASE_DIR / "osemosys_utopia.json").read_text())
    assert on_disk == json.loads(json.dumps(planning))


def _modified(data: OsemosysData, name: str, key: tuple[Any, ...], value: float):
    out = copy.deepcopy(data)
    out.params.setdefault(name, {})[key] = value
    return out


@pytest.mark.parametrize(
    ("name", "key", "value", "text"),
    [
        ("AvailabilityFactor", ("UTOPIA", "E01", 1995), 0.9, "AvailabilityFactor"),
        (
            "TotalTechnologyAnnualActivityUpperLimit",
            ("UTOPIA", "E01", 1995),
            5.0,
            "AnnualActivityUpperLimit",
        ),
        (
            "TotalTechnologyModelPeriodActivityUpperLimit",
            ("UTOPIA", "E01"),
            5.0,
            "ModelPeriodActivityUpperLimit",
        ),
        (
            "TotalTechnologyModelPeriodActivityLowerLimit",
            ("UTOPIA", "E01"),
            5.0,
            "ModelPeriodActivityLowerLimit",
        ),
        ("EmissionsPenalty", ("UTOPIA", "CO2", 1995), 1.0, "EmissionsPenalty"),
        ("AnnualEmissionLimit", ("UTOPIA", "CO2", 1995), 1.0, "AnnualEmissionLimit"),
        ("ModelPeriodEmissionLimit", ("UTOPIA", "CO2"), 1.0, "ModelPeriodEmission"),
        ("CapitalCostStorage", ("UTOPIA", "DAM", 1995), 1.0, "CapitalCostStorage"),
        ("VariableCost", ("UTOPIA", "E51", 2, 1995), 5.0, "differs between modes"),
        (
            "InputActivityRatio",
            ("UTOPIA", "E01", "HCO", 1, 1995),
            3.0,
            "varies by year",
        ),
        ("DepreciationMethod", ("UTOPIA",), 2.0, "DepreciationMethod=2"),
        (
            "AccumulatedAnnualDemand",
            ("UTOPIA", "ELC", 1995),
            1.0,
            "AccumulatedAnnualDemand[ELC]",
        ),
    ],
)
def test_unsupported_inputs(
    utopia: OsemosysData, name: str, key: tuple[Any, ...], value: float, text: str
) -> None:
    data = _modified(utopia, name, key, value)
    with pytest.raises(NotImplementedError, match=text.replace("[", r"\[")):
        convert(data)
    # --allow-unsupported converts anyway (with a warning)
    assert convert(data, ConvertOptions(allow_unsupported=True))["system"]


def test_regions_and_electric_demand() -> None:
    two = parse_data(
        """
set REGION := A B;
set YEAR := 2000;
set TIMESLICE := S;
end;
"""
    )
    with pytest.raises(ValueError, match="2 regions"):
        convert(two)
    data = parse_data(
        """
set REGION := R;
set YEAR := 2000;
set TIMESLICE := S;
set FUEL := ELC;
set TECHNOLOGY := G;
set MODE_OF_OPERATION := 1;
param YearSplit : 2000 := S 1;
param SpecifiedAnnualDemand := [R,*,*]: 2000 := ELC 8.76;
param SpecifiedDemandProfile := [R,ELC,*,*]: 2000 := S 1;
param OutputActivityRatio := [R,*,ELC,1,*]: 2000 := G 1;
param TotalAnnualMaxCapacityInvestment := [R,*,*]: 2000 := G 3;
param CapacityOfOneTechnologyUnit := [R,*,*]: 2000 := G 0.5;
param CapitalCost := [R,*,*]: 2000 := G 10;
end;
"""
    )
    p = convert(data, ConvertOptions(name="tiny"))
    sys_ = p["system"]
    assert sys_["demand_array"] == [
        {"uid": 1, "name": "ELC_demand", "bus": "ELC", "lmax": [[8.76]]}
    ]
    assert sys_["commodity_node_array"] == []
    g = _by_name(sys_["carrier_process_array"])["G"]
    assert g["expcap"] == 0.5
    assert g["integer_expmod"] is True
    assert g["expmod"] == 6.0  # 3 GW / 0.5 GW per unit
    assert g["lifetime"] == 1.0


def test_penalty_cap(utopia: OsemosysData) -> None:
    """The cap changes only the penalty vcosts, keeps them dominant, and
    ``unmet_cost_factor=None`` restores the data value."""
    capped = convert(utopia, ConvertOptions(name="u"))
    raw = convert(utopia, ConvertOptions(name="u", unmet_cost_factor=None))
    penalty = {"RHu", "RLu", "TXu"}
    cp = _by_name(capped["system"]["carrier_process_array"])
    rp = _by_name(raw["system"]["carrier_process_array"])
    assert cp.keys() == rp.keys()
    for name, proc in cp.items():
        if name in penalty:
            assert rp[name]["vcost"] == pytest.approx(99999 / 8760)
            assert proc["vcost"] < rp[name]["vcost"]
        else:
            assert proc == rp[name]
    assert {k: v for k, v in capped.items() if k != "system"} == {
        k: v for k, v in raw.items() if k != "system"
    }
    # TXE (electric transport) is the costliest real technology: 288 M$/PJ.
    techs = [str(t) for t in utopia.sets["TECHNOLOGY"]]
    real = {t: real_marginal_cost_of(utopia, t) for t in techs}
    largest = max(v for t, v in real.items() if v < PENALTY_THRESHOLD)
    assert largest == pytest.approx(real["TXE"])
    assert largest == pytest.approx(288.04, rel=1e-4)
    cap = cp["RHu"]["vcost"] * 8760
    assert cap == pytest.approx(100.0 * largest)
    # The penalty still dominates any chain of real technologies: four
    # stages at the largest input ratio of the data (3.4) stay below it.
    assert cap > largest * sum(3.4**k for k in range(4))
    # Other factors; an invalid one fails.
    ten = convert(utopia, ConvertOptions(unmet_cost_factor=10.0))
    assert _by_name(ten["system"]["carrier_process_array"])["TXu"][
        "vcost"
    ] * 8760 == pytest.approx(10.0 * largest)
    with pytest.raises(ValueError, match="unmet_cost_factor"):
        convert(utopia, ConvertOptions(unmet_cost_factor=0.0))
    # A cap above the data value leaves the data value.
    huge = convert(utopia, ConvertOptions(unmet_cost_factor=1e6))
    assert _by_name(huge["system"]["carrier_process_array"])["RHu"][
        "vcost"
    ] == pytest.approx(99999 / 8760)
