# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for gtopt_shared.social_costs."""

from __future__ import annotations

import argparse
import copy
import json
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.cli_flags import add_emissions_arguments
from gtopt_shared.emissions import load_emission_defaults
from gtopt_shared.social_costs import (
    CARBON_PRICE_SCHEDULES,
    LOCAL_POLLUTANT_MODES,
    POLLUTANT_PRICE_MODES,
    SocialCostReport,
    _interp,
    _source_rate,
    apply_social_costs,
    apply_social_costs_from_options,
    load_commune_map,
    load_social_cost_data,
    normalize_commune,
    social_cost_options,
    stage_calendar_years,
)

DATA = load_social_cost_data()
DEFAULTS = load_emission_defaults()


def _planning(months: list[str] | None = None) -> dict[str, Any]:
    months = months or ["october", "november", "december", "january", "february"]
    stages = [
        {"uid": i + 1, "first_block": i, "count_block": 1, "month": m}
        for i, m in enumerate(months)
    ]
    return {
        "options": {},
        "simulation": {
            "stage_array": stages,
            "block_array": [
                {"uid": i + 1, "duration": 720.0} for i in range(len(months))
            ],
        },
        "system": {
            "name": "t",
            "emission_array": [
                {"uid": 1, "name": "ch4"},
                {"uid": 2, "name": "co2"},
                {"uid": 3, "name": "n2o"},
            ],
            "emission_zone_array": [
                {
                    "uid": 1,
                    "name": "global_ghg",
                    "emissions": [
                        {"emission": "ch4", "weight": 27.9},
                        {"emission": "co2", "weight": 1.0},
                        {"emission": "n2o", "weight": 273.0},
                    ],
                }
            ],
            "fuel_array": [
                {"uid": 1, "name": "Carbon_A", "heat_content": 25.8},
                {"uid": 2, "name": "Gas_B"},
                {"uid": 3, "name": "Biomasa_C", "heat_content": 15.6},
                {"uid": 4, "name": "Geotermia"},
            ],
            "generator_array": [
                {"uid": 10, "name": "COAL_1", "fuel": "Carbon_A", "heat_rate": 0.35},
                {"uid": 11, "name": "CC_1", "fuel": "Gas_B", "heat_rate": [7.0, 7.1]},
                {"uid": 12, "name": "BIO_1", "fuel": "Biomasa_C", "heat_rate": 1.2},
                {"uid": 13, "name": "NOWHERE", "fuel": "Carbon_A", "heat_rate": 0.4},
                {"uid": 14, "name": "GEO", "fuel": "Geotermia", "heat_rate": 1.0},
                {"uid": 15, "name": "ZERO", "fuel": "Carbon_A", "heat_rate": 0.0},
                {"uid": 16, "name": "SOLAR"},
            ],
        },
    }


COMMUNES = {
    "COAL_1": "Mejillones",
    "CC_1": "Quillota",
    "BIO_1": "Coronel",
    "GEO": "Mejillones",
    "ZERO": "Mejillones",
}


# --------------------------------------------------------------------------
# Data tables
# --------------------------------------------------------------------------


def test_psc_trajectory_matches_sni_and_cepal() -> None:
    assert DATA.psc(2025) == pytest.approx(71.1)
    assert DATA.psc(2020) == pytest.approx(32.5)
    assert DATA.psc(2050) == pytest.approx(264.2)
    # Cuadro 23 values follow y = 7.72 (year - 2019) + 24.778 within 0.11.
    for year in range(2020, 2051):
        assert DATA.psc(year) == pytest.approx(7.72 * (year - 2019) + 24.778, abs=0.11)
    # Flat outside the table.
    assert DATA.psc(2010) == DATA.psc(2020)
    assert DATA.psc(2070) == DATA.psc(2050)


def test_epa_ratios() -> None:
    assert DATA.ghg_ratio("co2", 2035) == pytest.approx(1.0)
    assert DATA.ghg_ratio("ch4", 2020) == pytest.approx(1600 / 190)
    assert DATA.ghg_ratio("n2o", 2030) == pytest.approx(66000 / 230)
    mid = DATA.ghg_ratio("ch4", 2025)
    assert mid == pytest.approx(2000 / 210)
    assert DATA.ghg_ratio("ch4", 2100) == pytest.approx(6800 / 410)


def test_interp_edges() -> None:
    assert _interp([0.0, 10.0], [1.0, 3.0], -5.0) == 1.0
    assert _interp([0.0, 10.0], [1.0, 3.0], 50.0) == 3.0
    assert _interp([0.0, 10.0], [1.0, 3.0], 5.0) == pytest.approx(2.0)


def test_commune_lookup_spellings() -> None:
    code = DATA.commune_code("Mejillones")
    assert code == "2102"
    assert DATA.commune_code("MEJILLONES") == code
    assert DATA.commune_code(code) == code
    assert DATA.commune_code("Llay Llay") == DATA.commune_code("Llaillay")
    assert DATA.commune_code("La Calera") == DATA.commune_code("Calera")
    assert DATA.commune_code("Ránquil") == DATA.commune_code("Ranquil")
    assert DATA.commune_code("Atlantis") is None
    assert normalize_commune("Puchuncaví") == "PUCHUNCAVI"
    assert DATA.commune_name(code) == "Mejillones"


def test_population_clamped_to_file_years() -> None:
    code = DATA.commune_code("Coronel")
    assert code is not None
    assert DATA.commune_population(code, 2025) == 129584
    assert DATA.commune_population(code, 2000) == DATA.commune_population(code, 2024)
    assert DATA.commune_population(code, 2099) == DATA.commune_population(code, 2035)


def test_cca_per_pollutant() -> None:
    def cca(pol: str, commune: str) -> float:
        code = DATA.commune_code(commune)
        assert code is not None
        return DATA.cca(pol, code)

    assert cca("pm", "Coronel") == 1.2  # Concepción Metropolitano, saturated
    assert cca("nox", "Coronel") == 1.0  # declared for MP only
    assert cca("pm", "Huasco") == 1.1  # latent
    assert cca("pm", "Mejillones") == 1.0  # no declaration
    assert cca("pm", "Renca") == 1.2  # Región Metropolitana (region rule)
    assert cca("nox", "Renca") == 1.1  # NO2 latent in the RM
    assert cca("nox", "Iquique") == 1.0
    assert cca("so2", "Catemu") == 1.1
    # Talca is in two saturated zones: still 1.2 (no compounding).
    assert cca("pm", "Talca") == 1.2


def test_green_tax_rate_formula() -> None:
    code = DATA.commune_code("Coronel")
    assert code is not None
    pop = DATA.commune_population(code, 2025)
    assert DATA.green_tax_rate("pm", code, 2025) == pytest.approx(0.1 * 1.2 * 0.9 * pop)
    assert DATA.green_tax_rate("so2", code, 2025) == pytest.approx(0.1 * 0.01 * pop)
    assert DATA.green_tax_rate("nox", code, 2025) == pytest.approx(0.1 * 0.025 * pop)


def test_local_factors_and_groups() -> None:
    assert DATA.fuel_group("coal_bituminous") == "hard_coal"
    assert DATA.fuel_group("lng") == "natural_gas"
    assert DATA.fuel_group("petcoke") == "heavy_fuel_oil"
    assert DATA.fuel_group("geothermal") is None
    assert DATA.local_factor("hard_coal", "so2") == pytest.approx(820e-6)
    assert DATA.local_factor("solid_biomass", "pm") == pytest.approx(172e-6)
    assert DATA.local_factor("biogas", "pm") == 0.0


def test_every_zone_commune_is_known() -> None:
    for zone in DATA.raw["green_tax"]["zones"]:
        for entry in zone["communes"]:
            if not entry.startswith("@region:"):
                assert DATA.commune_code(entry) is not None, entry
        assert zone["url"].startswith("https://")


# --------------------------------------------------------------------------
# Calendar
# --------------------------------------------------------------------------


def test_stage_calendar_years_by_month() -> None:
    assert stage_calendar_years(_planning(), 2025) == [2025, 2025, 2025, 2026, 2026]


def test_stage_calendar_years_by_hours() -> None:
    planning = {
        "simulation": {
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 1},
                {"uid": 2, "first_block": 1, "count_block": 1},
                {"uid": 3, "first_block": 2, "count_block": 1},
            ],
            "block_array": [{"uid": i, "duration": 6000.0} for i in (1, 2, 3)],
        }
    }
    assert stage_calendar_years(planning, 2030) == [2030, 2030, 2031]
    assert not stage_calendar_years({}, 2030)


def test_stage_calendar_years_numeric_months() -> None:
    assert stage_calendar_years(_planning(["11", "12", "1"]), 2027) == [
        2027,
        2027,
        2028,
    ]
    planning = _planning()
    for st, m in zip(planning["simulation"]["stage_array"], [10, 11, 12, 1, 2]):
        st["month"] = m
    assert stage_calendar_years(planning, 2025)[-1] == 2026


# --------------------------------------------------------------------------
# apply_social_costs
# --------------------------------------------------------------------------


def test_defaults_leave_planning_unchanged() -> None:
    planning = _planning()
    before = copy.deepcopy(planning)
    report = apply_social_costs(planning)
    assert planning == before
    assert not report.changed


def test_constant_schedule_prices_the_ghg_zone() -> None:
    planning = _planning()
    report = apply_social_costs(planning, carbon_price_schedule="constant")
    zone = planning["system"]["emission_zone_array"][0]
    assert zone["price"] == 35.0
    assert report.zones_priced == ["global_ghg"]
    assert report.changed
    apply_social_costs(planning, carbon_price_schedule="constant", carbon_price=50.0)
    assert zone["price"] == 50.0
    # No extra zone -> the reference zone is not touched.
    assert "model_options" not in planning["options"]


def test_psc_schedule_is_per_stage() -> None:
    planning = _planning()
    report = apply_social_costs(
        planning, carbon_price_schedule="psc-cl", start_year=2025
    )
    price = planning["system"]["emission_zone_array"][0]["price"]
    assert price == [71.1, 71.1, 71.1, 78.8, 78.8]
    assert report.carbon_price_by_year == {2025: 71.1, 2026: 78.8}
    assert report.to_dict()["carbon_price_by_year"] == {"2025": 71.1, "2026": 78.8}


def test_epa_ratio_mode_adds_one_zone_per_gas() -> None:
    planning = _planning()
    report = apply_social_costs(
        planning,
        carbon_price_schedule="psc-cl",
        pollutant_prices="epa2023-ratio",
        start_year=2025,
    )
    zones = {z["name"]: z for z in planning["system"]["emission_zone_array"]}
    assert zones["global_ghg"]["price"] == 0.0
    assert set(report.zones_added) == {
        "ghg_social_co2",
        "ghg_social_ch4",
        "ghg_social_n2o",
    }
    co2 = zones["ghg_social_co2"]
    assert co2["emissions"] == [{"emission": "co2", "weight": 1.0}]
    assert co2["price"] == [71.1, 71.1, 71.1, 78.8, 78.8]
    ch4 = zones["ghg_social_ch4"]["price"]
    assert ch4[0] == pytest.approx(71.1 * DATA.ghg_ratio("ch4", 2025), rel=1e-6)
    ref = planning["options"]["model_options"]["emission_slack_zone"]
    assert ref == "ghg_social_co2" == report.reference_zone


def test_epa_ratio_without_co2_references_first_gas() -> None:
    planning = _planning()
    zone = planning["system"]["emission_zone_array"][0]
    zone["emissions"] = [{"emission": "ch4", "weight": 27.9}]
    apply_social_costs(
        planning, carbon_price_schedule="constant", pollutant_prices="epa2023-ratio"
    )
    ref = planning["options"]["model_options"]["emission_slack_zone"]
    assert ref == "ghg_social_ch4"


def test_epa_ratio_zone_name_clash() -> None:
    planning = _planning()
    planning["system"]["emission_zone_array"].append(
        {"uid": 9, "name": "ghg_social_co2", "emissions": []}
    )
    with pytest.raises(ValueError, match="already exists"):
        apply_social_costs(
            planning,
            carbon_price_schedule="constant",
            pollutant_prices="epa2023-ratio",
        )


def test_green_tax_zones_and_sources() -> None:
    planning = _planning()
    report = apply_social_costs(
        planning,
        local_pollutants="green-tax",
        start_year=2025,
        commune_map=COMMUNES,
        emission_defaults=DEFAULTS,
    )
    system = planning["system"]
    names = {e["name"] for e in system["emission_array"]}
    assert {"pm", "nox", "so2"} <= names
    zones = {z["name"]: z for z in system["emission_zone_array"]}
    # GHG zone untouched without a carbon schedule.
    assert "price" not in zones["global_ghg"]
    pm = zones["local_pm_coronel"]
    code = DATA.commune_code("Coronel")
    assert code is not None
    assert pm["price"] == [
        pytest.approx(DATA.green_tax_rate("pm", code, y))
        for y in (2025, 2025, 2025, 2026, 2026)
    ]
    sources = {s["name"]: s for s in system["emission_source_array"]}
    coal_so2 = sources["COAL_1_so2_local"]
    assert coal_so2["generator"] == 10
    assert coal_so2["zone"] == "local_so2_mejillones"
    assert coal_so2["rate"] == pytest.approx(0.35 * 25.8 * 820e-6)
    # Scheduled heat rate -> fuel basis, heat content defaults to 1.
    cc_nox = sources["CC_1_nox_local"]
    assert cc_nox["fuel_rate"] == pytest.approx(89e-6)
    assert "rate" not in cc_nox
    assert report.generators_unmapped == ["NOWHERE"]
    assert report.generators_no_factor == ["GEO"]
    assert "ZERO" not in report.generators_priced
    assert set(report.generators_priced) == {"COAL_1", "CC_1", "BIO_1"}
    assert report.sources_added == len(system["emission_source_array"])
    assert report.commune_rates["Coronel"]["pm"] == pytest.approx(
        DATA.green_tax_rate("pm", code, 2025), abs=1e-3
    )
    # Local zones need a reference: the GHG zone.
    assert planning["options"]["model_options"]["emission_slack_zone"] == "global_ghg"


def test_green_tax_keeps_a_set_reference_and_uids(tmp_path: Path) -> None:
    planning = _planning()
    planning["options"]["model_options"] = {"emission_slack_zone": "none"}
    planning["system"]["emission_source_array"] = [{"uid": 7, "name": "x"}]
    report_path = tmp_path / "sub" / "r.json"
    apply_social_costs(
        planning,
        carbon_price_schedule="psc-cl",
        local_pollutants="green-tax",
        start_year=2025,
        commune_map=COMMUNES,
        report_path=report_path,
    )
    assert planning["options"]["model_options"]["emission_slack_zone"] == "none"
    uids = [s["uid"] for s in planning["system"]["emission_source_array"]]
    assert uids[0] == 7 and uids[1] == 8 and len(set(uids)) == len(uids)
    written = json.loads(report_path.read_text(encoding="utf-8"))
    assert written["local_pollutants"] == "green-tax"
    assert written["generators_unmapped"] == ["NOWHERE"]


def test_green_tax_without_ghg_zone_has_no_reference() -> None:
    planning = _planning()
    planning["system"]["emission_zone_array"] = []
    apply_social_costs(
        planning,
        local_pollutants="green-tax",
        start_year=2025,
        commune_map={"COAL_1": "Mejillones"},
    )
    assert "model_options" not in planning["options"]
    assert planning["system"]["emission_zone_array"]


def test_green_tax_without_map_flags_all_units() -> None:
    planning = _planning()
    report = apply_social_costs(planning, local_pollutants="green-tax", start_year=2025)
    assert "NOWHERE" in report.generators_unmapped
    assert not report.sources_added


def test_planning_without_system_section() -> None:
    planning: dict[str, Any] = {"simulation": {"stage_array": []}}
    report = apply_social_costs(planning, local_pollutants="green-tax", start_year=2025)
    assert not report.changed


def test_ghg_zone_fallback_name() -> None:
    planning = _planning()
    planning["system"]["emission_zone_array"][0]["name"] = "global_co2"
    apply_social_costs(planning, carbon_price_schedule="constant")
    assert planning["system"]["emission_zone_array"][0]["price"] == 35.0


@pytest.mark.parametrize(
    ("kwargs", "match"),
    [
        ({"carbon_price_schedule": "bogus"}, "carbon_price_schedule"),
        ({"pollutant_prices": "bogus"}, "pollutant_prices"),
        ({"local_pollutants": "bogus"}, "local_pollutants"),
        ({"pollutant_prices": "epa2023-ratio"}, "needs a carbon price"),
        ({"carbon_price_schedule": "psc-cl"}, "start_year"),
        ({"local_pollutants": "green-tax"}, "start_year"),
    ],
)
def test_invalid_options(kwargs: dict[str, Any], match: str) -> None:
    with pytest.raises(ValueError, match=match):
        apply_social_costs(_planning(), **kwargs)


def test_carbon_price_needs_ghg_zone() -> None:
    planning = _planning()
    planning["system"]["emission_zone_array"] = []
    with pytest.raises(ValueError, match="global_ghg"):
        apply_social_costs(planning, carbon_price_schedule="constant")


def test_source_rate_shapes() -> None:
    assert _source_rate({"heat_rate": 2.0}, 10.0, 1e-3) == {"rate": pytest.approx(0.02)}
    assert _source_rate({"heat_rate": "hr.parquet"}, 10.0, 1e-3) == {
        "fuel_rate": pytest.approx(0.01)
    }
    assert _source_rate(
        {"heat_rate": 2.0, "heat_rate_segments": [1.0, 2.0]}, 10.0, 1e-3
    ) == {"fuel_rate": pytest.approx(0.01)}
    assert _source_rate({}, 10.0, 1e-3) is None
    assert _source_rate({"heat_rate": True}, 10.0, 1e-3) == {
        "fuel_rate": pytest.approx(0.01)
    }


def test_report_default_dict() -> None:
    d = SocialCostReport().to_dict()
    assert d["carbon_price_schedule"] == "off"
    assert d["generators_priced"] == 0


# --------------------------------------------------------------------------
# Commune map + converter options
# --------------------------------------------------------------------------


def test_load_commune_map(tmp_path: Path) -> None:
    path = tmp_path / "m.csv"
    path.write_text(
        "generator,plant,commune\nA,TER A,Mejillones\nB,,\n,TER C,Coronel\n",
        encoding="utf-8",
    )
    assert load_commune_map(path) == {"A": "Mejillones"}


def test_cli_flags_and_options(tmp_path: Path) -> None:
    parser = argparse.ArgumentParser()
    add_emissions_arguments(parser)
    args = parser.parse_args([])
    opts = social_cost_options(args)
    assert opts["carbon_price_schedule"] == "off"
    assert opts["pollutant_prices"] == "gwp100"
    assert opts["local_pollutants"] == "off"
    planning = _planning()
    before = copy.deepcopy(planning)
    report = apply_social_costs_from_options(planning, opts)
    assert planning == before and not report.changed

    cmap = tmp_path / "m.csv"
    cmap.write_text("generator,commune\nCOAL_1,Mejillones\n", encoding="utf-8")
    args = parser.parse_args(
        [
            "--carbon-price-schedule",
            "psc-cl",
            "--local-pollutants",
            "green-tax",
            "--commune-map",
            str(cmap),
            "--price-start-year",
            "2025",
            "--social-costs-file",
            str(Path(__file__).parents[1] / "data" / "social_costs" / "chile.json"),
        ]
    )
    report = apply_social_costs_from_options(
        planning, social_cost_options(args), report_path=tmp_path / "r.json"
    )
    assert report.generators_priced == ["COAL_1"]
    assert (tmp_path / "r.json").is_file()


def test_options_green_tax_needs_map() -> None:
    with pytest.raises(ValueError, match="commune-map"):
        apply_social_costs_from_options(
            _planning(), {"local_pollutants": "green-tax", "price_start_year": 2025}
        )


def test_mode_tuples() -> None:
    assert CARBON_PRICE_SCHEDULES[0] == "off"
    assert POLLUTANT_PRICE_MODES[0] == "gwp100"
    assert LOCAL_POLLUTANT_MODES[0] == "off"


def test_green_tax_unit_fuels_for_fuelless_generators() -> None:
    planning = _planning()
    fuel = {"name": "Carbon_A", "heat_content": 25.8}
    report = apply_social_costs(
        planning,
        local_pollutants="green-tax",
        start_year=2025,
        commune_map={**COMMUNES, "SOLAR": "Mejillones"},
        emission_defaults=DEFAULTS,
        # A fuel of its own wins over unit_fuels (COAL_1 keeps 0.35).
        unit_fuels={"SOLAR": (fuel, 0.5), "COAL_1": (fuel, 9.0)},
    )
    sources = {s["name"]: s for s in planning["system"]["emission_source_array"]}
    assert sources["SOLAR_so2_local"]["generator"] == 16
    assert sources["SOLAR_so2_local"]["rate"] == pytest.approx(0.5 * 25.8 * 820e-6)
    assert sources["COAL_1_so2_local"]["rate"] == pytest.approx(0.35 * 25.8 * 820e-6)
    assert "SOLAR" in report.generators_priced
    # The fuel element itself is not added to the planning.
    assert len(planning["system"]["fuel_array"]) == 4
