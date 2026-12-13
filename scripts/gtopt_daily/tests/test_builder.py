# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Builder, resampling and PCP overlay on the synthetic base / week."""

from __future__ import annotations

import json
from datetime import date, datetime
from pathlib import Path

import numpy as np
import pandas as pd
import pyarrow.parquet as pq
import pytest

from gtopt_daily.base import block_stage_index, find_case_json, hourly_index, load_base
from gtopt_daily.builder import BuildOptions, build_case, set_phase0_cycle_close
from gtopt_daily.calendar import LayoutOptions, build_layout
from gtopt_daily.pcp_overlay import OverlayOptions, hourly_values
from gtopt_daily.resample import make_resampler, resample_frame
from gtopt_daily.tests.synth import write_base, write_pcp
from plp2gtopt.gtopt_writer import default_cascade_options

DAY = date(2026, 1, 5)


@pytest.fixture(name="base_dir")
def _base_dir(tmp_path: Path) -> Path:
    d = tmp_path / "base"
    write_base(d)
    return d


@pytest.fixture(name="pcp_dir")
def _pcp_dir(tmp_path: Path) -> Path:
    d = tmp_path / "pcp"
    write_pcp(d, DAY)
    return d


def _read(path: Path) -> pd.DataFrame:
    return pq.read_table(path).to_pandas()


def test_load_base(base_dir: Path) -> None:
    b = load_base(base_dir)
    assert b.origin == datetime(2026, 1, 1)
    assert b.end == datetime(2026, 5, 1)
    assert len(b.hour_block) == 24 * 120
    # 08:00 of Jan 1 is the day block (position 1) of stage 0
    assert b.hour_position[8] == 1 and b.hour_stage[8] == 0
    assert b.hour_stage[-1] == 3
    assert b.stage_uids() == [1, 2, 3, 4]


def test_find_case_json_errors(tmp_path: Path) -> None:
    (tmp_path / "x_state.json").write_text("{}")
    (tmp_path / "bad.json").write_text("{not json")
    (tmp_path / "other.json").write_text("[]")
    with pytest.raises(FileNotFoundError):
        find_case_json(tmp_path)


def test_hourly_index_errors() -> None:
    rows = {
        "year": np.array([2026, 2026]),
        "month": np.array([1, 1]),
        "day": np.array([1, 1]),
        "hour": np.array([1, 3]),
        "block": np.array([1, 1]),
    }
    with pytest.raises(ValueError, match="not contiguous"):
        hourly_index(rows, [1])
    rows["hour"] = np.array([1, 2])
    with pytest.raises(ValueError, match="unknown block"):
        hourly_index(rows, [7])
    with pytest.raises(ValueError, match="no stage"):
        block_stage_index(
            {
                "block_array": [{"uid": 1}, {"uid": 2}],
                "stage_array": [{"first_block": 0, "count_block": 1}],
            }
        )


def test_load_base_needs_block_hour_map(tmp_path: Path) -> None:
    d = tmp_path / "b"
    p = write_base(d)
    case = json.loads(p.read_text())
    del case["simulation"]["block_hour_map"]
    p.write_text(json.dumps(case))
    with pytest.raises(ValueError, match="block_hour_map"):
        load_base(d)


def test_resample_frame_rules(base_dir: Path) -> None:
    b = load_base(base_dir)
    lay = build_layout(DAY, b.origin, b.hour_position, LayoutOptions(mode="legacy"))
    rs = make_resampler(b, lay)
    # block-indexed, hour-weighted means
    dem = _read(base_dir / "Demand" / "lmax.parquet")
    out = resample_frame(dem, rs)
    # phase-0 hour 03:00 of day 1 -> night level 60, 12:00 -> day 100
    assert out.loc[out["block"] == 4, "value"].item() == pytest.approx(60.0)
    assert out.loc[out["block"] == 13, "value"].item() == pytest.approx(100.0)
    # a 7-hour week chunk 07:00..13:00: 1 h night + 6 h day
    wk_first = 7 * 24 + 1
    assert out.loc[out["block"] == wk_first + 1, "value"].item() == pytest.approx(
        (60.0 + 6 * 100.0) / 7
    )
    # splice week 2, typical day: block k = hour k of the 7 days
    sp = make_resampler(b, build_layout(DAY, b.origin, b.hour_position))
    dsp = resample_frame(dem, sp)
    assert dsp.loc[dsp["block"] == wk_first + 7, "value"].item() == pytest.approx(60.0)
    assert dsp.loc[dsp["block"] == wk_first + 12, "value"].item() == pytest.approx(
        100.0
    )
    # stage-indexed: value of the base stage holding the stage's last hour
    emax = resample_frame(_read(base_dir / "Reservoir" / "emax.parquet"), rs)
    n_st = len(lay.stages)
    assert len(emax) == n_st
    march = [i + 1 for i, s in enumerate(lay.stages) if s.start == datetime(2026, 3, 1)]
    assert emax.loc[emax["stage"] == march[0], "value"].item() == pytest.approx(950.0)
    # deterministic phase 0: both scenarios get the probability-weighted mean
    q = resample_frame(
        _read(base_dir / "Flow" / "discharge.parquet"), rs, {1: 0.5, 2: 0.5}
    )
    p0 = q[q["stage"] <= 7]
    assert set(p0["value"].round(9)) == {30.0}
    later = q[q["stage"] > 7]
    assert set(later["value"].round(9)) == {20.0, 40.0}
    # zero weights fall back to the plain mean
    q2 = resample_frame(_read(base_dir / "Flow" / "discharge.parquet"), rs, {})
    assert set(q2[q2["stage"] <= 7]["value"].round(9)) == {30.0}
    # tables without stage pass through; wide tables are rejected
    plain = pd.DataFrame({"uid": [1], "value": [3.0]})
    assert resample_frame(plain, rs) is plain
    with pytest.raises(ValueError, match="long layout"):
        resample_frame(pd.DataFrame({"stage": [1], "uid:1": [1.0]}), rs)
    with pytest.raises(ValueError, match="unknown block"):
        resample_frame(
            pd.DataFrame({"stage": [1], "block": [99], "uid": [1], "value": [1.0]}), rs
        )
    # integer values are rounded back to integers
    act = pd.DataFrame(
        {"stage": [1, 1, 1], "block": [1, 2, 3], "uid": [1, 1, 1], "value": [1, 0, 1]}
    )
    ai = resample_frame(act, rs)
    assert pd.api.types.is_integer_dtype(ai["value"])
    # a stage table with no matching stage gives an empty frame
    none = pd.DataFrame({"stage": [99], "uid": [1], "value": [1.0]})
    assert resample_frame(none, rs).empty


def test_build_without_pcp(base_dir: Path, tmp_path: Path) -> None:
    out = tmp_path / "out"
    rep = build_case(base_dir, out, DAY, None, BuildOptions())
    case = json.loads((out / "daily_20260105.json").read_text())
    sim = case["simulation"]
    kinds = [r["kind"] for r in rep["layout"]]
    # splice: phase 1 = week Jan 12-18 + bridge Jan 19 - Feb 1, then months
    assert kinds == ["uc_day", "week", "month", "month", "month"]
    assert len(sim["stage_array"]) == 7 + 2 + 3
    assert sim["phase_array"][1]["count_stage"] == 2
    assert sim["phase_array"][0]["apertures"] == []
    assert sim["phase_array"][1]["apertures"] == [1, 2]
    assert all(s.get("chronological") for s in sim["stage_array"][:7])
    assert "chronological" not in sim["stage_array"][7]
    assert sum(b["duration"] for b in sim["block_array"]) == 24 * (120 - 4)
    assert case["options"]["method"] == "cascade"
    levels = case["options"]["cascade_options"]["level_array"]
    assert [lv["model_options"]["continuous_phases"] for lv in levels] == [
        "all",
        "all",
        "all",
        "all",
        "1:",
    ]
    fc = case["system"]["future_cost_array"][0]
    assert fc["cut_splice"] == "auto"
    assert fc["cut_scale"] == pytest.approx(1.0)
    assert "cut_pv_offset_hours" not in fc
    assert any("identity splice" in n for n in rep["notes"])
    assert (out / "boundary_cuts.csv").exists()
    assert not (out / "README.md").exists()
    bhm = _read(out / "BlockHourMap" / "block_hour_map.parquet")
    assert len(bhm) == 24 * 116 and bhm["block"].max() == len(sim["block_array"])
    assert any("no PCP week" in n for n in rep["notes"])
    with pytest.raises(FileExistsError):
        build_case(base_dir, out, DAY, None, BuildOptions())
    rep2 = build_case(
        base_dir,
        out,
        DAY,
        None,
        BuildOptions(force=True, method="sddp", layout=LayoutOptions(horizon_months=2)),
    )
    case = json.loads((out / "daily_20260105.json").read_text())
    assert case["options"]["method"] == "sddp"
    assert case["options"]["model_options"]["continuous_phases"] == "1:"
    assert "future_cost_array" not in case["system"]
    assert rep2["dropped_tail_hours"] > 0
    with pytest.raises(ValueError, match="method"):
        build_case(base_dir, out, DAY, None, BuildOptions(force=True, method="x"))


def test_build_with_pcp_overlay(base_dir: Path, pcp_dir: Path, tmp_path: Path) -> None:
    out = tmp_path / "out"
    rep = build_case(base_dir, out, DAY, pcp_dir, BuildOptions(name="t"))
    case = json.loads((out / "t.json").read_text())
    ov = rep["overlay"]
    maps = ov["name_maps"]
    assert maps["generator"]["matched"] == 3  # G_TH, G_PK, g_hy (normalised)
    assert maps["generator"]["unmatched_source"] == ["G_BAD", "PCP_ONLY_GEN"]
    assert maps["reservoir"]["by_rule"] == {"normalised": 1}
    assert maps["bus"]["unmatched_source"] == ["pcp_only_bus"]
    # initial volume: 6000 (m3/s*day) * 0.0036 / (1/24) = 518.4 hm3
    rsv = case["system"]["reservoir_array"][0]
    assert rsv["eini"] == pytest.approx(518.4)
    # commitment copied onto the base generator, schedule in parquet
    com = case["system"]["commitment_array"]
    assert len(com) == 1 and com[0]["generator"] == 1 and com[0]["pmin"] == "pmin"
    assert "fixed_status" not in com[0]
    pmin = _read(out / "Commitment" / "pmin.parquet")
    assert len(pmin) == 168 and pmin["stage"].max() == 7
    assert ov["counts"]["commitments_unmapped"] == 1
    # PCP availability replaces phase-0 pmax of mapped generators
    pmax = _read(out / "Generator" / "pmax.parquet")
    p0 = pmax[(pmax["uid"] == 1) & (pmax["stage"] <= 7)]
    assert set(p0["value"]) == {90.0}
    assert set(pmax[(pmax["uid"] == 1) & (pmax["stage"] > 7)]["value"]) == {100.0}
    # demand scaled to the PCP hourly total (load_b1 + 5 MW elsewhere)
    dem = _read(out / "Demand" / "lmax.parquet")
    pcp = json.loads((pcp_dir / "pcp.json").read_text())
    tot = np.array(pcp["system"]["demand_array"][0]["lmax"][0]) + 5.0
    got = dem[dem["stage"] <= 7].sort_values("block")["value"].to_numpy()
    assert got == pytest.approx(tot)
    conflicts = {c["item"]: c for c in ov["conflicts"]}
    assert "generator bus differs (PCP vs base)" in conflicts
    assert conflicts["phase-0 system load"]["ratio"] > 0
    assert any("scalar base pmax" in n for n in ov["notes"])
    assert any("short schedule" in n for n in ov["notes"])


def test_overlay_inflows_and_modes(
    base_dir: Path, pcp_dir: Path, tmp_path: Path
) -> None:
    out = tmp_path / "out"
    opts = BuildOptions(
        overlay=OverlayOptions(
            demand="plp",
            inflows="pcp",
            pmax="plp",
            commitments=False,
            initial_states=False,
        )
    )
    rep = build_case(base_dir, out, DAY, pcp_dir, opts)
    q = _read(out / "Flow" / "discharge.parquet")
    assert set(q[q["stage"] <= 7]["value"]) == {25.0}
    assert rep["overlay"]["counts"]["phase0_inflows_overlaid"] == 1
    case = json.loads((out / "daily_20260105.json").read_text())
    assert "commitment_array" not in case["system"]
    dem = _read(out / "Demand" / "lmax.parquet")
    assert dem[dem["stage"] <= 7]["value"].max() == pytest.approx(120.0)
    with pytest.raises(ValueError, match="mode"):
        build_case(
            base_dir,
            out,
            DAY,
            pcp_dir,
            BuildOptions(force=True, overlay=OverlayOptions(demand="x")),
        )


def test_overlay_requires_hourly_pcp(base_dir: Path, tmp_path: Path) -> None:
    pcp = tmp_path / "pcp_short"
    write_pcp(pcp, DAY, n_hours=48)
    with pytest.raises(ValueError, match="one-hour blocks"):
        build_case(base_dir, tmp_path / "o", DAY, pcp, BuildOptions())


def test_hourly_values() -> None:
    assert hourly_values(None, 3) is None
    assert hourly_values(True, 3) is None
    assert hourly_values("file", 3) is None
    assert list(hourly_values(2.0, 3)) == [2.0, 2.0, 2.0]  # type: ignore[arg-type]
    assert list(hourly_values([1, 2, 3, 4], 3)) == [1, 2, 3]  # type: ignore[arg-type]
    assert list(hourly_values([[1, 2], [3]], 3)) == [1, 2, 3]  # type: ignore[arg-type]
    assert hourly_values([1], 3) is None
    assert hourly_values({"a": 1}, 3) is None


def test_emissions_from_pcp_fuels(tmp_path: Path) -> None:
    base = tmp_path / "base"
    write_base(base)
    pcp = tmp_path / "pcp"
    write_pcp(pcp, date(2026, 1, 5))
    out = tmp_path / "out"
    rep = build_case(
        base, out, date(2026, 1, 5), pcp, BuildOptions(emission_price=35.0)
    )
    em = rep["emissions"]
    # G_TH: 0.4 t/MWh * 25 GJ/t * 0.1 tCO2/GJ = 1.0 t/MWh (+ CH4 weighted)
    assert em["co2e_rate_t_per_mwh"]["G_TH"] == pytest.approx(1.0 + 27.9 * 1e-05)
    assert em["pcp_units_unmapped"] == ["PCP_ONLY_GEN"]
    assert em["sources"] == 2  # so2 is not in the zone
    data = json.loads((out / "daily_20260105.json").read_text(encoding="utf-8"))
    zone = data["system"]["emission_zone_array"][0]
    assert zone["price"] == pytest.approx(35.0)
    assert {s["emission"] for s in data["system"]["emission_source_array"]} == {
        "co2",
        "ch4",
    }
    out2 = tmp_path / "out2"
    rep2 = build_case(base, out2, date(2026, 1, 5), pcp, BuildOptions())
    data2 = json.loads((out2 / "daily_20260105.json").read_text(encoding="utf-8"))
    assert "price" not in data2["system"]["emission_zone_array"][0]
    assert rep2["emissions"]["price_usd_per_tco2e"] is None
    out3 = tmp_path / "out3"
    rep3 = build_case(base, out3, date(2026, 1, 5), pcp, BuildOptions(emissions=False))
    assert "emissions" not in rep3


def test_emission_weights_default_without_pcp_zone() -> None:
    from gtopt_daily.emissions import (  # pylint: disable=import-outside-toplevel
        DEFAULT_WEIGHTS,
        add_emissions,
    )
    from gtopt_daily.names import match_names  # pylint: disable=import-outside-toplevel

    pcp_sys = {
        "fuel_array": [
            {
                "name": "gas",
                "heat_content": 1.0,
                "emission_factors": [{"emission": "n2o", "combustion": 0.001}],
            }
        ],
        "generator_array": [{"name": "U", "fuel": "gas", "heat_rate": 10.0}],
    }
    system: dict = {}
    rep = add_emissions(system, pcp_sys, match_names("generator", ["U"], ["U"]), None)
    assert rep["weights"] == DEFAULT_WEIGHTS
    assert rep["co2e_rate_t_per_mwh"]["U"] == pytest.approx(273.0 * 0.01)


def test_phase0_cycle_close_on_batteries() -> None:
    """no per-day close on the PCP-week stages, default afterwards."""
    system = {
        "battery_array": [
            {"uid": 1, "name": "B"},
            {
                "uid": 2,
                "name": "STATE",
                "daily_cycle": False,
                "use_state_variable": True,
            },
            {"uid": 3, "name": "USV", "use_state_variable": True},
        ]
    }
    assert set_phase0_cycle_close(system, 7, "week") == 1
    assert system["battery_array"][0]["cycle_close"] == ["none"] * 6 + ["le"]
    assert set_phase0_cycle_close(system, 7, "none") == 1
    assert system["battery_array"][0]["cycle_close"] == ["none"] * 7
    assert "cycle_close" not in system["battery_array"][1]
    assert "cycle_close" not in system["battery_array"][2]
    other = {"battery_array": [{"uid": 1, "name": "B"}]}
    assert set_phase0_cycle_close(other, 7, "equal") == 0
    assert set_phase0_cycle_close(other, 7, None) == 0
    assert set_phase0_cycle_close(other, 0, "none") == 0
    assert "cycle_close" not in other["battery_array"][0]
    assert set_phase0_cycle_close(other, 2, "le") == 1
    assert other["battery_array"][0]["cycle_close"] == ["le", "le"]
    with pytest.raises(ValueError, match="cycle close"):
        set_phase0_cycle_close(other, 2, "bogus")


def test_build_reports_cycle_close(
    base_dir: Path, pcp_dir: Path, tmp_path: Path
) -> None:
    rep = build_case(base_dir, tmp_path / "o", DAY, pcp_dir, BuildOptions(name="t"))
    assert rep["battery_cycle_close"] == {"phase0": "week", "stages": 7, "batteries": 0}
    rep = build_case(
        base_dir,
        tmp_path / "o2",
        DAY,
        pcp_dir,
        BuildOptions(name="t", phase0_cycle_close=None),
    )
    assert rep["battery_cycle_close"]["phase0"] == "equal"


def test_social_costs_on_the_daily_case(tmp_path: Path) -> None:
    base = tmp_path / "base"
    write_base(base)
    pcp = tmp_path / "pcp"
    write_pcp(pcp, DAY)
    communes = tmp_path / "communes.csv"
    communes.write_text("generator,commune\nG_TH,Mejillones\n", encoding="utf-8")
    out = tmp_path / "out"
    opts = BuildOptions(
        carbon_price_schedule="psc-cl",
        local_pollutants="green-tax",
        commune_map=communes,
    )
    assert opts.social_costs_on()
    rep = build_case(base, out, DAY, pcp, opts)
    soc = rep["social_costs"]
    # The case year (2026) prices every stage of the January case.
    assert soc["carbon_price_by_year"] == {"2026": pytest.approx(78.8, abs=0.05)}
    assert soc["generators_priced"] == 1
    data = json.loads((out / "daily_20260105.json").read_text(encoding="utf-8"))
    zones = {z["name"]: z for z in data["system"]["emission_zone_array"]}
    # One year in the whole case: the schedule collapses to a scalar.
    assert zones["global_ghg"]["price"] == pytest.approx(78.8, abs=0.05)
    so2 = {
        s["name"]: s
        for s in data["system"]["emission_source_array"]
        if s["name"].endswith("_local")
    }
    # G_TH has no fuel in the base: the rate comes from the PCP unit.
    assert so2["G_TH_so2_local"]["zone"] == "local_so2_mejillones"
    assert so2["G_TH_so2_local"]["rate"] > 0.0
    assert "fuel" not in next(
        g for g in data["system"]["generator_array"] if g["name"] == "G_TH"
    )
    # Off by default: no social section.
    rep_off = build_case(base, tmp_path / "off", DAY, pcp, BuildOptions())
    assert "social_costs" not in rep_off


def test_social_costs_needs_accounting_and_map(tmp_path: Path) -> None:
    base = tmp_path / "base"
    write_base(base)
    pcp = tmp_path / "pcp"
    write_pcp(pcp, DAY)
    with pytest.raises(ValueError, match="emission accounting"):
        build_case(
            base,
            tmp_path / "a",
            DAY,
            None,
            BuildOptions(carbon_price_schedule="constant"),
        )
    with pytest.raises(ValueError, match="commune-map"):
        build_case(
            base,
            tmp_path / "b",
            DAY,
            pcp,
            BuildOptions(local_pollutants="green-tax"),
        )
    rep = build_case(
        base,
        tmp_path / "c",
        DAY,
        pcp,
        BuildOptions(
            carbon_price_schedule="constant",
            emission_price=50.0,
            price_start_year=2030,
            social_costs_file=None,
        ),
    )
    assert set(rep["social_costs"]["carbon_price_by_year"].values()) == {50.0}


def test_unit_fuels_first_mapped_unit() -> None:
    from gtopt_daily.emissions import unit_fuels  # pylint: disable=import-outside-toplevel
    from gtopt_daily.names import NameMap  # pylint: disable=import-outside-toplevel

    pcp = {
        "fuel_array": [{"name": "c", "heat_content": 2.0}],
        "generator_array": [
            {"name": "B", "fuel": "c", "heat_rate": 3.0},
            {"name": "A", "fuel": "c", "heat_rate": 1.0},
            {"name": "C", "fuel": "c", "heat_rate": [1.0]},
            {"name": "D", "fuel": "none", "heat_rate": 1.0},
            {"name": "E", "fuel": "c", "heat_rate": 1.0},
        ],
    }
    gmap = NameMap("generator", mapping={"A": "G", "B": "G", "C": "H", "D": "I"})
    assert unit_fuels(pcp, gmap) == {"G": ({"name": "c", "heat_content": 2.0}, 1.0)}


def _levels(case: dict) -> list[dict]:
    return case["options"]["cascade_options"]["level_array"]


def test_default_levels_stop_on_convergence(base_dir: Path, tmp_path: Path) -> None:
    """No iteration cap by default: gtopt's convergence criteria decide."""
    out = tmp_path / "conv"
    rep = build_case(base_dir, out, DAY, None, BuildOptions())
    case = json.loads((out / "daily_20260105.json").read_text())
    # the synthetic base carries sddp_options.max_iterations = 5: dropped
    assert "max_iterations" not in case["options"].get("sddp_options", {})
    *lp, l1 = _levels(case)
    assert all("max_iterations" not in lv.get("sddp_options", {}) for lv in lp)
    assert "max_iterations" not in l1["sddp_options"]
    assert l1["sddp_options"]["min_iterations"] == 1
    assert any(
        "plp2gtopt LP levels (warmup, uninodal, transport, full_network) stop on "
        "gtopt convergence criteria"
        in n
        and "L1_week1_mip on gtopt convergence criteria" in n
        for n in rep["notes"]
    )


def test_default_lp_levels_are_the_plp_cascade(base_dir: Path, tmp_path: Path) -> None:
    """The standard plp2gtopt cascade (1 -> 4 -> 8 -> all apertures), then the MIP."""
    out = tmp_path / "plp"
    build_case(base_dir, out, DAY, None, BuildOptions())
    levels = _levels(json.loads((out / "daily_20260105.json").read_text()))
    assert [lv["name"] for lv in levels] == [
        "warmup",
        "uninodal",
        "transport",
        "full_network",
        "L1_week1_mip",
    ]
    assert [lv["uid"] for lv in levels] == [1, 2, 3, 4, 5]
    assert [lv["sddp_options"].get("num_apertures") for lv in levels[:4]] == [
        1,
        4,
        8,
        None,
    ]
    assert all(lv["model_options"]["continuous_phases"] == "all" for lv in levels[:4])
    assert levels[2]["model_options"]["use_single_bus"] is False
    assert levels[4]["model_options"] == {"continuous_phases": "1:"}
    assert levels[4]["transition"]["inherit_cuts_missing_key"] == "skip_cut"
    # same levels as plp2gtopt -M cascade writes (minus the caps)
    ref = default_cascade_options({}, {})["level_array"]
    assert [lv["name"] for lv in ref] == [lv["name"] for lv in levels[:4]]


def test_single_lp_level_layout(base_dir: Path, tmp_path: Path) -> None:
    """--sddp-levels single keeps the old one-LP-level layout."""
    out = tmp_path / "single"
    rep = build_case(base_dir, out, DAY, None, BuildOptions(sddp_levels="single"))
    l0, l1 = _levels(json.loads((out / "daily_20260105.json").read_text()))
    assert l0 == {
        "uid": 1,
        "name": "L0_lp",
        "model_options": {"continuous_phases": "all"},
    }
    assert l1["uid"] == 2 and l1["name"] == "L1_week1_mip"
    assert any("L0_lp stop on gtopt convergence criteria" in n for n in rep["notes"])
    with pytest.raises(ValueError, match="sddp levels"):
        build_case(
            base_dir, tmp_path / "bad", DAY, None, BuildOptions(sddp_levels="nope")
        )


def test_fixed_iteration_caps_on_request(base_dir: Path, tmp_path: Path) -> None:
    """--lp-iterations / --mip-iterations keep the fixed-count behaviour."""
    out = tmp_path / "fixed"
    rep = build_case(
        base_dir, out, DAY, None, BuildOptions(lp_iterations=30, mip_iterations=3)
    )
    case = json.loads((out / "daily_20260105.json").read_text())
    *lp, l1 = _levels(case)
    assert [lv["sddp_options"]["max_iterations"] for lv in lp] == [30] * 4
    assert l1["sddp_options"]["max_iterations"] == 3
    assert "max_iterations" not in case["options"].get("sddp_options", {})
    assert any("fixed 30 iterations" in n and "fixed 3" in n for n in rep["notes"])
    # the LP levels converging, the MIP level capped
    out2 = tmp_path / "mixed"
    build_case(
        base_dir,
        out2,
        DAY,
        None,
        BuildOptions(mip_iterations=2, sddp_levels="single"),
    )
    l0, l1 = _levels(json.loads((out2 / "daily_20260105.json").read_text()))
    assert "sddp_options" not in l0
    assert l1["sddp_options"] == {"min_iterations": 1, "max_iterations": 2}


def test_sddp_method_iteration_cap(base_dir: Path, tmp_path: Path) -> None:
    out = tmp_path / "sddp"
    rep = build_case(base_dir, out, DAY, None, BuildOptions(method="sddp"))
    opts = json.loads((out / "daily_20260105.json").read_text())["options"]
    assert "max_iterations" not in opts.get("sddp_options", {})
    assert any("sddp stops on gtopt convergence criteria" in n for n in rep["notes"])
    out2 = tmp_path / "sddp_fixed"
    rep2 = build_case(
        base_dir, out2, DAY, None, BuildOptions(method="sddp", lp_iterations=7)
    )
    opts = json.loads((out2 / "daily_20260105.json").read_text())["options"]
    assert opts["sddp_options"]["max_iterations"] == 7
    assert any("sddp stops on fixed 7 iterations" in n for n in rep2["notes"])


def test_resample_inline_schedules(base_dir: Path) -> None:
    from gtopt_daily.resample import (  # pylint: disable=import-outside-toplevel
        resample_inline,
        resample_inline_system,
    )

    b = load_base(base_dir)
    lay = build_layout(DAY, b.origin, b.hour_position)
    rs = make_resampler(b, lay)
    stages = b.simulation["stage_array"]
    dem = _read(base_dir / "Demand" / "lmax.parquet")
    uid = int(dem["uid"].iloc[0])
    sub = dem[dem["uid"] == uid]
    # the same values inline as [stage][block] resample like the file
    inline = [
        [
            float(
                sub.loc[sub["block"] == int(st["first_block"]) + k + 1, "value"].mean()
            )
            for k in range(int(st["count_block"]))
        ]
        for st in stages
    ]
    got = resample_inline(inline, rs, b)
    assert got is not None
    ref = resample_frame(sub[["stage", "block", "value"]], rs)
    flat = [v for row in got for v in row]
    assert len(flat) == rs.n_new_blocks == len(ref)
    assert flat == pytest.approx(ref.sort_values("block")["value"].tolist())
    # one value per stage -> one per new stage
    per_stage = [float(i) for i in range(len(stages))]
    assert resample_inline(per_stage, rs, b) == [float(s) for s in rs.stage_source]
    # anything else untouched
    assert resample_inline([1.0, 2.0], rs, b) is None
    assert resample_inline("fmax", rs, b) is None
    sys_ = {"flow_right_array": [{"name": "r", "fmax": inline, "fcost": 3.0}]}
    assert resample_inline_system(sys_, rs, b) == ["flow_right_array:r.fmax"]
    assert len(sys_["flow_right_array"][0]["fmax"]) == len(lay.stages)
