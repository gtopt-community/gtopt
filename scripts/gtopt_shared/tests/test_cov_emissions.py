# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Coverage for :mod:`gtopt_shared.emissions` (loader, apply, overrides)."""

from __future__ import annotations

import json
import logging
from pathlib import Path

import pytest

from gtopt_shared import emissions as em


def _write_defaults(tmp_path: Path, data: object) -> Path:
    path = tmp_path / "defaults.json"
    path.write_text(json.dumps(data), encoding="utf-8")
    return path


_DEFAULTS = {
    "description": "test",
    "units": {"co2": "t/GJ"},
    "fuels": [
        "not-a-dict",
        {
            "name": "natural_gas",
            "aliases": ["gas", "gn"],
            "co2_combustion": 0.056,
            "ch4_combustion": 1e-6,
            "heat_content": 48.0,
        },
        {"name": "lng", "co2_combustion": 0.06, "co2_upstream": 0.01},
        {"name": "geothermal"},
        {"name": "biomass", "n2o_upstream": 4e-6},
        # Alias collision: 'gas' now resolves to 'other_gas' (logged).
        {"name": "other_gas", "aliases": ["gas"], "co2_combustion": 0.05},
    ],
    "generator_overrides": {
        "_comment": "ignored",
        "bad": "not-a-dict",
        "COGEN_1": {
            "type": "thermal:cogen",
            "kind": "cogen",
            "expected_fuel_match": "Gas_X",
        },
        "GEO_1": {"type_tag": "geothermal", "expected_fuel_match": "None"},
        "PLAIN_1": {"kind": "other"},
    },
}


@pytest.fixture(name="defaults")
def fixture_defaults(tmp_path, caplog):
    with caplog.at_level(logging.WARNING, logger=em.__name__):
        d = em.load_emission_defaults(_write_defaults(tmp_path, _DEFAULTS))
    assert "collides" in caplog.text
    return d


# ---------------------------------------------------------------------------
# Loader
# ---------------------------------------------------------------------------


def test_loader_errors(tmp_path):
    with pytest.raises(FileNotFoundError):
        em.load_emission_defaults(tmp_path / "missing.json")
    with pytest.raises(ValueError, match="expected a JSON object"):
        em.load_emission_defaults(_write_defaults(tmp_path, [1, 2]))
    with pytest.raises(ValueError, match="'fuels' list"):
        em.load_emission_defaults(_write_defaults(tmp_path, {"fuels": {}}))
    with pytest.raises(ValueError, match="without a 'name'"):
        em.load_emission_defaults(_write_defaults(tmp_path, {"fuels": [{"x": 1}]}))
    # Non-dict overrides section is ignored.
    d = em.load_emission_defaults(
        _write_defaults(tmp_path, {"fuels": [], "generator_overrides": [1]})
    )
    assert not d.generator_overrides


def test_loader_bundled_default():
    d = em.load_emission_defaults()
    assert d.fuels


def test_lookup_paths(defaults):
    assert defaults.lookup("x", subtype_hint="lng").name == "lng"
    # Unresolvable hint falls through to the full-name match.
    assert defaults.lookup("natural_gas", subtype_hint="zzz").name == "natural_gas"
    assert defaults.lookup("Gas_Plant_A").name == "other_gas"
    assert defaults.lookup("_leading") is None
    assert defaults.lookup("nothing") is None
    ov = defaults.override_for_generator("GEO_1")
    assert ov is not None and ov.expected_fuel_match is None
    assert ov.type_tag == "geothermal"


def test_report_to_dict():
    rep = em.EmissionReport(source_path="p", fuels_factor_added=("a",))
    d = rep.to_dict()
    assert d["summary"]["factor_added"] == 1
    assert d["fuels_factor_added"] == ["a"]


# ---------------------------------------------------------------------------
# Row helpers
# ---------------------------------------------------------------------------


def test_pollutants_present_and_co2_alias():
    assert em._fuel_pollutants_present({"emission_factors": "x"}) == frozenset()
    fuel = {
        "emission_factors": [
            "junk",
            {"emission": ""},
            {"emission": "CO2", "combustion": 0.0, "upstream": 0.0},
            {"emission": "ch4", "upstream": 1.0},
        ]
    }
    assert em._fuel_pollutants_present(fuel) == frozenset({"ch4"})
    assert not em._fuel_has_co2_factor(fuel)


def test_inject_rows_replaces_placeholders():
    factor = em.EmissionFactor(
        name="f",
        aliases=(),
        co2_combustion=0.0,
        co2_upstream=0.02,
        n2o_combustion=0.001,
        heat_content=10.0,
    )
    fuel = {
        "emission_factors": [
            "junk",
            {"emission": "co2", "combustion": 0.0, "upstream": 0.0},
            {"emission": "ch4", "combustion": 5.0},
        ],
        "heat_content": 3.0,
    }
    injected = em._inject_emission_rows(fuel, factor, skip_existing=frozenset())
    assert injected == {"co2", "n2o"}
    assert fuel["emission_factors"] == [
        "junk",
        {"emission": "ch4", "combustion": 5.0},
        {"emission": "co2", "upstream": 0.02},
        {"emission": "n2o", "combustion": 0.001},
    ]
    assert fuel["heat_content"] == 3.0  # existing NCV preserved
    bare: dict = {"emission_factors": None}
    em._inject_co2_row(bare, factor)
    assert bare["heat_content"] == 10.0


# ---------------------------------------------------------------------------
# apply_emission_defaults
# ---------------------------------------------------------------------------


def test_apply_buckets_and_synthesis(defaults, tmp_path):
    planning = {
        "system": {
            "fuel_array": [
                "junk",
                {"name": ""},
                {"name": "unknown_fuel"},
                {
                    "name": "mystery_with_rows",
                    "emission_factors": [{"emission": "co2", "combustion": 1.0}],
                },
                {"name": "geothermal"},
                {
                    "name": "geothermal",
                    "emission_factors": [{"emission": "co2", "combustion": 0.1}],
                },
                {
                    "name": "lng",
                    "emission_factors": [{"emission": "co2", "combustion": 0.07}],
                },
                {"name": "Gas_Plant", "subtype": "natural_gas"},
                {"name": "biomass"},
            ],
            "emission_array": ["junk", {"uid": 4, "name": "co2"}],
            "emission_zone_array": [
                "junk",
                {"uid": 2, "emissions": ["x", {"emission": "co2"}, {"emission": ""}]},
            ],
            "generator_array": [
                "junk",
                {"name": ""},
                {"name": "NO_OVERRIDE"},
                {"name": "COGEN_1", "fuel": {"name": "Other_Fuel"}},
                {"name": "GEO_1", "fuel": "Geo_Steam"},
                {"name": "PLAIN_1"},
            ],
        }
    }
    report_path = tmp_path / "rep" / "report.json"
    rep = em.apply_emission_defaults(planning, defaults, report_path=report_path)
    system = planning["system"]
    assert rep.fuels_unknown == ("unknown_fuel",)
    assert rep.fuels_zero_emission == ("geothermal",)
    assert set(rep.fuels_factor_preserved) == {"mystery_with_rows", "geothermal", "lng"}
    assert set(rep.fuels_factor_added) == {"Gas_Plant", "biomass"}
    assert "subtype" not in system["fuel_array"][7]
    # co2 already present → only ch4 / n2o rows appended.
    assert [r["name"] for r in system["emission_array"][1:]] == ["co2", "ch4", "n2o"]
    assert system["emission_array"][-1]["uid"] == 6
    assert rep.emission_array_already_present
    assert not rep.emission_array_created
    # Zone already covers co2 → a new multi-pollutant zone for ch4 + n2o.
    zone = system["emission_zone_array"][-1]
    assert zone["name"] == "global_ghg"
    assert zone["uid"] == 3
    assert "price" not in zone
    gens = {g["name"]: g for g in system["generator_array"][2:]}
    # Mismatched expected fuel → untouched.
    assert gens["COGEN_1"]["fuel"] == {"name": "Other_Fuel"}
    # Unconditional drop + type stamp.
    assert "fuel" not in gens["GEO_1"]
    assert gens["GEO_1"]["type"] == "geothermal"
    assert "type" not in gens["PLAIN_1"]
    assert set(rep.generator_overrides_applied) == {"GEO_1", "PLAIN_1"}
    assert json.loads(report_path.read_text())["summary"]["unknown_fuels"] == 1


def test_apply_cogen_override_stamps_mode(defaults):
    planning = {
        "system": {
            "fuel_array": [],
            "generator_array": [{"name": "COGEN_1", "fuel": "Gas_X"}],
        }
    }
    rep = em.apply_emission_defaults(planning, defaults)
    gen = planning["system"]["generator_array"][0]
    assert gen["type"] == "thermal:cogen"
    assert gen["cogen_mode"] == "dispatched"
    assert "fuel" not in gen
    assert not rep.emission_zone_created


def _hydro_system() -> dict:
    return {
        "fuel_array": [{"name": "lng"}],
        "junction_array": [{"name": "J1"}, {"name": "J2"}],
        "reservoir_array": [
            {"name": "R1", "junction": "J1"},
            {"name": "R2", "junction": "J2", "water_emission_value": 9.0},
            {"name": ""},
            {"name": "R3", "junction": "nowhere"},
        ],
        "turbine_array": [
            {
                "name": "T1",
                "junction_a": "J1",
                "junction_b": "J2",
                "production_factor": 2.0,
            }
        ],
        "future_cost_array": ["junk", {"cuts_file": "cuts.csv"}, {"name": "x"}],
    }


def test_apply_only_emissions_mode(defaults):
    planning = {
        "options": {"boundary_cuts_file": "old.csv", "nested": [{"a": 1}]},
        "system": _hydro_system(),
    }
    rep = em.apply_emission_defaults(
        planning, defaults, only_emissions=True, carbon_price=50.0
    )
    assert rep.emission_zone_created
    assert rep.emission_array_created
    system = planning["system"]
    zone = system["emission_zone_array"][0]
    assert zone["name"] == "global_co2"
    assert zone["price"] == 50.0
    assert planning["options"]["model_options"]["objective_mode"] == "emissions"
    assert "boundary_cuts_file" not in planning["options"]
    assert "cuts_file" not in system["future_cost_array"][1]
    # The overlay consumes the stamped water_emission_value (it is not a
    # gtopt Reservoir field, so it never reaches the planning JSON).
    assert all("water_emission_value" not in r for r in system["reservoir_array"])


def test_stamp_reservoir_emission_terminal():
    system = _hydro_system()
    stamped = em._stamp_reservoir_emission_terminal(system)
    r1, r2, _, r3 = system["reservoir_array"]
    assert r1["water_emission_value"] == pytest.approx(2.0 * 0.5 * 0.95)
    assert stamped == {"R1": pytest.approx(2.0 * 0.5 * 0.95)}
    assert r2["water_emission_value"] == 9.0  # user value kept
    assert "water_emission_value" not in r3


def test_apply_only_emissions_default_price_from_file(tmp_path):
    path = _write_defaults(tmp_path, {"fuels": [{"name": "lng", "co2_combustion": 1}]})
    planning = {
        "options": {"model_options": {"objective_mode": "cost"}},
        "system": {"fuel_array": [{"name": "lng"}]},
    }
    em.apply_emission_defaults_from_file(planning, path, only_emissions=True)
    assert planning["system"]["emission_zone_array"][0]["price"] == 35.0
    # Pre-existing objective_mode is respected.
    assert planning["options"]["model_options"]["objective_mode"] == "cost"


def test_drop_boundary_cuts_refs_counts():
    planning = {
        "a": {"boundary_cuts_file": "x"},
        "list": [{"boundary_cuts_file": "y"}],
        "system": {"future_cost_array": None},
    }
    assert em._drop_boundary_cuts_refs(planning) == 2
    assert em._drop_boundary_cuts_refs({"system": "x"}) == 0


def _coal_planning() -> dict:
    return {"system": {"fuel_array": [{"uid": 1, "name": "Carbon_X"}]}}


def test_ghg_zone_uses_gwp100_by_default():
    """the synthesised zone is tCO2-eq (AR6 GWP-100)."""
    planning = _coal_planning()
    rep = em.apply_emission_defaults(planning, em.load_emission_defaults())
    zone = planning["system"]["emission_zone_array"][-1]
    weights = {e["emission"]: e["weight"] for e in zone["emissions"]}
    assert weights == {"co2": 1.0, "ch4": 27.9, "n2o": 273.0}
    assert rep.ghg_weights == "gwp100"
    assert rep.to_dict()["ghg_weights"] == "gwp100"


def test_ghg_zone_unit_mode_keeps_mass_sum():
    planning = _coal_planning()
    em.apply_emission_defaults(
        planning, em.load_emission_defaults(), ghg_weights="unit"
    )
    zone = planning["system"]["emission_zone_array"][-1]
    assert {e["weight"] for e in zone["emissions"]} == {1.0}


def test_carried_unit_weight_zone_is_reweighted():
    """A global_ghg zone carried with the earlier unit weights (plp2gtopt
    PLEXOS overlay) is re-weighted; user weights and other zones stay."""
    planning = _coal_planning()
    planning["system"]["emission_zone_array"] = [
        {
            "uid": 1,
            "name": "global_ghg",
            "emissions": [
                {"emission": "co2", "weight": 1.0},
                {"emission": "ch4", "weight": 1.0},
                {"emission": "n2o", "weight": 300.0},
            ],
        },
        {
            "uid": 2,
            "name": "my_zone",
            "emissions": [{"emission": "ch4", "weight": 1.0}],
        },
    ]
    rep = em.apply_emission_defaults(planning, em.load_emission_defaults())
    z1, z2 = planning["system"]["emission_zone_array"][:2]
    assert [e["weight"] for e in z1["emissions"]] == [1.0, 27.9, 300.0]
    assert z2["emissions"][0]["weight"] == 1.0
    assert rep.ghg_reweighted == ("global_ghg:ch4",)


def test_ghg_weights_rejects_unknown_mode():
    with pytest.raises(ValueError, match="ghg_weights"):
        em.apply_emission_defaults(
            _coal_planning(), em.load_emission_defaults(), ghg_weights="gwp20"
        )
    with pytest.raises(ValueError, match="ghg_weights"):
        em.ghg_weight("ch4", "bogus")
    assert em.ghg_weight("CH4") == pytest.approx(27.9)
    assert em.ghg_weight("nox") == 1.0


def test_apply_ghg_weights_standalone():
    planning = {
        "system": {
            "emission_zone_array": [
                {
                    "name": "global_ghg",
                    "emissions": [
                        {"emission": "co2", "weight": 1.0},
                        {"emission": "n2o", "weight": 1.0},
                    ],
                }
            ]
        }
    }
    assert not em.apply_ghg_weights(planning, "unit")
    assert em.apply_ghg_weights(planning) == ["global_ghg:n2o"]
    weights = [
        e["weight"] for e in planning["system"]["emission_zone_array"][0]["emissions"]
    ]
    assert weights == [1.0, 273.0]
    assert not em.apply_ghg_weights({})
    with pytest.raises(ValueError, match="ghg_weights"):
        em.apply_ghg_weights(planning, "x")


def test_implausible_heat_rates_flagged_and_kept(caplog):
    """Biogas unit at ~68 GJ/MWh (CEN PCP LOMA_LOS_COLORADOS_2): warned, kept."""
    planning = {
        "system": {
            "fuel_array": [
                {"uid": 1, "name": "Biogas_A", "heat_content": 50.4},
                {"uid": 2, "name": "Gas_B", "heat_content": 48.0},
                {"uid": 3, "name": "NoHc"},
                {"uid": 4, "name": "Flag", "heat_content": True},
            ],
            "generator_array": [
                {"name": "LOMA", "fuel": "Biogas_A", "heat_rate": 1.356509042},
                {"name": "MARTA", "fuel": "Biogas_A", "heat_rate": 0.271643585},
                {"name": "CC", "fuel": "Gas_B", "heat_rate": [[0.15, 1.2, 0.0]]},
                {"name": "CHP", "fuel": "Gas_B", "heat_rate": 0.85},
                {"name": "TINY", "fuel": "Gas_B", "heat_rate": 0.01},
                {"name": "FILE", "fuel": "Gas_B", "heat_rate": "hr_file"},
                {"name": "BOOL", "fuel": "Gas_B", "heat_rate": True},
                {"name": "NOHC", "fuel": "NoHc", "heat_rate": 9.0},
                {"name": "FLAG", "fuel": "Flag", "heat_rate": 9.0},
                {"name": "SOLAR"},
                "junk",
                {"name": "DICT", "fuel": {"name": "Gas_B"}, "heat_rate": 9.0},
            ],
        }
    }
    planning["system"]["fuel_array"].append("junk")
    found = em.implausible_heat_rates(planning)
    assert [(g, f) for g, f, _ in found] == [
        ("LOMA", "Biogas_A"),
        ("CC", "Gas_B"),
        ("TINY", "Gas_B"),
    ]
    assert found[0][2] == pytest.approx(1.356509042 * 50.4)
    # The farthest value per generator: 1.2 x 48 = 57.6.  CHP at
    # 0.85 x 48 = 40.8 GJ/MWh (biomass cogeneration level) is plausible.
    assert found[1][2] == pytest.approx(57.6)
    assert found[2][2] == pytest.approx(0.48)

    with caplog.at_level(logging.WARNING, logger="gtopt_shared.emissions"):
        rep = em.apply_emission_defaults(planning, em.load_emission_defaults())
    assert "LOMA (Biogas_A: 68.4 GJ/MWh)" in caplog.text
    assert rep.to_dict()["implausible_heat_rates"][0] == {
        "generator": "LOMA",
        "fuel": "Biogas_A",
        "gj_per_mwh": pytest.approx(68.368, abs=1e-3),
    }
    # Kept as is.
    gens = planning["system"]["generator_array"]
    assert gens[0]["heat_rate"] == pytest.approx(1.356509042)


def test_plausible_heat_rates_no_warning(caplog):
    planning = {
        "system": {
            "fuel_array": [{"uid": 1, "name": "Gas_B", "heat_content": 48.0}],
            "generator_array": [{"name": "CC", "fuel": "Gas_B", "heat_rate": 0.15}],
        }
    }
    with caplog.at_level(logging.WARNING, logger="gtopt_shared.emissions"):
        rep = em.apply_emission_defaults(planning, em.load_emission_defaults())
    assert not rep.implausible_heat_rates
    assert "Heat rate x fuel heat content" not in caplog.text


def test_bundled_biomass_by_use_ch4():
    """Energy-industry vs residential biomass CH4 (IPCC 2006 Vol 2 Ch 2).

    ``biomass`` (and its leña / biomasa aliases) keeps the
    energy-industries factor of Table 2.2 (30 kg CH4/TJ); the separate
    ``biomass_residential`` entry carries Tables 2.4 / 2.5 (300 kg/TJ).
    N2O is 4 kg/TJ in both, CO2 is biogenic-zero in both.
    """
    d = em.load_emission_defaults()
    for name in ("biomass", "lena", "Leña", "Biomasa_Celco_B1"):
        hit = d.lookup(name)
        assert hit is not None and hit.name == "biomass"
        assert hit.ch4_combustion == pytest.approx(30e-6)
    for name in ("biomass_residential", "leña residencial", "firewood"):
        hit = d.lookup(name)
        assert hit is not None and hit.name == "biomass_residential"
    res = d.lookup("x", subtype_hint="biomass_residential")
    assert res is not None and res.name == "biomass_residential"
    assert res.ch4_combustion == pytest.approx(300e-6)
    assert res.n2o_combustion == pytest.approx(4e-6)
    assert res.co2_combustion == 0.0
    assert res.heat_content == pytest.approx(15.6)
    energy = d.lookup("biomass")
    assert energy is not None
    assert res.ch4_combustion == pytest.approx(10.0 * energy.ch4_combustion)
    assert res.n2o_combustion == pytest.approx(energy.n2o_combustion)


def test_bundled_defaults_have_no_alias_collisions(caplog):
    """The bundled file must not log an alias collision."""
    with caplog.at_level(logging.WARNING, logger=em.__name__):
        em.load_emission_defaults()
    assert "collides" not in caplog.text
