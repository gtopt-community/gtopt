# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of :mod:`almeida2gtopt.convert`."""

from __future__ import annotations

import dataclasses
import json
import logging
from pathlib import Path

import pytest
from gtopt_shared.json_contracts import find_schema_problems

from almeida2gtopt.convert import (
    BASE_MVA,
    ConvertOptions,
    convert,
    downstream_chain,
    hydrological_years,
    incremental_inflows,
    reference_outflow,
    stage_hours,
    thermal_segments,
    total_mean_flow,
)
from almeida2gtopt.reader import (
    HM3_PER_M3S_HOUR,
    AlmeidaSystem,
    InflowHistory,
    read_inflows,
    read_system,
)


@pytest.fixture(name="toy")
def fixture_toy(toy_dir: Path) -> tuple[AlmeidaSystem, InflowHistory]:
    return (
        read_system(toy_dir / "TOY2.txt"),
        read_inflows(toy_dir / "inflows_TOY2.txt"),
    )


def _hist(rows: list[tuple[float, ...]], month: int | None = 5) -> InflowHistory:
    return InflowHistory(rows=tuple(rows), first_month=month, first_year=2004)


def test_options_validate() -> None:
    ConvertOptions().validate()
    for kwargs in (
        {"phases": "weekly"},
        {"head_model": "x"},
        {"tailrace_flow": "x"},
        {"inflow_kind": "x"},
        {"negative_inflow": "x"},
        {"first_stage_inflow": "x"},
        {"final_volume": "x"},
        {"method": "x"},
        {"production_factor_mode": "x"},
        {"start_month": 13},
        {"thermal_segments": 0},
        {"max_scenarios": 0},
    ):
        with pytest.raises(ValueError):
            ConvertOptions(**kwargs).validate()  # type: ignore[arg-type]


def test_incremental_modes(toy: tuple[AlmeidaSystem, InflowHistory]) -> None:
    sysm, _ = toy
    hist = _hist([(10.0, 8.0), (10.0, 16.0)] * 6)  # one 12-row window
    raw, neg = incremental_inflows(sysm, hist, "natural", "keep")
    assert neg == 6
    assert raw[0] == [10.0, -2.0] and raw[1] == [10.0, 6.0]
    clip, _ = incremental_inflows(sysm, hist, "natural", "clip")
    assert clip[0] == [10.0, 0.0]
    cons, _ = incremental_inflows(sysm, hist, "natural", "conserve")
    # window volume max(0, 6 * (-2 + 6)) = 24 kept on the positive months
    assert sum(r[1] for r in cons) == pytest.approx(24.0)
    assert min(r[1] for r in cons) == 0.0
    same, neg0 = incremental_inflows(sysm, hist, "incremental")
    assert neg0 == 0 and same[0] == [10.0, 8.0]
    with pytest.raises(ValueError, match="negative"):
        incremental_inflows(sysm, hist, "natural", "bogus")
    with pytest.raises(ValueError, match="columns"):
        incremental_inflows(sysm, _hist([(1.0,)]), "natural")


def test_conserve_window_without_net_water(
    toy: tuple[AlmeidaSystem, InflowHistory],
) -> None:
    sysm, _ = toy
    hist = _hist([(10.0, 5.0), (10.0, 11.0)] * 6)  # net -4 per pair -> window 0
    cons, _ = incremental_inflows(sysm, hist, "natural", "conserve", window_offset=3)
    assert all(r[1] == pytest.approx(0.0) for r in cons[3:15])


def test_hydrological_years(caplog: pytest.LogCaptureFixture) -> None:
    rows = [(float(k), 0.0) for k in range(30)]
    hist = InflowHistory(rows=tuple(rows), first_month=12, first_year=2008)
    years, labels = hydrological_years(hist, [list(r) for r in rows], 5)
    assert len(years) == 2 and years[0][0][0] == 5.0  # May 2009 is row 5
    assert labels == [2009, 2010]
    nolabel = InflowHistory(rows=tuple(rows), first_month=None, first_year=None)
    with caplog.at_level(logging.WARNING):
        years, labels = hydrological_years(nolabel, [list(r) for r in rows], 5)
    assert labels == [None, None] and "no first month" in caplog.text
    with pytest.raises(ValueError, match="complete"):
        hydrological_years(hist, [list(r) for r in rows[:10]], 5)


def test_helpers(toy: tuple[AlmeidaSystem, InflowHistory]) -> None:
    sysm, hist = toy
    up = sysm.plants[0]
    assert reference_outflow(up, "zero", 7.0) == 0.0
    assert reference_outflow(up, "qmax", 7.0) == up.qmax
    assert reference_outflow(up, "mean", 7.0) == 7.0
    assert downstream_chain(sysm, 1) == [1, 2]
    segs = thermal_segments(sysm, 200.0, 2)
    assert [w for w, _ in segs] == [100.0, 100.0]
    # secant of c1 P + c2 P^2 over [0, 1] p.u. = c1 + c2, per MWh / 100
    assert segs[0][1] == pytest.approx((sysm.c1 + sysm.c2) / BASE_MVA)
    assert segs[1][1] > segs[0][1]
    assert stage_hours(1)[0] == 744.0 and stage_hours(2)[0] == 672.0
    assert sum(stage_hours(5)) == 8760.0
    incr, _ = incremental_inflows(sysm, hist, "natural", "keep")
    tot = total_mean_flow(sysm, incr)
    assert tot[2] == pytest.approx(sum(r[1] for r in hist.rows) / len(hist.rows))


def test_convert_default(toy: tuple[AlmeidaSystem, InflowHistory]) -> None:
    sysm, hist = toy
    res = convert(sysm, hist)
    plan = res.planning
    assert not find_schema_problems(json.loads(json.dumps(plan)))
    sim = plan["simulation"]
    assert len(sim["stage_array"]) == 12 and len(sim["block_array"]) == 12
    assert len(sim["scenario_array"]) == 2 == len(sim["scene_array"])
    assert len(sim["phase_array"]) == 12
    assert sim["scenario_array"][0]["name"] == "y2004"
    assert sum(s["probability_factor"] for s in sim["scenario_array"]) == pytest.approx(
        1
    )
    system = plan["system"]
    assert [r["name"] for r in system["reservoir_array"]] == ["rs_Upper_Dam"]
    res0 = system["reservoir_array"][0]
    assert res0["flow_conversion_rate"] == HM3_PER_M3S_HOUR
    up, low = sysm.plants
    kappa = [t["production_factor"] for t in system["turbine_array"]]
    # energy factor of the head reservoir = whole chain [MWh/hm3]
    assert res0["energy_equivalent_factor"] == pytest.approx(
        sum(kappa) / HM3_PER_M3S_HOUR, rel=1e-6
    )
    assert system["turbine_array"][1].get("junction_b") is None
    assert system["junction_array"][1]["drain"] is True
    assert system["waterway_array"][0]["junction_b"] == "j_Sao_Lower"
    rpf = system["reservoir_production_factor_array"][0]
    assert rpf["segments"][0]["slope"] == pytest.approx(up.produt * up.cv1)
    flows = system["flow_array"]
    assert flows[0]["discharge"][0][0] == flows[0]["discharge"][1][0]  # mean month 1
    assert len(system["generator_array"]) == 2 + 8
    opts = plan["options"]
    assert opts["method"] == "sddp" and opts["output_compression"] == "uncompressed"
    assert opts["sddp_options"]["cut_sharing_mode"] == "exchangeable"
    assert opts["model_options"]["scale_objective"] == 1000.0
    assert opts["model_options"]["spill_om_cost"] == 0.001
    assert res.summary["scenarios"] == 2
    assert res.summary["negative_incremental_inflows"] > 0
    assert res.summary["thermal_constant_cost_usd"] == pytest.approx(sysm.c0 * 8760)
    assert low.name in [p["name"] for p in res.summary["plants"]]


def test_convert_variants(toy: tuple[AlmeidaSystem, InflowHistory]) -> None:
    sysm, hist = toy
    two = convert(sysm, hist, ConvertOptions(phases="two-stage")).planning
    phases = two["simulation"]["phase_array"]
    assert [p["count_stage"] for p in phases] == [1, 11]
    assert two["options"]["sddp_options"]["cut_sharing_mode"] == "none"
    mono = convert(sysm, hist, ConvertOptions(method="monolithic")).planning
    assert mono["simulation"]["phase_array"] == [
        {"uid": 1, "first_stage": 0, "count_stage": 12}
    ]
    fixed = convert(
        sysm,
        hist,
        ConvertOptions(
            head_model="fixed",
            final_volume="initial",
            first_stage_inflow="scenario",
            max_scenarios=1,
            production_factor_mode="taylor",
            output_format="parquet",
            name="renamed",
        ),
    ).planning
    assert "reservoir_production_factor_array" not in fixed["system"]
    assert fixed["system"]["reservoir_array"][0]["efin"] == sysm.plants[0].v0
    assert len(fixed["simulation"]["scenario_array"]) == 1
    assert fixed["options"]["model_options"]["production_factor_mode"] == "taylor"
    assert "output_compression" not in fixed["options"]
    assert fixed["system"]["name"] == "renamed"
    with pytest.raises(ValueError, match="single"):
        convert(sysm, hist, ConvertOptions(phases="single"))


def test_convert_without_storage_or_waterways(
    toy: tuple[AlmeidaSystem, InflowHistory],
) -> None:
    sysm, hist = toy
    lone = AlmeidaSystem(
        name="lone",
        plants=(dataclasses.replace(sysm.plants[1], index=1),),
        c0=0.0,
        c1=1.0,
        c2=0.0,
        pd=10.0,
        factors=(1.0,) * 12,
    )
    lone_hist = InflowHistory(
        rows=tuple((r[1],) for r in hist.rows), first_month=5, first_year=2004
    )
    plan = convert(lone, lone_hist).planning
    assert "reservoir_array" not in plan["system"]
    assert "waterway_array" not in plan["system"]
    bad = AlmeidaSystem("bad", lone.plants, 0, 1, 0, 10, (1.0,) * 11)
    with pytest.raises(ValueError, match="factors"):
        convert(bad, lone_hist)
