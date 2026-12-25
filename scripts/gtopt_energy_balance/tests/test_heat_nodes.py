# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Heat nodes, thermal-use fuels and the per-node balance (hand-made outputs)."""

from __future__ import annotations

import csv
import json
import math
from pathlib import Path
from typing import Any

import pytest

from gtopt_energy_balance import CaseBalance, aggregate, energy_pivot, main
from gtopt_energy_balance.balance import max_statdiff
from gtopt_energy_balance.main import long_records
from gtopt_energy_balance.products import (
    PRODUCTS,
    TJ_PER_TCAL_BNE,
    firewood_ncv,
    implied_moisture_wb,
    moisture_wet_basis,
)


def _write(out: Path, cls: str, name: str, rows: list[tuple[Any, ...]]) -> None:
    d = out / cls
    d.mkdir(parents=True, exist_ok=True)
    with (d / f"{name}.csv").open("w", encoding="utf-8", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["scenario", "stage", "block", "uid", "value"])
        w.writerows(rows)


def _two(uid: int, a: float, b: float) -> list[tuple[Any, ...]]:
    return [(1, 1, 1, uid, a), (1, 1, 2, uid, b)]


def _heat_case(hp_eff: Any = None) -> dict[str, Any]:
    return {
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "bus_array": [{"uid": 1, "name": "b1"}],
            "generator_array": [
                {"uid": 1, "name": "g", "bus": "b1"},
                {"uid": 2, "name": "bio", "bus": "b1"},
            ],
            "demand_array": [{"uid": 1, "name": "d", "bus": 1}],
            "firewood_node_array": [{"uid": 1, "name": "fw_a"}],
            "firewood_supply_array": [
                {"uid": 1, "name": "harvest", "firewood_node": "fw_a", "type": "forest"}
            ],
            "firewood_generator_link_array": [
                {"uid": 1, "name": "bio_burn", "generator": "bio", "firewood_node": 1}
            ],
            "lpg_node_array": [{"uid": 1, "name": "lpg_a"}],
            "lpg_demand_array": [
                {
                    "uid": 1,
                    "name": "cooking",
                    "lpg_node": "lpg_a",
                    "elastic": {"reference_price": 1000, "elasticity": -0.5},
                }
            ],
            "lpg_supply_array": [{"uid": 1, "name": "imp", "lpg_node": "lpg_a"}],
            "thermal_node_array": [{"uid": 1, "name": "heat_a"}],
            "thermal_demand_array": [
                {
                    "uid": 1,
                    "name": "heat_res",
                    "thermal_node": "heat_a",
                    "elastic": {"reference_price": 80, "elasticity": -0.5},
                }
            ],
            "carrier_converter_array": [
                {
                    "uid": 1,
                    "name": "stove",
                    "type": "wood_stove",
                    "from_carrier": "firewood",
                    "from_node": "fw_a",
                    "to_carrier": "thermal",
                    "to_node": "heat_a",
                    "efficiency": 2.0,
                },
                {
                    "uid": 2,
                    "name": "hp",
                    "type": "heat_pump",
                    "from_carrier": "electric",
                    "from_node": "b1",
                    "to_carrier": "thermal",
                    "to_node": "heat_a",
                    "efficiency": [[3.0, 2.0]] if hp_eff is None else hp_eff,
                },
            ],
        },
    }


def _heat_out(out: Path) -> Path:
    # firewood: 3 t/h harvested; 2 t/h to the stove, 1 t/h to the plant
    _write(out, "FirewoodSupply", "flow_sol", _two(1, 3.0, 3.0))
    _write(out, "FirewoodGeneratorLink", "fuel_sol", _two(1, 1.0, 1.0))
    _write(out, "CarrierConverter", "input_sol", _two(1, 2.0, 2.0) + _two(2, 1, 1))
    # useful heat: 4 + 3 = 7, 4 + 2 = 6 → load 7, block 2 cut by 1
    _write(out, "ThermalDemand", "load_sol", _two(1, 7.0, 7.0))
    _write(out, "ThermalDemand", "fail_sol", _two(1, 0.0, 0.0))
    _write(out, "ThermalDemand", "elastic_down_sol", _two(1, 0.0, 1.0))
    # LPG: load 1, +0.5 up step in block 1 → served 1.5 + 1 = 2.5 = supply
    _write(out, "LpgSupply", "flow_sol", _two(1, 1.5, 1.0))
    _write(out, "LpgDemand", "load_sol", _two(1, 1.0, 1.0))
    _write(out, "LpgDemand", "elastic_up_sol", _two(1, 0.5, 0.0))
    # electricity: g 2 + bio 1 = 3 = demand 2 + heat pump 1
    _write(out, "Generator", "generation_sol", _two(1, 2.0, 2.0) + _two(2, 1, 1))
    _write(out, "Demand", "load_sol", _two(1, 2.0, 2.0))
    return out


def _cell(rows: list[Any], flow: str, product: str, sector: str | None = None) -> float:
    return sum(
        r.value
        for r in rows
        if r.flow == flow
        and r.product == product
        and r.scenario == 1
        and (sector is None or r.sector == sector)
    )


def test_heat_node_balance(tmp_path: Path) -> None:
    case = CaseBalance(_heat_case(), _heat_out(tmp_path / "out"))
    rows = aggregate(case.build(), case.products, case.probability, lambda _: "y")
    # stove fuel and heat-pump electricity are household final consumption
    assert _cell(rows, "TFC", "firewood", "RESIDENT") == pytest.approx(4.0)
    assert _cell(rows, "TFC", "electric", "RESIDENT") == pytest.approx(2.0)
    assert _cell(rows, "INDPROD", "firewood") == pytest.approx(6.0)
    assert _cell(rows, "TOTTRANF", "firewood") == pytest.approx(-2.0)
    # useful block: 4·2 + (3 + 2) = 13 from devices = 7 + 6 served
    assert _cell(rows, "USEFUL_SUPPLY", "thermal") == pytest.approx(13.0)
    assert _cell(rows, "USEFUL", "thermal", "RESIDENT") == pytest.approx(13.0)
    assert _cell(rows, "USEFULDIFF", "thermal") == pytest.approx(0.0)
    assert _cell(rows, "ELASTIC", "thermal") == pytest.approx(-1.0)
    assert _cell(rows, "ELASTIC", "lpg") == pytest.approx(0.5)
    assert _cell(rows, "TFC", "lpg") == pytest.approx(2.5)
    assert max_statdiff(rows) == pytest.approx(0.0, abs=1e-12)
    assert not case.warnings


def test_heat_balance_by_node(tmp_path: Path) -> None:
    case = CaseBalance(_heat_case(), _heat_out(tmp_path / "out"))
    rows = aggregate(
        case.build(), case.products, case.probability, lambda _: "y", by_node=True
    )
    prods = {r.product for r in rows}
    assert {"firewood@fw_a", "electric@b1", "thermal@heat_a", "lpg@lpg_a"} <= prods
    assert _cell(rows, "USEFUL", "thermal@heat_a") == pytest.approx(13.0)
    assert _cell(rows, "TFC", "electric@b1") == pytest.approx(6.0)
    assert max_statdiff(rows) == pytest.approx(0.0, abs=1e-12)
    recs = long_records(rows, case.products, "TJ", "ncv")
    assert {r["node"] for r in recs} >= {"fw_a", "b1", "heat_a"}
    # the per-node table is not pivoted into the national table
    header, table = energy_pivot(recs, 1, "y")
    assert header == ["flow", "detail", "Total"] and not table


def test_scheduled_cop_and_file_backed(tmp_path: Path) -> None:
    out = _heat_out(tmp_path / "out")
    flat = CaseBalance(_heat_case(2.5), out)
    rows = aggregate(flat.build(), flat.products, flat.probability, lambda _: "y")
    assert _cell(rows, "USEFUL_SUPPLY", "thermal") == pytest.approx(13.0)
    assert _cell(rows, "USEFULDIFF", "thermal") == pytest.approx(0.0)
    per_stage = CaseBalance(_heat_case([4.0]), out)
    rows = aggregate(
        per_stage.build(), per_stage.products, per_stage.probability, lambda _: "y"
    )
    assert _cell(rows, "USEFUL_SUPPLY", "thermal") == pytest.approx(16.0)
    unset = CaseBalance(_heat_case(None), out)
    unset.planning["system"]["carrier_converter_array"][1].pop("efficiency")
    rows = aggregate(unset.build(), unset.products, unset.probability, lambda _: "y")
    assert _cell(rows, "USEFUL_SUPPLY", "thermal") == pytest.approx(10.0)
    filed = CaseBalance(_heat_case("cop_profile"), out)
    rows = aggregate(filed.build(), filed.products, filed.probability, lambda _: "y")
    assert _cell(rows, "USEFUL_SUPPLY", "thermal") == pytest.approx(8.0)
    assert any("file-backed efficiency" in w for w in filed.warnings)
    assert max_statdiff(rows) > 0.1  # useful difference is flagged


def test_cli_by_node(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    case_dir = tmp_path / "case"
    case_dir.mkdir()
    planning = case_dir / "heat.json"
    planning.write_text(json.dumps(_heat_case()), encoding="utf-8")
    _heat_out(case_dir / "output")
    assert main([str(planning), "--by-node", "--lang", "es"]) == 0
    rep = case_dir / "output" / "energy_balance"
    assert (rep / "energy_balance_by_node.csv").exists()
    assert (rep / "energy_balance_by_node.parquet").exists()
    with (rep / "energy_balance_by_node.csv").open(encoding="utf-8") as fh:
        nodes = {r["node"] for r in csv.DictReader(fh)}
    assert "heat_a" in nodes
    assert "max relative" in capsys.readouterr().out


def test_moisture_helpers() -> None:
    assert moisture_wet_basis(0.25) == pytest.approx(0.2)
    with pytest.raises(ValueError):
        moisture_wet_basis(-0.1)
    # ISO 18125: 19 GJ/t dry at w = 0.2 → 19·0.8 − 2.443·0.2
    assert firewood_ncv(0.2, 19.0) == pytest.approx(14.7114)
    with pytest.raises(ValueError):
        firewood_ncv(1.0, 19.0)
    w = implied_moisture_wb(15.6, 18.5)
    assert firewood_ncv(w, 18.5) == pytest.approx(15.6)


def test_thermal_fuel_products() -> None:
    assert TJ_PER_TCAL_BNE == pytest.approx(4.184)
    fw, pel = PRODUCTS["firewood"], PRODUCTS["pellet"]
    assert fw.biogenic and pel.biogenic and not PRODUCTS["lpg"].biogenic
    assert pel.moisture_wb == pytest.approx(0.10)
    assert PRODUCTS["kerosene"].ncv == pytest.approx(43.8 * 0.81)
    assert PRODUCTS["lpg"].gcv > PRODUCTS["lpg"].ncv
    registry = [p for p in PRODUCTS.values() if p.registry_only]
    assert len(registry) >= 15
    assert all(p.bne and p.source for p in registry)
    # no-source values are NaN and say so
    for p in registry:
        if math.isnan(p.ncv) or math.isnan(p.gcv):
            assert "no source found" in p.source


def test_pellet_node_mapping(tmp_path: Path) -> None:
    """A firewood-carrier node reported as pellets through the mapping."""
    out = _heat_out(tmp_path / "out")
    case = CaseBalance(
        _heat_case(), out, {"firewood_node_array:fw_a": {"product": "pellet"}}
    )
    rows = aggregate(case.build(), case.products, case.probability, lambda _: "y")
    assert _cell(rows, "TFC", "pellet", "RESIDENT") == pytest.approx(4.0)
    assert _cell(rows, "TFC", "firewood") == pytest.approx(0.0)
