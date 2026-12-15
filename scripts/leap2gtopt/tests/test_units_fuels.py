# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tables and the fuel catalogue."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from leap2gtopt.fuels import load_catalog
from leap2gtopt.units import (
    ActivityUnit,
    UnitError,
    activity_ratio,
    energy_factor,
    fold,
    is_energy_unit,
    is_share_unit,
    parse_activity_unit,
    split_intensity_unit,
)


@pytest.mark.parametrize(
    ("unit", "tj"),
    [
        ("TJ", 1.0),
        ("Terajoule", 1.0),
        ("GWh", 3.6),
        ("Gigawatt-Hour", 3.6),
        ("Tcal", 4.1868),
        ("Miles de millones Kilocalorie", 4.1868),
        ("Thousand Tonnes of Oil Equivalent", 41.868),
        ("ktoe", 41.868),
        ("Thousand Gigajoule", 1.0),
        ("Mcal", 4.1868e-6),
        ("kBOE", 6.1178632),
        ("MMBtu", 1.055056e-6),
        ("1000 GJ", 1.0),
        ("Mcal x 10^6", 4.1868),
        ("Million kWh", 3.6),
    ],
)
def test_energy_factor(unit: str, tj: float) -> None:
    assert energy_factor(unit) == pytest.approx(tj)


@pytest.mark.parametrize("unit", ["", "furlong", "Thousand", "5 parsecs"])
def test_energy_factor_unknown(unit: str) -> None:
    with pytest.raises(UnitError):
        energy_factor(unit)
    assert not is_energy_unit(unit)


def test_energy_factor_none() -> None:
    with pytest.raises(UnitError):
        energy_factor(None)  # type: ignore[arg-type]
    assert not is_energy_unit(None)
    assert is_energy_unit("PJ")


def test_share_and_fold() -> None:
    assert is_share_unit("%")
    assert is_share_unit(" Percent ")
    assert is_share_unit("% Share") and is_share_unit("Percent Efficiency")
    assert not is_share_unit(None)
    assert not is_share_unit("GJ")
    assert fold("  Energía   Útil ") == "energia util"


def test_activity_units() -> None:
    assert parse_activity_unit("Miles Ton") == ActivityUnit(1000.0, "ton")
    assert parse_activity_unit("Thousand Tonnes") == ActivityUnit(1000.0, "ton")
    assert parse_activity_unit(None) == ActivityUnit(1.0, "")
    assert parse_activity_unit("mil millones CLP 2013") == ActivityUnit(1e9, "clp")
    assert parse_activity_unit("CLP$ (2003) x 10^6") == ActivityUnit(1e6, "clp")
    efac, per = split_intensity_unit("Mcal/Ton")
    assert efac == pytest.approx(4.1868e-6)
    assert per == ActivityUnit(1.0, "ton")
    assert activity_ratio(ActivityUnit(1000.0, "ton"), per) == 1000.0
    assert activity_ratio(ActivityUnit(1.0, ""), per) == 1.0
    with pytest.raises(UnitError):
        activity_ratio(ActivityUnit(1.0, "m2"), per)
    with pytest.raises(UnitError):
        split_intensity_unit("GJ")


def test_fuel_catalog_aliases() -> None:
    cat = load_catalog()
    assert cat.resolve("Electricidad ").key == "electricity"  # type: ignore[union-attr]
    assert cat.resolve("PETRÓLEO DIÉSEL").key == "diesel"  # type: ignore[union-attr]
    assert cat.resolve("Gas Natural").route == "gas"  # type: ignore[union-attr]
    assert cat.resolve("Leña y Biomasa").key == "biomass"  # type: ignore[union-attr]
    assert cat.resolve("unobtainium") is None
    assert cat.resolve(None) is None
    assert cat.resolve("PHEV D").key == "diesel"  # type: ignore[union-attr]
    assert cat.is_technology_alias("PHEV D")
    assert not cat.is_technology_alias("Diesel")
    assert {f.key for f in cat.by_route("electric")} == {"electricity"}


def test_fuel_catalog_user_map(tmp_path: Path) -> None:
    path = tmp_path / "map.json"
    path.write_text(json.dumps({"Mystery Oil": "fuel_oil", "Diesel": "biodiesel"}))
    cat = load_catalog(path)
    assert cat.resolve("mystery oil").key == "fuel_oil"  # type: ignore[union-attr]
    assert cat.resolve("Diesel").key == "biodiesel"  # type: ignore[union-attr]
    with pytest.raises(ValueError, match="unknown fuel"):
        load_catalog({"x": "not_a_fuel"})


def test_fuel_catalog_bad_route() -> None:
    from leap2gtopt.fuels import FuelCatalog  # pylint: disable=import-outside-toplevel

    with pytest.raises(ValueError, match="route"):
        FuelCatalog({"fuels": [{"key": "x", "route": "nowhere"}]})


def test_physical_units() -> None:
    from leap2gtopt.units import physical_factor  # pylint: disable=import-outside-toplevel

    diesel = load_catalog().resolve("Diesel")
    assert diesel is not None
    assert physical_factor("Thousand Liter", diesel.physical) == pytest.approx(0.0361)
    assert physical_factor("Metric Tonne", diesel.physical) == pytest.approx(0.043)
    assert physical_factor("kg", {"tonne": 47.3}) == pytest.approx(47.3e-6)
    with pytest.raises(UnitError):
        physical_factor("Liter", {"tonne": 1.0})
    with pytest.raises(UnitError):
        physical_factor("Widget", diesel.physical)


def test_fuel_map_heating_values() -> None:
    cat = load_catalog(
        {
            "Natural Gas": {"physical": {"m3": 0.034}},
            "Lamp Oil": {"fuel": "kerosene", "physical": {"m3": 36.1}},
            "Carbón Vegetal": "charcoal",
        }
    )
    gas = cat.resolve("Natural Gas")
    assert gas is not None and gas.physical["m3"] == pytest.approx(0.034)
    assert gas.physical["thousand m3"] == pytest.approx(37.3)  # untouched
    lamp = cat.resolve("lamp oil")
    assert lamp is not None and lamp.key == "kerosene"
    assert lamp.physical["m3"] == pytest.approx(36.1)
    char = cat.resolve("Charcoal")
    assert char is not None and char.physical["tonne"] == pytest.approx(29.5)
    with pytest.raises(ValueError, match="unknown fuel"):
        load_catalog({"Unobtainium": {"physical": {"m3": 1.0}}})
