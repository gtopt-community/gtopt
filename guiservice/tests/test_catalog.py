# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The GUI element / option catalog generated from the JSON contract."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from guiservice import _schemas, catalog_gen

_HAS_SCRIPTS = (catalog_gen.SCRIPTS_DIR / "gtopt_shared" / "json_contracts.py").is_file()
needs_scripts = pytest.mark.skipif(not _HAS_SCRIPTS, reason="needs the scripts/ tree")


@needs_scripts
def test_catalog_is_up_to_date(capsys) -> None:
    """A contract change must be followed by ``catalog_gen --update``."""
    assert catalog_gen.main(["--check"]) == 0, capsys.readouterr().out


@needs_scripts
def test_catalog_check_reports_stale(tmp_path: Path, monkeypatch, capsys) -> None:
    stale = tmp_path / "element_catalog.json"
    stale.write_text("{}", encoding="utf-8")
    monkeypatch.setattr(catalog_gen, "CATALOG_PATH", stale)
    assert catalog_gen.main([]) == 1
    assert "stale" in capsys.readouterr().out
    assert catalog_gen.main(["--update"]) == 0
    assert catalog_gen.main(["--check"]) == 0
    missing = tmp_path / "sub" / "none.json"
    monkeypatch.setattr(catalog_gen, "CATALOG_PATH", missing)
    assert catalog_gen.main(["--check"]) == 1


def test_label_plural_key() -> None:
    assert catalog_gen.label_of("GasPipe") == "Gas Pipe"
    assert catalog_gen.plural_of("Bus") == "Buses"
    assert catalog_gen.plural_of("Battery") == "Batteries"
    assert catalog_gen.plural_of("Relay") == "Relays"
    assert catalog_gen.plural_of("Line") == "Lines"
    assert catalog_gen.element_key("gas_pipe_array") == "gas_pipe"


def test_ref_target() -> None:
    arrays = {"bus_array", "junction_array", "fuel_array"}
    assert catalog_gen.ref_target("bus_a", arrays) == "bus"
    assert catalog_gen.ref_target("fuel", arrays) == "fuel"
    assert catalog_gen.ref_target("zone", arrays) == "emission_zone"
    assert catalog_gen.ref_target("nowhere", arrays) is None


def test_catalog_covers_every_system_array() -> None:
    catalog = _schemas.load_catalog()
    arrays = {e["array"] for e in catalog["elements"].values()}
    grouped = {k for g in catalog["groups"] for k in g["elements"]}
    assert set(catalog["elements"]) == grouped
    assert {"bus_array", "line_array", "capacitor_array", "gas_pipe_array"} <= arrays
    # every array has a GUI schema (curated keys may differ: "seepage")
    assert arrays == set(_schemas.ELEMENT_TO_ARRAY_KEY.values())
    gui_keys = {k for g in _schemas.ELEMENT_GROUPS for k in g["elements"]}
    assert gui_keys == set(_schemas.ELEMENT_SCHEMAS)


def test_curated_schemas_gain_contract_fields() -> None:
    bus = {f["name"]: f for f in _schemas.ELEMENT_SCHEMAS["bus"]["fields"]}
    # geo metadata comes from the contract (folded as advanced)
    assert bus["lat"]["advanced"] is True and bus["lat"]["type"] == "number"
    assert "WGS84" in bus["lat"].get("description", "") or bus["lat"].get("unit")
    gen = {f["name"]: f for f in _schemas.ELEMENT_SCHEMAS["generator"]["fields"]}
    assert gen["bus"].get("ref") == "bus"
    assert _schemas.ELEMENT_SCHEMAS["bus"]["plural"] == "Buses"
    line = {f["name"]: f for f in _schemas.ELEMENT_SCHEMAS["line"]["fields"]}
    assert line["waypoints"]["type"] == "json"
    assert "tower" in line["waypoints"].get("description", "")


def test_option_sections() -> None:
    keys = [s["key"] for s in _schemas.OPTION_SECTIONS]
    assert keys[0] == ""
    assert "model_options" in keys and "sddp_options" in keys
    model = next(s for s in _schemas.OPTION_SECTIONS if s["key"] == "model_options")
    names = {f["name"]: f for f in model["fields"]}
    assert "demand_fail_cost" in names


def test_merge_without_catalog(tmp_path: Path) -> None:
    """A missing catalog file leaves the curated schemas usable."""
    assert _schemas.load_catalog(tmp_path / "missing.json") == {}
    bad = tmp_path / "bad.json"
    bad.write_text("{", encoding="utf-8")
    assert _schemas.load_catalog(bad) == {}


def test_catalog_json_is_valid() -> None:
    data = json.loads(_schemas.CATALOG_PATH.read_text(encoding="utf-8"))
    assert data["_doc"].startswith("GENERATED")
