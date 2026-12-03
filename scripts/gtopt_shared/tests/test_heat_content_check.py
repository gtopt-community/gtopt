# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fuel unit of ``heat_content`` vs ``heat_rate``.

Synthetic dual-fuel CC train with the CEN PCP numbers of NEHUENCO_1:
``…-TG+TV_GNL_A`` 0.1916 dam3/MWh on LNG, ``…-TG+TV_DIE`` 0.1556 t/MWh on
diesel.  The same turbines burn both fuels at about the same LHV
efficiency, so the LNG side must emit far less per MWh than the diesel
side (CO2 56.1 vs 74.1 kg/GJ).
"""

from __future__ import annotations

import logging
from typing import Any

import pytest

from gtopt_shared.emissions import (
    apply_emission_defaults_from_file,
    load_emission_defaults,
)
from gtopt_shared.heat_content_check import (
    DUAL_FUEL_RATIO,
    HeatContentFinding,
    check_heat_content,
    implied_efficiencies,
)
from gtopt_shared.resources import package_data_file

_HR_LNG = 0.19160498792247815  # dam3/MWh
_HR_DIE = 0.1555991194896486  # t/MWh


def _cen_file():
    return package_data_file("gtopt_shared", "data", "emissions", "cen_chile.json")


def _cc_planning(gas_heat: float | None = None) -> dict[str, Any]:
    gas: dict[str, Any] = {"uid": 1, "name": "Gas_Colbun_A", "subtype": "lng"}
    if gas_heat is not None:
        gas["heat_content"] = gas_heat
    return {
        "system": {
            "fuel_array": [
                gas,
                {"uid": 2, "name": "Diesel_Nehuenco"},
            ],
            "generator_array": [
                {
                    "uid": 1,
                    "name": "NEHUENCO_1-TG+TV_GNL_A",
                    "fuel": "Gas_Colbun_A",
                    "heat_rate": _HR_LNG,
                },
                {
                    "uid": 2,
                    "name": "NEHUENCO_1-TG+TV_DIE",
                    "fuel": 2,
                    "heat_rate": _HR_DIE,
                },
            ],
        }
    }


def _t_per_mwh(planning: dict[str, Any], gen_name: str) -> float:
    """CO2 (combustion + upstream) per MWh, as the LP builds it."""
    system = planning["system"]
    gen = next(g for g in system["generator_array"] if g["name"] == gen_name)
    ref = gen["fuel"]
    fuel = next(f for f in system["fuel_array"] if ref in (f["uid"], f["name"]))
    co2 = next(e for e in fuel["emission_factors"] if e["emission"] == "co2")
    rate = co2.get("combustion", 0.0) + co2.get("upstream", 0.0)
    return gen["heat_rate"] * fuel["heat_content"] * rate


# ---------------------------------------------------------------------------
# Worked check on the shipped CEN table.
# ---------------------------------------------------------------------------


def test_cen_gas_heat_content_is_per_dam3():
    defaults = load_emission_defaults(_cen_file())
    for name in ("natural_gas", "lng"):
        factor = defaults.lookup(name)
        assert factor is not None
        assert factor.heat_content == pytest.approx(35.0)
    diesel = defaults.lookup("diesel")
    assert diesel is not None and diesel.heat_content == pytest.approx(43.0)


def test_cc_on_lng_emits_less_than_on_diesel(tmp_path):
    """Regression: with 48 GJ/t LNG came out at 0.61 t/MWh > diesel 0.50."""
    planning = _cc_planning()
    report = apply_emission_defaults_from_file(
        planning, _cen_file(), report_path=tmp_path / "r.json"
    )
    lng = _t_per_mwh(planning, "NEHUENCO_1-TG+TV_GNL_A")
    die = _t_per_mwh(planning, "NEHUENCO_1-TG+TV_DIE")
    # 0.1916 dam3/MWh x 35 GJ/dam3 x (0.0561 + 0.010) t/GJ
    assert lng == pytest.approx(_HR_LNG * 35.0 * 0.0661, rel=1e-9)
    assert lng == pytest.approx(0.443, abs=1e-3)
    # 0.1556 t/MWh x 43 GJ/t x 0.0741 t/GJ
    assert die == pytest.approx(0.496, abs=1e-3)
    assert lng < 0.9 * die
    effs = {g: e for g, _f, e in implied_efficiencies(planning)}
    assert effs["NEHUENCO_1-TG+TV_GNL_A"] == pytest.approx(0.537, abs=1e-3)
    assert effs["NEHUENCO_1-TG+TV_DIE"] == pytest.approx(0.538, abs=1e-3)
    assert not report.heat_content_findings
    assert not report.to_dict()["heat_content_findings"]


def test_stale_per_tonne_gas_heat_content_is_flagged(tmp_path, caplog):
    """A source that still carries 48 GJ/t (a stale overlay JSON) is kept
    but reported: the train reads 39 % on gas against 54 % on diesel."""
    planning = _cc_planning(gas_heat=48.0)
    with caplog.at_level(logging.WARNING, logger="gtopt_shared.heat_content_check"):
        report = apply_emission_defaults_from_file(
            planning, _cen_file(), report_path=tmp_path / "r.json"
        )
    assert planning["system"]["fuel_array"][0]["heat_content"] == 48.0
    assert [f["kind"] for f in report.heat_content_findings] == ["dual_fuel"]
    finding = report.heat_content_findings[0]
    assert finding["generator"] == "NEHUENCO_1-TG+TV_GNL_A"
    assert finding["efficiency"] == pytest.approx(0.3915, abs=1e-3)
    assert "NEHUENCO_1_TG+TV" in finding["detail"]
    assert "heat_content check: 1 implausible" in caplog.text


# ---------------------------------------------------------------------------
# check_heat_content unit tests.
# ---------------------------------------------------------------------------


def _planning(gens: list[dict[str, Any]], fuels: list[dict[str, Any]]) -> dict:
    return {"system": {"generator_array": gens, "fuel_array": fuels}}


def test_eta_bounds():
    fuels = [{"uid": 1, "name": "F", "heat_content": 10.0}]
    gens = [
        {"name": "hot", "fuel": 1, "heat_rate": 0.5},  # 72 %
        {"name": "cold", "fuel": 1, "heat_rate": 4.0},  # 9 %
        {"name": "ok", "fuel": 1, "heat_rate": 1.0},  # 36 %
    ]
    found = check_heat_content(_planning(gens, fuels))
    assert [(f.kind, f.generator) for f in found] == [
        ("eta_high", "hot"),
        ("eta_low", "cold"),
    ]
    assert found[0].efficiency == pytest.approx(0.72)


def test_dual_fuel_within_ratio_is_quiet():
    fuels = [
        {"uid": 1, "name": "G", "heat_content": 35.0},
        {"uid": 2, "name": "D", "heat_content": 43.0},
    ]
    # 36 % on gas, 36 % x 1.1 on diesel: within DUAL_FUEL_RATIO.
    gens = [
        {"name": "P_1-TG_GN_A", "fuel": 1, "heat_rate": 3.6 / (0.36 * 35.0)},
        {
            "name": "P_1-TG_DIE",
            "fuel": 2,
            "heat_rate": 3.6 / (0.36 * 1.1 * 43.0),
        },
    ]
    assert 1.1 < DUAL_FUEL_RATIO
    assert not check_heat_content(_planning(gens, fuels))


def test_single_fuel_machine_and_untokenised_names_are_skipped():
    fuels = [{"uid": 1, "name": "G", "heat_content": 35.0}]
    gens = [
        {"name": "P_1-TG_GN_A", "fuel": 1, "heat_rate": 0.2},
        {"name": "P_1-TG_GNL_B", "fuel": 1, "heat_rate": 0.3},
        {"name": "PLAIN", "fuel": 1, "heat_rate": 0.25},
        {"name": "GN", "fuel": 1, "heat_rate": 0.25},  # token at position 0
    ]
    assert not check_heat_content(_planning(gens, fuels))


def test_implied_efficiencies_skips_unusable_rows():
    fuels = [
        {"uid": 1, "name": "A", "heat_content": 10.0},
        {"uid": 2, "name": "B", "heat_content": "hc_schedule"},
        {"uid": 3, "name": "C"},
        "not-a-dict",
    ]
    gens = [
        {"name": "by_uid", "fuel": 1, "heat_rate": 1.0},
        {"name": "by_name", "fuel": "A", "heat_rate": 1.0},
        {"name": "by_dict_uid", "fuel": {"uid": 1}, "heat_rate": 1.0},
        {"name": "by_dict_name", "fuel": {"name": "A"}, "heat_rate": 1.0},
        {"name": "hr_schedule", "fuel": 1, "heat_rate": "heat_rate"},
        {"name": "hr_zero", "fuel": 1, "heat_rate": 0.0},
        {"name": "hc_schedule", "fuel": 2, "heat_rate": 1.0},
        {"name": "no_hc", "fuel": 3, "heat_rate": 1.0},
        {"name": "unknown_fuel", "fuel": 9, "heat_rate": 1.0},
        {"name": "bool_fuel", "fuel": True, "heat_rate": 1.0},
        {"name": "bool_hr", "fuel": 1, "heat_rate": True},
        {"name": "no_fuel", "heat_rate": 1.0},
        "not-a-dict",
    ]
    rows = implied_efficiencies(_planning(gens, fuels))
    assert [g for g, _f, _e in rows] == [
        "by_uid",
        "by_name",
        "by_dict_uid",
        "by_dict_name",
    ]
    assert all(e == pytest.approx(0.36) for *_, e in rows)


def test_empty_planning():
    assert not implied_efficiencies({})
    assert not check_heat_content({"system": {}})


def test_log_sample_is_truncated(caplog):
    fuels = [{"uid": 1, "name": "F", "heat_content": 10.0}]
    gens = [{"name": f"g{i}", "fuel": 1, "heat_rate": 0.1} for i in range(7)]
    with caplog.at_level(logging.WARNING, logger="gtopt_shared.heat_content_check"):
        found = check_heat_content(_planning(gens, fuels))
    assert len(found) == 7
    assert "7 implausible" in caplog.text and "…" in caplog.text


def test_finding_to_dict():
    f = HeatContentFinding("eta_high", "g", "F", 0.712345, "x")
    assert f.to_dict() == {
        "kind": "eta_high",
        "generator": "g",
        "fuel": "F",
        "efficiency": 0.7123,
        "detail": "x",
    }
