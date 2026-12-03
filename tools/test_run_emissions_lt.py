# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests for tools/run_emissions_lt.py."""

from __future__ import annotations

import importlib.util
import json
import sys
from pathlib import Path
from typing import Any

import pandas as pd
import pytest
from gtopt_shared.units import is_valid_unit

_SPEC = importlib.util.spec_from_file_location(
    "run_emissions_lt", Path(__file__).with_name("run_emissions_lt.py")
)
assert _SPEC is not None and _SPEC.loader is not None
lt = importlib.util.module_from_spec(_SPEC)
sys.modules["run_emissions_lt"] = lt
_SPEC.loader.exec_module(lt)


def _planning(months: list[str | None]) -> dict[str, Any]:
    stages = []
    for i, month in enumerate(months):
        st: dict[str, Any] = {"uid": i + 1, "first_block": i, "count_block": 1}
        if month is not None:
            st["month"] = month
        stages.append(st)
    return {
        "simulation": {
            "stage_array": stages,
            "block_array": [
                {"uid": i + 1, "duration": 4380.0} for i in range(len(months))
            ],
            "scenario_array": [
                {"uid": 1, "probability_factor": 0.25},
                {"uid": 2, "probability_factor": 0.75},
            ],
        },
        "system": {
            "name": "c",
            "emission_zone_array": [{"uid": 1, "name": "ghg", "emissions": []}],
        },
    }


def test_stage_years_follow_month_wrap() -> None:
    p = _planning(["october", "december", "january", "june", "january"])
    assert lt.stage_years(p) == {1: 0, 2: 0, 3: 1, 4: 1, 5: 2}


def test_stage_years_by_duration_without_months() -> None:
    p = _planning([None, None, None, None])
    # 4380 h per stage: two stages per year.
    assert lt.stage_years(p) == {1: 0, 2: 0, 3: 1, 4: 1}


def test_month_index_accepts_numbers() -> None:
    assert lt.month_index(3) == 3
    assert lt.month_index("11") == 11
    assert lt.month_index("March") == 3


def test_make_cap_variant_annual_schedule() -> None:
    p = _planning(["november", "december", "january", "february"])
    v = lt.make_cap_variant(p, {0: 100.0, 1: 200.0}, 0.9, cap_cost=123.0)
    zone = v["system"]["emission_zone_array"][0]
    assert zone["cap"] == pytest.approx([90.0, 90.0, 180.0, 180.0])
    assert zone["cap_window"] == "annual"
    assert zone["cap_cost"] == pytest.approx(123.0)
    assert v["system"]["name"] == "c_cap90"
    # The input planning is left untouched.
    assert "cap" not in p["system"]["emission_zone_array"][0]


def test_make_cap_variant_needs_a_zone() -> None:
    p = _planning(["january"])
    p["system"]["emission_zone_array"] = []
    with pytest.raises(ValueError, match="no EmissionZone"):
        lt.make_cap_variant(p, {0: 1.0}, 0.5)


def test_scenario_weights_normalised() -> None:
    assert lt.scenario_weights(_planning(["january"])) == {1: 0.25, 2: 0.75}


def test_planning_path(tmp_path: Path) -> None:
    assert lt.planning_path(tmp_path, "cost") == tmp_path / "cost" / "cost.json"
    assert lt.planning_path(tmp_path, "emis") == tmp_path / "emis" / "emis.json"
    assert (
        lt.planning_path(tmp_path, "cost_cap90")
        == tmp_path / "cost" / "cost_cap90.json"
    )


def test_time_stats(tmp_path: Path) -> None:
    (tmp_path / "time.log").write_text(
        "\tElapsed (wall clock) time (h:mm:ss or m:ss): 1:02:03\n"
        "\tMaximum resident set size (kbytes): 2097152\n"
        "\tExit status: 0\n"
    )
    assert lt.time_stats(tmp_path) == {
        "wall": "1:02:03",
        "max_rss_gib": 2.0,
        "exit_status": 0,
    }
    assert lt.time_stats(tmp_path / "missing") == {}


def test_generator_group() -> None:
    assert lt.generator_group({"fuel": "Carbon_Angamos1", "type": "thermal"}) == "coal"
    assert lt.generator_group({"fuel": "Gas_Colbun_A"}) == "gas"
    assert lt.generator_group({"fuel": "Diesel_Taltal"}) == "oil"
    assert lt.generator_group({"fuel": "Otros_X"}) == "fuel:otros"
    assert lt.generator_group({"type": "renewable:hydro"}) == "renewable"
    assert lt.generator_group({}) == "?"


def test_summary_markdown_tables() -> None:
    summary = {
        "case": "c",
        "runs": {
            "cost": {
                "sddp": {"iteration": 3, "gap": 0.01},
                "time": {"wall": "1:00"},
                "annual_t_co2eq": {"0": 2e6, "1": 3e6},
                "cap_dual_by_year": {},
                "generation_gwh_per_year": {"coal": 1.0},
                "lme": {
                    "walk_up": {
                        "mean": 0.5,
                        "p10": 0.0,
                        "p50": 0.6,
                        "p90": 0.9,
                        "share_zero": 0.1,
                        "share_negative": 0.0,
                    }
                },
            },
            "cost_cap90": {
                "annual_t_co2eq": {"0": 1.8e6, "1": 2.7e6},
                "cap_dual_by_year": {"0": -40.0},
            },
        },
    }
    md = lt.summary_markdown(summary)
    assert "| cost | 2.00 | 3.00 | 5.00 |" in md
    assert "| cost_cap90 | 40.00 |  |" in md
    assert "| cost | walk_up | 0.5 |" in md
    assert "| cost | 1.0 |" in md


def test_stop_writes_request(tmp_path: Path) -> None:
    (tmp_path / "runs" / "cost").mkdir(parents=True)
    assert lt.main(["stop", "--out", str(tmp_path), "--name", "cost"]) == 0
    assert (tmp_path / "runs" / "cost" / "sddp_stop_request.json").is_file()


def test_summary_skips_runs_without_planning(tmp_path: Path) -> None:
    (tmp_path / "runs" / "x_diag").mkdir(parents=True)
    assert lt.main(["summary", "--out", str(tmp_path)]) == 0
    data = (tmp_path / "summary.json").read_text(encoding="utf-8")
    assert '"runs": {}' in data


def test_annual_emissions_weights_sources_by_zone(tmp_path: Path) -> None:
    """Sources are weighted by their zone weight (GWP-100)."""
    run = tmp_path / "run"
    (run / "EmissionSource").mkdir(parents=True)
    pd.DataFrame(
        {
            "scenario": [1, 1],
            "stage": [1, 1],
            "block": [1, 1],
            "uid": [1, 2],
            "value": [100.0, 1.0],
        }
    ).to_parquet(run / "EmissionSource" / "emissions_sol.parquet")
    (run / "planning.json").write_text(
        json.dumps(
            {
                "system": {
                    "emission_zone_array": [
                        {
                            "uid": 1,
                            "emissions": [
                                {"emission": "co2", "weight": 1.0},
                                {"emission": "ch4", "weight": 1.0},
                            ],
                        }
                    ],
                    "emission_source_array": [
                        {"uid": 1, "zone": 1, "emission": "co2"},
                        {"uid": 2, "zone": 1, "emission": "ch4"},
                    ],
                }
            }
        ),
        encoding="utf-8",
    )
    planning = _planning(["january"])
    planning["simulation"]["scenario_array"] = [{"uid": 1, "probability_factor": 1.0}]
    assert lt.annual_emissions(planning, run) == {0: pytest.approx(101.0)}
    assert lt.annual_emissions(planning, run, "gwp100") == {0: pytest.approx(127.9)}
    assert lt.annual_emissions(planning, run, "unit") == {0: pytest.approx(101.0)}


def test_summary_units_are_catalog_symbols() -> None:
    """every unit the summary reports parses in strict mode."""
    for unit in lt.SUMMARY_UNITS.values():
        assert is_valid_unit(unit), unit
    assert is_valid_unit("MtCO2e")


def test_source_weights_count_only_the_ghg_zone(tmp_path: Path) -> None:
    """Local-pollutant and per-gas social zones are not GHG totals."""
    run = tmp_path / "run"
    run.mkdir()
    (run / "planning.json").write_text(
        json.dumps(
            {
                "system": {
                    "emission_zone_array": [
                        {
                            "uid": 1,
                            "name": "global_ghg",
                            "emissions": [{"emission": "ch4", "weight": 27.9}],
                        },
                        {
                            "uid": 2,
                            "name": "local_pm_x",
                            "emissions": [{"emission": "pm", "weight": 1.0}],
                        },
                    ],
                    "emission_source_array": [
                        {"uid": 1, "zone": 1, "emission": "ch4"},
                        {"uid": 2, "zone": "local_pm_x", "emission": "pm"},
                        {"uid": 3, "zone": "global_ghg", "emission": "ch4"},
                    ],
                }
            }
        ),
        encoding="utf-8",
    )
    assert lt.source_weights(run) == {1: 27.9, 2: 0.0, 3: 27.9}
    assert lt.ghg_zone_ids([{"uid": 4, "name": "z"}]) == {"4", "z"}


def _social_case(tmp_path: Path) -> Path:
    """A converted cost / emis pair of one coal unit in Coronel."""
    out = tmp_path / "case"
    planning = _planning(["december", "january"])
    planning["simulation"]["scenario_array"] = [{"uid": 1, "probability_factor": 1.0}]
    planning["simulation"]["stage_array"][1]["discount_factor"] = 0.5
    planning["options"] = {}
    planning["system"] = {
        "name": "c",
        "emission_array": [{"uid": 1, "name": "co2"}],
        "emission_zone_array": [
            {
                "uid": 1,
                "name": "global_ghg",
                "emissions": [{"emission": "co2", "weight": 1.0}],
            }
        ],
        "fuel_array": [{"uid": 1, "name": "Carbon_X", "heat_content": 25.0}],
        "generator_array": [
            {"uid": 5, "name": "COAL", "fuel": "Carbon_X", "heat_rate": 0.4},
            {"uid": 6, "name": "CC", "fuel": "Carbon_X", "heat_rate": [0.3, 0.3]},
            {"uid": 7, "name": "IDLE", "fuel": "Carbon_X", "heat_rate": 0.5},
        ],
    }
    for base in ("cost", "emis"):
        (out / base).mkdir(parents=True)
        (out / base / f"{base}.json").write_text(json.dumps(planning), encoding="utf-8")
    cmap = tmp_path / "map.csv"
    cmap.write_text(
        "generator,commune\nCOAL,Coronel\nCC,Coronel\nIDLE,Coronel\n", encoding="utf-8"
    )
    assert (
        lt.main(
            [
                "social",
                "--out",
                str(out),
                "--start-year",
                "2025",
                "--commune-map",
                str(cmap),
                "--emissions-file",
                str(lt.SCRIPTS / "gtopt_shared/data/ipcc_emission_factors.json"),
            ]
        )
        == 0
    )
    run = out / "runs" / "cost"
    (run / "EmissionSource").mkdir(parents=True)
    (run / "Generator").mkdir(parents=True)
    pd.DataFrame(
        {
            "scenario": [1, 1],
            "stage": [1, 2],
            "block": [1, 2],
            "uid": [1, 1],
            "value": [1000.0, 1000.0],
        }
    ).to_parquet(run / "EmissionSource" / "emissions_sol.parquet")
    pd.DataFrame(
        {
            "scenario": [1, 1],
            "stage": [1, 2],
            "block": [1, 2],
            "uid": [5, 5],
            "value": [10.0, 10.0],
        }
    ).to_parquet(run / "Generator" / "generation_sol.parquet")
    (run / "planning.json").write_text(
        json.dumps(
            {
                "system": {
                    "emission_zone_array": planning["system"]["emission_zone_array"],
                    "emission_source_array": [{"uid": 1, "zone": 1, "emission": "co2"}],
                }
            }
        ),
        encoding="utf-8",
    )
    return out


def test_social_variants_and_evaluation(tmp_path: Path) -> None:
    out = _social_case(tmp_path)
    carbon = lt.load_json(out / "cost" / "cost_carbon.json")
    assert carbon["system"]["emission_zone_array"][0]["price"] == [71.1, 78.8]
    assert len(carbon["system"]["emission_zone_array"]) == 1
    local = lt.load_json(out / "cost" / "cost_carbon_local.json")
    zones = {z["name"] for z in local["system"]["emission_zone_array"]}
    assert {"local_pm_coronel", "local_nox_coronel", "local_so2_coronel"} <= zones
    emis = lt.load_json(out / "emis" / "emis_social.json")
    assert emis["options"]["model_options"]["emission_slack_zone"] == "global_ghg"
    assert (out / "cost" / "social_costs_report_cost_carbon_local.json").is_file()

    planning = lt.load_json(out / "cost" / "cost.json")
    ev = lt.social_evaluation(local, planning, out / "runs" / "cost")
    # 1000 t at 71.1 (stage 1) + 1000 t at 78.8 * 0.5 discount (stage 2).
    assert ev["carbon_t"] == pytest.approx(2000.0)
    assert ev["carbon_cost_usd"] == pytest.approx(71100.0 + 39400.0)
    assert ev["carbon_cost_by_year"] == {
        0: pytest.approx(71100.0),
        1: pytest.approx(39400.0),
    }
    # 10 MW x 4380 h per stage, rate = 0.4 * 25 * factor [t/MWh].
    mwh = 10.0 * 4380.0
    assert ev["local_t"]["so2"] == pytest.approx(2 * mwh * 0.4 * 25.0 * 820e-6, abs=0.1)
    assert ev["fuel_basis_skipped"] == 3
    assert list(ev["local_cost_top_communes"]) == ["coronel"]
    assert list(ev["local_cost_top_units"]) == ["COAL"]
    assert ev["local_cost_usd"] == pytest.approx(
        sum(ev["local_cost_by_pollutant"].values()), rel=1e-6
    )

    assert lt.main(["summary", "--out", str(out)]) == 0
    md = (out / "summary.md").read_text(encoding="utf-8")
    assert "Social costs, ex post" in md
    assert "Local cost by commune (cost, top 1)" in md


def test_social_evaluation_without_outputs(tmp_path: Path) -> None:
    out = _social_case(tmp_path)
    local = lt.load_json(out / "cost" / "cost_carbon_local.json")
    planning = lt.load_json(out / "cost" / "cost.json")
    empty = tmp_path / "empty_run"
    empty.mkdir()
    assert lt.social_evaluation(local, planning, empty) == {}
    nolocal = lt.load_json(out / "cost" / "cost_carbon.json")
    ev = lt.social_evaluation(nolocal, planning, out / "runs" / "cost")
    assert ev["fuel_basis_skipped"] == 0 and "local_t" not in ev
    assert lt._social_lines({"r": {}}) == []
    assert lt._musd(None) == ""


def test_social_local_variant_needs_map(tmp_path: Path) -> None:
    out = tmp_path / "c"
    (out / "cost").mkdir(parents=True)
    (out / "cost" / "cost.json").write_text("{}", encoding="utf-8")
    with pytest.raises(SystemExit, match="commune-map"):
        lt.main(
            [
                "social",
                "--out",
                str(out),
                "--start-year",
                "2025",
                "--variants",
                "cost_carbon_local",
            ]
        )
