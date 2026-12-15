# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Market presets and the final-output analyses of run_gtopt (_postproc).

The analysis tests use the output of a tiny 3-bus case, written here as
gtopt streams (the values of a real HiGHS solve of :data:`MKT3B`; the
integration tests at the end re-solve it with the built gtopt):

* coal @ b1, 20 USD/MWh, 1.0 tCO2/MWh; gas @ b2, 50 USD/MWh, 0.4 tCO2/MWh;
* line b1-b2 100 MW, b2-b3 300 MW; demand b2 60 / 110 MW, b3 20 / 40 MW.

Hour 1 (80 MW): coal alone, every bus at 20 USD/MWh, coal marginal.
Hour 2 (150 MW): b1-b2 binds; coal 100 MW sets b1 (20 USD/MWh), gas
50 MW sets b2 and b3 (50 USD/MWh).  Emissions 80 t and 100 + 20 = 120 t;
average 80/80 = 1.0 and 120/150 = 0.8 tCO2/MWh; marginal emissions 1.0
everywhere in hour 1, 1.0 at b1 and 0.4 at b2 / b3 in hour 2.
"""

from __future__ import annotations

import copy
import json
import shutil
import subprocess
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_shared.gtopt_binary import find_gtopt_binary
from run_gtopt import _postproc as pp
from run_gtopt import main as main_mod

REPO = Path(__file__).resolve().parents[3]

MKT3B: dict[str, Any] = {
    "options": {
        "model_options": {
            "use_single_bus": False,
            "use_kirchhoff": True,
            "scale_objective": 1,
            "demand_fail_cost": 1000,
        }
    },
    "simulation": {
        "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
        "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
        "scenario_array": [{"uid": 1, "probability_factor": 1}],
    },
    "system": {
        "name": "mkt3b",
        "bus_array": [
            {"uid": 1, "name": "b1"},
            {"uid": 2, "name": "b2"},
            {"uid": 3, "name": "b3"},
        ],
        "line_array": [
            {"uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
             "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100},
            {"uid": 2, "name": "l23", "bus_a": "b2", "bus_b": "b3",
             "reactance": 0.1, "tmax_ab": 300, "tmax_ba": 300},
        ],
        "generator_array": [
            {"uid": 1, "name": "coal", "bus": "b1", "gcost": 20, "pmax": 200,
             "capacity": 200},
            {"uid": 2, "name": "gas", "bus": "b2", "gcost": 50, "pmax": 200,
             "capacity": 200},
        ],
        "demand_array": [
            {"uid": 1, "name": "d2", "bus": "b2", "lmax": [[60.0, 110.0]]},
            {"uid": 2, "name": "d3", "bus": "b3", "lmax": [[20.0, 40.0]]},
        ],
        "emission_array": [{"uid": 1, "name": "co2"}],
        "emission_zone_array": [{"uid": 1, "name": "sys", "emission": "co2"}],
        "emission_source_array": [
            {"uid": 1, "name": "coal_co2", "generator": "coal", "zone": "sys",
             "emission": "co2", "rate": 1.0},
            {"uid": 2, "name": "gas_co2", "generator": "gas", "zone": "sys",
             "emission": "co2", "rate": 0.4},
        ],
    },
}  # fmt: skip

#: stream -> [(block, uid, value)] of the HiGHS solve (zeros omitted).
STREAMS: dict[str, list[tuple[int, int, float]]] = {
    "Bus/balance_dual": [
        (1, 1, 20.0), (2, 1, 20.0), (1, 2, 20.0), (2, 2, 50.0),
        (1, 3, 20.0), (2, 3, 50.0),
    ],
    "Bus/theta_sol": [(1, 2, -8.0), (2, 2, -10.0), (1, 3, -10.0), (2, 3, -14.0)],
    "Demand/load_sol": [(1, 1, 60.0), (2, 1, 110.0), (1, 2, 20.0), (2, 2, 40.0)],
    "EmissionSource/emissions_sol": [(1, 1, 80.0), (2, 1, 100.0), (2, 2, 20.0)],
    "EmissionSource/rate_sol": [(1, 1, 1.0), (2, 1, 1.0), (1, 2, 0.4), (2, 2, 0.4)],
    "Generator/generation_cost": [(1, 2, 30.0)],
    "Generator/generation_sol": [(1, 1, 80.0), (2, 1, 100.0), (2, 2, 50.0)],
    "Generator/srmc_sol": [(1, 1, 20.0), (2, 1, 20.0), (1, 2, 50.0), (2, 2, 50.0)],
    "Line/flow_cost": [(2, 1, -30.0)],
    "Line/flow_sol": [(1, 1, 80.0), (2, 1, 100.0), (1, 2, 20.0), (2, 2, 40.0)],
}  # fmt: skip


def write_output(out: Path, planning: dict, streams: dict | None = None) -> Path:
    """A gtopt output directory with *streams* and ``planning.json``."""
    out.mkdir(parents=True, exist_ok=True)
    for stem, rows in (STREAMS if streams is None else streams).items():
        path = out / f"{stem}.parquet"
        path.parent.mkdir(parents=True, exist_ok=True)
        pd.DataFrame(
            {
                "scenario": [1] * len(rows),
                "stage": [1] * len(rows),
                "block": [r[0] for r in rows],
                "uid": [r[1] for r in rows],
                "value": [float(r[2]) for r in rows],
            }
        ).to_parquet(path, index=False)
    planning_json = out / "planning.json"
    planning_json.write_text(json.dumps(planning), encoding="utf-8")
    return planning_json


@pytest.fixture(name="mkt3b_out")
def _mkt3b_out(tmp_path: Path) -> Path:
    out = tmp_path / "out"
    write_output(out, MKT3B)
    return out


def _run(out: Path, analyses: set[str], market: str = "default", **kw: Any):
    return pp.run_final_postproc(
        out,
        out / "planning.json",
        analyses=analyses,
        preset=pp.resolve_market(market),
        **kw,
    )


def _cell(df: pd.DataFrame, **keys: Any) -> pd.Series:
    mask = pd.Series(True, index=df.index)
    for key, value in keys.items():
        mask &= df[key] == value
    rows = df[mask]
    assert len(rows) == 1, (keys, rows)
    return rows.iloc[0]


# ---------------------------------------------------------------------------
# Presets
# ---------------------------------------------------------------------------


def test_presets_map_to_pricing_modes() -> None:
    expected = {
        "default": "fixed",
        "cl": "fixed",
        "pe": "fixed",
        "bo": "fixed",
        "pjm": "fast_start",
        "nyiso": "fast_start",
        "ercot": "fixed",
    }
    assert {k: p.pricing_mode for k, p in pp.MARKET_PRESETS.items()} == expected
    # Only the Chilean convention reports the CMg with its marginal unit,
    # which turns the (costly) marginal-unit analysis on by default.
    assert {k for k, p in pp.MARKET_PRESETS.items() if pp.MARGINAL in p.analyses} == {
        "cl"
    }
    assert pp.MARKET_PRESETS["cl"].cmg_source == "marginal_unit"
    # Every non-default preset cites its market rule.
    for name, preset in pp.MARKET_PRESETS.items():
        assert name == "default" or preset.sources, name
        assert all(s.startswith("https://") for s in preset.sources)


def test_presets_match_the_cpp_price_convention_table() -> None:
    """The names and modes of PriceConvention (pricing_mode.hpp)."""
    header = (REPO / "include/gtopt/pricing_mode.hpp").read_text(encoding="utf-8")
    for name, preset in pp.MARKET_PRESETS.items():
        assert f'{{.name = "{name}"' in header, name
        for alias in preset.aliases:
            assert f'{{.name = "{alias}"' in header, alias
    block = header.split("convention_pricing_mode(")[1].split("return fallback")[0]
    fast = block.split("return PricingMode::fast_start")[0]
    for name, preset in pp.MARKET_PRESETS.items():
        if name == "default":
            continue
        case = f"PriceConvention::{name}:"
        assert case in block, name
        assert (case in fast) == (preset.pricing_mode == "fast_start"), name


def test_resolve_market() -> None:
    assert pp.resolve_market(None).name == "default"
    assert pp.resolve_market(" CHILE ").name == "cl"
    assert pp.resolve_market("peru").name == "pe"
    assert pp.resolve_market("bolivia").name == "bo"
    assert pp.resolve_market("PJM").pricing_mode == "fast_start"
    with pytest.raises(ValueError, match="not supported"):
        pp.resolve_market("aemo")
    with pytest.raises(ValueError, match="unknown market"):
        pp.resolve_market("mars")
    names = pp.market_names()
    assert "chile" in names and "nyiso" in names and "aemo" not in names


def test_market_table_lists_presets_and_unsupported() -> None:
    table = pp.market_table()
    for name in pp.MARKET_PRESETS:
        assert f"\n{name} " in table
    assert "not supported: sem" in table
    assert "marginal,cmg,emissions" in table  # cl


@pytest.mark.parametrize(
    ("market", "pricing", "extra", "expected"),
    [
        ("default", None, [], []),
        ("pjm", None, [], ["--price-convention", "pjm"]),
        ("cl", "relaxed", [], ["--price-convention", "cl", "--pricing-mode", "relaxed"]),
        ("pjm", None, ["--price-convention", "nyiso"], []),
        ("pjm", None, ["--price-convention=nyiso"], []),
        ("pjm", None, ["--set", "model_options.price_convention=cl"], []),
        ("pjm", None, ["--set=model_options.price_convention=cl"], []),
        ("default", "fixed", ["--pricing-mode", "relaxed"], []),
        ("default", "fixed", ["--set", "model_options.pricing_mode=relaxed"], []),
        # A bare key that is not a --set value does not count.
        ("pjm", None, ["model_options.price_convention=cl"], ["--price-convention", "pjm"]),
    ],
)  # fmt: skip
def test_gtopt_market_args(
    market: str, pricing: str | None, extra: list[str], expected: list[str]
) -> None:
    preset = pp.resolve_market(market)
    assert pp.gtopt_market_args(preset, pricing, extra) == expected


def test_parse_postproc() -> None:
    default = pp.resolve_market("default")
    assert pp.parse_postproc(None, default) == {"cmg", "emissions"}
    assert pp.parse_postproc(None, pp.resolve_market("cl")) == {
        "cmg",
        "emissions",
        "marginal",
    }
    assert pp.parse_postproc("all", default) == set(pp.ANALYSES)
    assert pp.parse_postproc("none", default) == set()
    assert pp.parse_postproc("all,none,cmg", default) == {"cmg"}
    assert pp.parse_postproc(" Marginal , ,emissions", default) == {
        "marginal",
        "emissions",
    }
    with pytest.raises(ValueError, match="unknown --postproc"):
        pp.parse_postproc("cmg,bogus", default)


def test_effective_pricing_mode() -> None:
    def planning(**mo: str) -> dict:
        return {"options": {"model_options": mo}}

    assert pp.effective_pricing_mode(planning(), "relaxed") == "relaxed"
    assert pp.effective_pricing_mode(planning(pricing_mode="fast-start")) == (
        "fast_start"
    )
    assert pp.effective_pricing_mode(planning(price_convention="nyiso")) == (
        "fast_start"
    )
    assert pp.effective_pricing_mode(
        planning(price_convention="pjm", pricing_mode="fixed")
    ) == ("fixed")
    assert pp.effective_pricing_mode(planning(price_convention="bogus")) == "fixed"
    assert pp.effective_pricing_mode({}) == "fixed"


def test_pricing_summary(tmp_path: Path) -> None:
    assert pp.pricing_summary(tmp_path) is None
    (tmp_path / "pricing.csv").write_text(
        "scene,phase,pricing_mode,applied_mode,fallback,attempted,"
        "relaxed_columns,pinned_columns,status,reason\n",
        encoding="utf-8",
    )
    assert pp.pricing_summary(tmp_path) is None
    (tmp_path / "pricing.csv").write_text(
        "scene,phase,pricing_mode,applied_mode,fallback,attempted,"
        "relaxed_columns,pinned_columns,status,reason\n"
        '0,0,fast_start,fast_start,0,1,2,2,0,""\n'
        '0,1,fast_start,fixed,1,1,0,4,3,"infeasible"\n',
        encoding="utf-8",
    )
    line = pp.pricing_summary(tmp_path)
    assert line == (
        "pricing LP: applied fast_start,fixed in 2 MIP cell(s), 1 fallback(s) to fixed"
    )


# ---------------------------------------------------------------------------
# Analyses on the 3-bus output
# ---------------------------------------------------------------------------


def test_cmg_analysis(mkt3b_out: Path) -> None:
    report = _run(mkt3b_out, {"cmg"})
    assert report is not None and not report.warnings
    cmg = pd.read_parquet(mkt3b_out / "postproc" / "cmg.parquet")
    prices = {(r.block, r.bus): r.cmg_mean for r in cmg.itertuples()}
    assert prices == {
        (1, "b1"): 20.0, (1, "b2"): 20.0, (1, "b3"): 20.0,
        (2, "b1"): 20.0, (2, "b2"): 50.0, (2, "b3"): 50.0,
    }  # fmt: skip
    by_bus = pd.read_parquet(mkt3b_out / "postproc" / "cmg_by_bus.parquet")
    assert _cell(by_bus, bus="b2").cmg_max == pytest.approx(50.0)
    assert report.data["cmg"]["negative_cells"] == 0
    assert report.data["cmg"]["mean_usd_per_mwh"] == pytest.approx(30.0)
    assert any("USD/MWh" in line for line in report.lines)
    summary = json.loads((mkt3b_out / "postproc" / "summary.json").read_text())
    assert summary["market"] == "default" and summary["pricing_mode"] == "fixed"


def test_cmg_stage_level_and_negative_prices_kept(tmp_path: Path) -> None:
    streams = dict(STREAMS)
    streams["Bus/balance_dual"] = [
        (1, 1, -5.0), (2, 1, 15.0), (1, 2, 10.0), (2, 2, 30.0),
        (1, 3, 10.0), (2, 3, 30.0),
    ]  # fmt: skip
    planning = copy.deepcopy(MKT3B)
    planning["simulation"]["block_array"][1]["duration"] = 3
    write_output(tmp_path, planning, streams)
    report = _run(tmp_path, {"cmg"}, cmg_level="stage")
    assert report is not None
    cmg = pd.read_parquet(tmp_path / "postproc" / "cmg.parquet")
    b1 = _cell(cmg, bus="b1")
    # Hour-weighted stage mean: (-5·1 + 15·3) / 4 = 10.
    assert b1.cmg_mean == pytest.approx(10.0)
    report = _run(tmp_path, {"cmg"})
    assert report is not None
    assert report.data["cmg"]["negative_cells"] == 1
    assert report.data["cmg"]["min_usd_per_mwh"] == pytest.approx(-5.0)
    assert "1 negative cell(s) (kept)" in report.lines[0]


def test_emissions_analysis_hand_calculation(mkt3b_out: Path) -> None:
    report = _run(mkt3b_out, {"emissions"})
    assert report is not None and not report.warnings
    out = mkt3b_out / "postproc"
    unit = pd.read_parquet(out / "emissions_by_unit.parquet")
    assert _cell(unit, block=2, generator="gas").co2eq_t == pytest.approx(20.0)
    assert _cell(unit, block=2, generator="coal").tonnes == pytest.approx(100.0)
    assert set(unit["zone"]) == {"sys"} and set(unit["emission"]) == {"co2"}

    block = pd.read_parquet(out / "emissions_by_block.parquet")
    h1, h2 = _cell(block, block=1), _cell(block, block=2)
    assert (h1.co2eq_t, h1.generation_mwh) == pytest.approx((80.0, 80.0))
    assert (h2.co2eq_t, h2.generation_mwh) == pytest.approx((120.0, 150.0))
    assert h1.avg_t_per_mwh == pytest.approx(1.0)
    assert h2.avg_t_per_mwh == pytest.approx(0.8)

    stage = pd.read_parquet(out / "emissions_by_stage.parquet")
    assert _cell(stage, stage=1).co2eq_t == pytest.approx(200.0)
    assert _cell(stage, stage=1).avg_t_per_mwh == pytest.approx(200.0 / 230.0)

    zone = report.data["emissions"]["zones"]["sys"]
    assert zone["co2eq_t"] == pytest.approx(200.0)
    assert report.data["emissions"]["top_units_co2eq_t"] == pytest.approx(
        {"coal": 180.0, "gas": 20.0}
    )
    # No marginal-unit run, no cap: no LME / dual files.
    assert report.data["emissions"]["marginal_emission_cells"] == 0
    assert not (out / "marginal_emissions.parquet").exists()
    assert not (out / "emission_cap_duals.parquet").exists()
    assert any(line.startswith("emissions [sys]: 200.0 tCO2e") for line in report.lines)


def test_emissions_multi_pollutant_zone_scope_and_cap_dual(tmp_path: Path) -> None:
    """GWP weights, a zone scoped to b2 and the cap dual; sources given by
    uid and an inline (folded, uid null = position 0) source."""
    planning = copy.deepcopy(MKT3B)
    system = planning["system"]
    system["emission_array"].append({"uid": 2, "name": "ch4"})
    system["emission_zone_array"] = [
        {
            "uid": 1,
            "name": "ghg_b2",
            "buses": ["b2"],
            "emissions": [
                {"emission": "co2", "weight": 1.0},
                {"emission": 2, "weight": 27.9},
            ],
        }
    ]
    system["emission_source_array"] = [
        {"uid": None, "name": "gas_co2", "generator": 2, "zone": "ghg_b2",
         "emission": "co2", "rate": 0.4},
        {"uid": 1, "name": "gas_ch4", "generator": "gas", "zone": 1,
         "emission": "ch4", "rate": 0.001},
    ]  # fmt: skip
    streams = dict(STREAMS)
    streams["EmissionSource/emissions_sol"] = [(2, 0, 20.0), (2, 1, 0.05)]
    streams["EmissionZone/cap_dual"] = [(2, 1, -12.5)]
    write_output(tmp_path, planning, streams)
    report = _run(tmp_path, {"emissions"})
    assert report is not None and not report.warnings
    out = tmp_path / "postproc"
    unit = pd.read_parquet(out / "emissions_by_unit.parquet")
    ch4 = _cell(unit, emission="ch4")
    assert ch4.co2eq_t == pytest.approx(0.05 * 27.9)
    assert _cell(unit, emission="co2").source == "gas_co2"
    block = pd.read_parquet(out / "emissions_by_block.parquet")
    h2 = _cell(block, block=2)
    # Only gas sits on b2: 50 MWh of zone generation.
    assert h2.generation_mwh == pytest.approx(50.0)
    assert h2.co2eq_t == pytest.approx(20.0 + 0.05 * 27.9)
    duals = pd.read_parquet(out / "emission_cap_duals.parquet")
    assert duals["zone"].tolist() == ["ghg_b2"]
    assert duals["cap_dual"].tolist() == [-12.5]


def test_emissions_without_sources(tmp_path: Path) -> None:
    streams = {k: v for k, v in STREAMS.items() if not k.startswith("Emission")}
    write_output(tmp_path, MKT3B, streams)
    report = _run(tmp_path, {"emissions"})
    assert report is not None
    assert report.lines == ["emissions: no EmissionSource output (no emission data)"]


def test_marginal_units_and_marginal_emissions(mkt3b_out: Path) -> None:
    report = _run(mkt3b_out, {"marginal", "cmg", "emissions"}, market="cl")
    assert report is not None and not report.warnings, report.warnings
    assert report.analyses == ["marginal", "cmg", "emissions"]
    out = mkt3b_out / "postproc"
    mu = pd.read_parquet(out / "cmg_marginal_unit.parquet")
    expected = {
        (1, "b1"): ("coal", 20.0), (1, "b2"): ("coal", 20.0),
        (1, "b3"): ("coal", 20.0), (2, "b1"): ("coal", 20.0),
        (2, "b2"): ("gas", 50.0), (2, "b3"): ("gas", 50.0),
    }  # fmt: skip
    got = {
        (r.block, r.bus): (r.marginal_units, r.cmg_marginal_unit)
        for r in mu.itertuples()
    }
    assert got == expected
    # The marginal unit's cost equals the bus dual (LP pricing).
    assert (mu["cmg_marginal_unit"] - mu["bus_dual"]).abs().max() < 1e-9
    assert report.data["marginal"]["units"] == {"coal": 4, "gas": 2}
    assert (out / "marginal_units.md").is_file()

    lme = pd.read_parquet(out / "marginal_emissions.parquet")
    factors = {(r.block, r.bus): r.marginal_t_per_mwh for r in lme.itertuples()}
    assert factors == pytest.approx(
        {
            (1, "b1"): 1.0, (1, "b2"): 1.0, (1, "b3"): 1.0,
            (2, "b1"): 1.0, (2, "b2"): 0.4, (2, "b3"): 0.4,
        }
    )  # fmt: skip
    assert report.data["emissions"]["marginal_emission_cells"] == 6
    assert any(line.startswith("marginal units: 2 unit(s)") for line in report.lines)


def test_marginal_without_reduced_costs_uses_declared_costs(tmp_path: Path) -> None:
    streams = {k: v for k, v in STREAMS.items() if k != "Generator/generation_cost"}
    write_output(tmp_path, MKT3B, streams)
    report = _run(tmp_path, {"marginal"})
    assert report is not None
    assert any("declared costs" in w for w in report.warnings)
    mu = pd.read_parquet(tmp_path / "postproc" / "cmg_marginal_unit.parquet")
    assert set(mu["marginal_units"]) == {"coal", "gas"}


def test_marginal_unit_helpers_on_empty_inputs(tmp_path: Path) -> None:
    assert pp._marginal_unit_table(MKT3B, tmp_path, tmp_path) is None
    mu = tmp_path / "marginal_units"
    mu.mkdir()
    pd.DataFrame({"marginal_gen_uids": pd.Series([], dtype=object)}).to_parquet(
        mu / "bus_price_recipe.parquet"
    )
    pd.DataFrame({"marginal_gen_uids": pd.Series([], dtype=object)}).to_parquet(
        mu / "bus_emission_intensity_recipe.parquet"
    )
    assert pp._marginal_unit_table(MKT3B, mu, tmp_path) is None
    report = pp.PostprocReport("default", "fixed", [])
    assert pp._marginal_emissions(MKT3B, tmp_path, report) == 0


def test_marginal_analysis_reports_failures(
    mkt3b_out: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import gtopt_marginal_units.main as mu_main  # noqa: PLC0415

    monkeypatch.setattr(mu_main, "cli", lambda _argv: pp.EXIT_UNATTRIBUTED)
    report = _run(mkt3b_out, {"marginal"})
    assert report is not None
    assert any("no attributable marginal unit" in w for w in report.warnings)
    assert report.lines == ["marginal units: no attributable cell"]
    monkeypatch.setattr(mu_main, "cli", lambda _argv: 3)
    report = _run(mkt3b_out, {"marginal"})
    assert report is not None
    assert report.warnings == ["marginal: gtopt_marginal_units exited 3"]


def test_run_final_postproc_edge_cases(tmp_path: Path) -> None:
    preset = pp.resolve_market("default")
    assert pp.run_final_postproc(tmp_path, tmp_path / "p.json", analyses=set(),
                                 preset=preset) is None  # fmt: skip
    # Unreadable planning: one warning, nothing written.
    report = pp.run_final_postproc(
        tmp_path, tmp_path / "missing.json", analyses={"cmg"}, preset=preset
    )
    assert report is not None and report.warnings
    assert "cannot read" in report.warnings[0]
    # A failing analysis is a warning; the others still run.
    planning_json = write_output(tmp_path / "out", MKT3B, {})
    report = pp.run_final_postproc(
        tmp_path / "out",
        planning_json,
        analyses={"cmg", "emissions"},
        preset=preset,
    )
    assert report is not None
    assert report.warnings[0].startswith("cmg: ")
    assert report.lines[-1].startswith("emissions: no EmissionSource")


def test_print_report(capsys: pytest.CaptureFixture[str], tmp_path: Path) -> None:
    pp.print_report(None, tmp_path)
    assert capsys.readouterr().out == ""
    report = pp.PostprocReport("pjm", "fast_start", ["cmg"], lines=["a"],
                               warnings=["w"])  # fmt: skip
    pp.print_report(report, tmp_path)
    out = capsys.readouterr().out
    assert "== run_gtopt final analyses ==" in out
    assert "market pjm, pricing fast_start" in out
    assert "  a\n" in out and "  warning: w" in out


def test_final_postproc_wrapper(
    mkt3b_out: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    args = main_mod.make_parser().parse_args(["x"])
    args.market_preset = pp.resolve_market("default")
    args.postproc_set = set()
    main_mod.final_postproc(args, mkt3b_out, mkt3b_out / "planning.json", 0)
    args.postproc_set = {"cmg"}
    main_mod.final_postproc(args, mkt3b_out, mkt3b_out / "planning.json", 1)
    assert not (mkt3b_out / "postproc").exists()
    main_mod.final_postproc(args, mkt3b_out, mkt3b_out / "planning.json", 0)
    assert "CMg (block): 3 buses" in capsys.readouterr().out


# ---------------------------------------------------------------------------
# Integration: the built gtopt
# ---------------------------------------------------------------------------


def _gtopt_with_price_convention() -> str | None:
    binary = find_gtopt_binary()
    if binary is None:
        return None
    try:
        help_text = subprocess.run(
            [binary, "--help"], capture_output=True, text=True, check=False, timeout=60
        ).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    return binary if "--price-convention" in help_text else None


@pytest.fixture(name="gtopt_bin")
def _gtopt_bin() -> str:
    binary = _gtopt_with_price_convention()
    if binary is None:
        pytest.skip("gtopt with --price-convention not found (set GTOPT_BIN)")
    return binary


def _run_gtopt_main(argv: list[str]) -> int:
    with pytest.raises(SystemExit) as exc:
        main_mod.main(argv)
    return int(exc.value.code or 0)


@pytest.mark.integration
def test_live_run_gtopt_cl_market_3bus(
    gtopt_bin: str, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("GTOPT_BIN", gtopt_bin)
    monkeypatch.setenv("GTOPT_SOLVER", "highs")
    case = tmp_path / "mkt3b"
    case.mkdir()
    (case / "mkt3b.json").write_text(json.dumps(MKT3B), encoding="utf-8")
    out = tmp_path / "out"
    rc = _run_gtopt_main(
        [str(case), "--plain", "--market", "cl", "--",
         "--set", f"output_directory={out}"]
    )  # fmt: skip
    assert rc == 0
    planning = json.loads((out / "planning.json").read_text(encoding="utf-8"))
    assert planning["options"]["model_options"]["price_convention"] == "cl"
    mu = pd.read_parquet(out / "postproc" / "cmg_marginal_unit.parquet")
    got = {(r.block, r.bus): r.marginal_units for r in mu.itertuples()}
    assert got == {
        (1, "b1"): "coal", (1, "b2"): "coal", (1, "b3"): "coal",
        (2, "b1"): "coal", (2, "b2"): "gas", (2, "b3"): "gas",
    }  # fmt: skip
    block = pd.read_parquet(out / "postproc" / "emissions_by_block.parquet")
    assert _cell(block, block=1).co2eq_t == pytest.approx(80.0)
    assert _cell(block, block=2).avg_t_per_mwh == pytest.approx(0.8)
    lme = pd.read_parquet(out / "postproc" / "marginal_emissions.parquet")
    assert _cell(lme, block=2, bus="b3").marginal_t_per_mwh == pytest.approx(0.4)


@pytest.mark.integration
@pytest.mark.parametrize(
    ("market", "pricing", "applied", "hour1"),
    [
        ("pjm", None, "fast_start", 60.0),
        ("nyiso", None, "fast_start", 60.0),
        ("cl", None, "fixed", 10.0),
        ("pjm", "fixed", "fixed", 10.0),  # explicit flag wins
    ],
)
def test_live_market_pricing_mode_on_uc_case(
    gtopt_bin: str,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    market: str,
    pricing: str | None,
    applied: str,
    hour1: float,
) -> None:
    """cases/uc_pricing_fixed without its pricing_mode: the preset
    decides (fixed (10, 10), fast_start (60, 10); test_pricing_mode.cpp)."""
    monkeypatch.setenv("GTOPT_BIN", gtopt_bin)
    monkeypatch.setenv("GTOPT_SOLVER", "highs")
    src = REPO / "cases" / "uc_pricing_fixed" / "uc_pricing_fixed.json"
    planning = json.loads(src.read_text(encoding="utf-8"))
    del planning["options"]["model_options"]["pricing_mode"]
    case = tmp_path / "uc"
    case.mkdir()
    (case / "uc.json").write_text(json.dumps(planning), encoding="utf-8")
    out = tmp_path / "out"
    argv = [str(case), "--plain", "--market", market, "--postproc", "cmg"]
    if pricing:
        argv += ["--pricing-mode", pricing]
    rc = _run_gtopt_main([*argv, "--", "--set", f"output_directory={out}"])
    assert rc == 0
    pricing_csv = pd.read_csv(out / "pricing.csv")
    assert set(pricing_csv["applied_mode"]) == {applied}
    cmg = pd.read_parquet(out / "postproc" / "cmg.parquet")
    assert _cell(cmg, block=1, bus="b2").cmg_mean == pytest.approx(hour1)
    summary = json.loads((out / "postproc" / "summary.json").read_text())
    assert summary["pricing_mode"] == applied
    shutil.rmtree(out)


def test_failed_analysis_marks_the_report_incomplete(
    mkt3b_out: Path, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """A failing analysis is recorded in ``failed`` (the output is
    incomplete; a signed run then withdraws its certificate)."""
    report = _run(mkt3b_out, {"cmg"})
    assert report is not None and report.complete and not report.failed

    def boom(*_a: Any, **_k: Any) -> None:
        raise RuntimeError("disk full")

    monkeypatch.setattr(pp, "cmg_analysis", boom)
    report = _run(mkt3b_out, {"cmg"})
    assert report is not None
    assert report.failed == ["cmg"] and not report.complete
    assert "cmg: disk full" in report.warnings
    summary = json.loads((mkt3b_out / "postproc" / "summary.json").read_text())
    assert summary["failed"] == ["cmg"]
    # an unreadable planning JSON fails every requested analysis
    report = pp.run_final_postproc(
        tmp_path,
        tmp_path / "missing.json",
        analyses={"cmg", "emissions"},
        preset=pp.resolve_market("default"),
    )
    assert report is not None and not report.complete
    assert sorted(report.failed) == ["cmg", "emissions"]
    # final_postproc reports it to the signing step
    args = main_mod.make_parser().parse_args([str(tmp_path), "--postproc", "cmg"])
    args.market_preset = pp.resolve_market("default")
    args.postproc_set = {"cmg"}
    assert (
        main_mod.final_postproc(args, mkt3b_out, mkt3b_out / "planning.json", 0)
        is False
    )
    assert (
        main_mod.final_postproc(args, mkt3b_out, mkt3b_out / "planning.json", 1) is True
    )
