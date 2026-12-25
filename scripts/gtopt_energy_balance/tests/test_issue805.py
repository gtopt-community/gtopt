# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""internal #805 items 5-7: refinery crude input, per-node detail, pellets."""

from __future__ import annotations

import csv
import json
from pathlib import Path
from typing import Any

import pytest

from gtopt_energy_balance import CaseBalance, aggregate, detail_rows, main
from gtopt_energy_balance.balance import max_statdiff
from gtopt_energy_balance.main import energy_pivot, long_records
from gtopt_energy_balance.products import PRODUCTS
from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream

HOURS = 8760.0
# Diesel study (studies/diesel_supply/data/assumptions.csv): ENAP 2024
# diesel output, SEC Informe Estadístico de Combustibles 2024, sheet 5.
ACONCAGUA_M3 = 1_702_801.0
BIOBIO_M3 = 1_856_656.0
IMPORT_M3 = 4_000_000.0


def _write(out: Path, cls: str, name: str, rows: list[tuple[Any, ...]]) -> None:
    d = out / cls
    d.mkdir(parents=True, exist_ok=True)
    with (d / f"{name}.csv").open("w", encoding="utf-8", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["scenario", "stage", "block", "uid", "value"])
        w.writerows(rows)


def _refinery_case() -> dict[str, Any]:
    """Two ENAP refineries and two import terminals, one year, one block."""
    return {
        "simulation": {
            "block_array": [{"uid": 1, "duration": HOURS}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "diesel_node_array": [
                {"uid": 1, "name": "quintero"},
                {"uid": 2, "name": "san_vicente"},
            ],
            "diesel_supply_array": [
                {
                    "uid": 1,
                    "name": "refinery_aconcagua",
                    "type": "refinery",
                    "diesel_node": "quintero",
                },
                {
                    "uid": 2,
                    "name": "refinery_biobio",
                    "type": "refinery",
                    "diesel_node": "san_vicente",
                },
                {
                    "uid": 3,
                    "name": "import_quintero",
                    "type": "ship",
                    "diesel_node": "quintero",
                },
                {
                    "uid": 4,
                    "name": "import_san_vicente",
                    "type": "ship",
                    "diesel_node": 2,
                },
            ],
            "diesel_tank_array": [
                {
                    "uid": 1,
                    "name": "tank_quintero",
                    "diesel_node": "quintero",
                    "eini": 1000.0,
                },
                {
                    "uid": 2,
                    "name": "tank_san_vicente",
                    "diesel_node": "san_vicente",
                    "eini": 500.0,
                },
            ],
            "diesel_demand_array": [
                {"uid": 1, "name": "d_q", "type": "transport", "diesel_node": 1},
                {"uid": 2, "name": "d_s", "type": "mining", "diesel_node": 2},
            ],
        },
    }


@pytest.fixture(name="refinery_out")
def fixture_refinery_out(tmp_path: Path) -> Path:
    """A consistent solution: each node's supply + stock draw = demand."""
    out = tmp_path / "output"
    imp_q, imp_s = 0.6 * IMPORT_M3, 0.4 * IMPORT_M3
    _write(
        out,
        "DieselSupply",
        "flow_sol",
        [
            (1, 1, 1, 1, ACONCAGUA_M3 / HOURS),
            (1, 1, 1, 2, BIOBIO_M3 / HOURS),
            (1, 1, 1, 3, imp_q / HOURS),
            (1, 1, 1, 4, imp_s / HOURS),
        ],
    )
    # tank_quintero draws 400 m3, tank_san_vicente builds 100 m3
    _write(out, "DieselTank", "efin_sol", [(1, 1, 1, 1, 600.0), (1, 1, 1, 2, 600.0)])
    load_q = ACONCAGUA_M3 + imp_q + 400.0
    load_s = BIOBIO_M3 + imp_s - 100.0
    _write(
        out,
        "DieselDemand",
        "load_sol",
        [(1, 1, 1, 1, load_q / HOURS), (1, 1, 1, 2, load_s / HOURS)],
    )
    return out


def _sum(rows: list[Any], **want: Any) -> float:
    return sum(
        r.value
        for r in rows
        if r.scenario == 1 and all(getattr(r, k) == v for k, v in want.items())
    )


# ── item 5: refinery crude input ─────────────────────────────────────────


def test_refinery_crude_input_balances(refinery_out: Path) -> None:
    case = CaseBalance(_refinery_case(), refinery_out)
    rows = aggregate(case.build(), case.products, case.probability, lambda _: "y")
    out = ACONCAGUA_M3 + BIOBIO_M3
    ratio = PRODUCTS["diesel"].ncv / PRODUCTS["crude"].ncv
    # transformation row: diesel output +, crude input -
    assert _sum(
        rows, flow="TOTTRANF", product="diesel", process="TREFINER"
    ) == pytest.approx(out)
    assert _sum(
        rows, flow="TOTTRANF", product="crude", process="TREFINER"
    ) == pytest.approx(-out * ratio)
    # the crude comes from outside the model as imports: its column closes
    assert _sum(rows, flow="IMPORTS", product="crude") == pytest.approx(out * ratio)
    assert _sum(rows, flow="STATDIFF", product="crude") == pytest.approx(0.0, abs=1e-6)
    assert max_statdiff(rows) < 1e-9
    # at efficiency 1 the transformation row nets to zero energy
    refin_tj = sum(
        r.energy_tj
        for r in rows
        if r.scenario == 1 and r.flow == "TOTTRANF" and r.process == "TREFINER"
    )
    assert refin_tj == pytest.approx(0.0, abs=1e-6)
    assert any("energy efficiency 1" in w for w in case.warnings)


def test_refinery_efficiency_and_crude_flow_mapping(refinery_out: Path) -> None:
    mapping = {
        "diesel_supply_array:refinery_aconcagua": {
            "efficiency": 0.95,
            "crude_flow": "INDPROD",
        },
        "diesel_supply_array:refinery_biobio": {"efficiency": 0.9},
    }
    case = CaseBalance(_refinery_case(), refinery_out, mapping)
    rows = aggregate(case.build(), case.products, case.probability, lambda _: "y")
    d_ncv, c_ncv = PRODUCTS["diesel"].ncv, PRODUCTS["crude"].ncv
    crude_a = ACONCAGUA_M3 * d_ncv / 0.95 / c_ncv
    crude_b = BIOBIO_M3 * d_ncv / 0.9 / c_ncv
    assert _sum(rows, flow="TOTTRANF", product="crude") == pytest.approx(
        -(crude_a + crude_b)
    )
    assert _sum(rows, flow="INDPROD", product="crude") == pytest.approx(crude_a)
    assert _sum(rows, flow="IMPORTS", product="crude") == pytest.approx(crude_b)
    # transformation loss in energy = output x (1/eff - 1)
    refin_tj = sum(
        r.energy_tj
        for r in rows
        if r.scenario == 1 and r.flow == "TOTTRANF" and r.process == "TREFINER"
    )
    loss = (ACONCAGUA_M3 * (1 / 0.95 - 1) + BIOBIO_M3 * (1 / 0.9 - 1)) * d_ncv
    assert refin_tj == pytest.approx(-loss / 1000.0)
    assert not any("energy efficiency 1" in w for w in case.warnings)


def test_refinery_pivot_layout(refinery_out: Path) -> None:
    """BNE / IEA pivot: TREFINER row, crude negative, diesel positive."""
    case = CaseBalance(_refinery_case(), refinery_out)
    rows = aggregate(case.build(), case.products, case.probability, lambda _: "y")
    records = long_records(rows, case.products, "TJ", "ncv")
    header, table = energy_pivot(records, 1, "y")
    row = next(r for r in table if r[0] == "TOTTRANF" and r[1] == "TREFINER")
    cells = dict(zip(header, row))
    assert float(str(cells["CRUDE_OIL"])) < 0.0
    assert float(str(cells["GAS_DIESEL_OIL_NONBIO"])) > 0.0
    assert float(str(cells["Total"])) == pytest.approx(0.0, abs=1e-6)


def test_refinery_bad_efficiency(refinery_out: Path) -> None:
    mapping = {"diesel_supply_array:refinery_biobio": {"efficiency": 0}}
    with pytest.raises(ValueError, match="efficiency must be > 0"):
        CaseBalance(_refinery_case(), refinery_out, mapping).build()


# ── item 6: per-terminal / per-node detail ──────────────────────────────


def test_detail_rows_per_terminal(refinery_out: Path) -> None:
    case = CaseBalance(_refinery_case(), refinery_out)
    detail = detail_rows(case.build(), case.products, case.probability, lambda _: "y")

    def cell(**want: Any) -> float:
        return _sum(detail, **want)

    # imports of each terminal, by node and by element
    assert cell(flow="IMPORTS", product="diesel", node="quintero") == pytest.approx(
        0.6 * IMPORT_M3
    )
    assert cell(
        flow="IMPORTS", node="san_vicente", element="DieselSupply:import_san_vicente"
    ) == pytest.approx(0.4 * IMPORT_M3)
    # stock change of each tank carries its node (IEA sign: draw +)
    assert cell(flow="STCHANAT", node="quintero") == pytest.approx(400.0)
    assert cell(flow="STCHANAT", node="san_vicente") == pytest.approx(-100.0)
    # refinery crude input at the refinery's node
    assert cell(flow="TOTTRANF", product="crude", node="san_vicente") == pytest.approx(
        -BIOBIO_M3 * PRODUCTS["diesel"].ncv / PRODUCTS["crude"].ncv
    )
    # final consumption per node and sector
    assert cell(flow="TFC", node="quintero", sector="TOTTRANS") > 0.0
    # every diesel entry has a node
    assert all(r.node for r in detail if r.product == "diesel")
    # the expectation row exists and the detail sums to the aggregate
    assert any(r.scenario == 0 for r in detail)
    rows = aggregate(case.build(), case.products, case.probability, lambda _: "y")
    for flow in ("IMPORTS", "STCHANAT", "TOTTRANF", "TFC"):
        assert cell(flow=flow, product="diesel") == pytest.approx(
            _sum(rows, flow=flow, product="diesel")
        )


def test_cli_writes_detail(refinery_out: Path, tmp_path: Path) -> None:
    plan = tmp_path / "case.json"
    plan.write_text(json.dumps(_refinery_case()), encoding="utf-8")
    report = tmp_path / "report"
    rc = main([str(plan), "-o", str(refinery_out), "-r", str(report)])
    assert rc == 0
    with (report / "energy_balance_detail.csv").open(encoding="utf-8") as fh:
        recs = list(csv.DictReader(fh))
    assert (report / "energy_balance_detail.parquet").exists()
    terminals = {
        r["node"]
        for r in recs
        if r["flow"] == "IMPORTS" and r["product"] == "diesel" and r["scenario"] == "1"
    }
    assert terminals == {"quintero", "san_vicente"}
    assert {"element", "node", "energy"} <= set(recs[0])


# ── item 7: pellets without a mapping file ──────────────────────────────


def _pellet_case(mixed: bool = False) -> dict[str, Any]:
    supplies = [
        {"uid": 1, "name": "forest", "type": "forest", "firewood_node": "wood"},
        {"uid": 2, "name": "mill", "type": "pellet_plant", "firewood_node": 2},
    ]
    if mixed:
        supplies.append(
            {"uid": 3, "name": "forest_b", "type": "forest", "firewood_node": "pel"}
        )
    return {
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [{"uid": 1}],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "firewood_node_array": [
                {"uid": 1, "name": "wood"},
                {"uid": 2, "name": "pel"},
            ],
            "firewood_supply_array": supplies,
            "firewood_demand_array": [
                {"uid": 1, "name": "d_wood", "type": "residential", "firewood_node": 1},
                {"uid": 2, "name": "d_pel", "type": "residential", "firewood_node": 2},
            ],
        },
    }


@pytest.fixture(name="pellet_out")
def fixture_pellet_out(tmp_path: Path) -> Path:
    out = tmp_path / "output"
    _write(
        out,
        "FirewoodSupply",
        "flow_sol",
        [(1, 1, 1, 1, 5.0), (1, 1, 1, 2, 2.0), (1, 1, 1, 3, 0.0)],
    )
    _write(out, "FirewoodDemand", "load_sol", [(1, 1, 1, 1, 5.0), (1, 1, 1, 2, 2.0)])
    return out


def test_pellet_mill_node_is_pellet_by_default(pellet_out: Path) -> None:
    case = CaseBalance(_pellet_case(), pellet_out)
    rows = aggregate(case.build(), case.products, case.probability, lambda _: "y")
    assert _sum(rows, flow="INDPROD", product="pellet") == pytest.approx(2.0)
    assert _sum(rows, flow="TFC", product="pellet") == pytest.approx(2.0)
    assert _sum(rows, flow="INDPROD", product="firewood") == pytest.approx(5.0)
    assert _sum(rows, flow="TFC", product="firewood") == pytest.approx(5.0)
    assert max_statdiff(rows) < 1e-12
    assert not case.warnings


def test_pellet_mapping_still_wins(pellet_out: Path) -> None:
    mapping = {"firewood_node_array:pel": {"product": "firewood"}}
    case = CaseBalance(_pellet_case(), pellet_out, mapping)
    rows = aggregate(case.build(), case.products, case.probability, lambda _: "y")
    assert _sum(rows, flow="TFC", product="firewood") == pytest.approx(7.0)
    assert _sum(rows, flow="TFC", product="pellet") == pytest.approx(0.0)


def test_mixed_pellet_node_warns(pellet_out: Path) -> None:
    case = CaseBalance(_pellet_case(mixed=True), pellet_out)
    rows = aggregate(case.build(), case.products, case.probability, lambda _: "y")
    assert _sum(rows, flow="TFC", product="firewood") == pytest.approx(7.0)
    assert any("pellet_plant and other supplies" in w for w in case.warnings)


# ── output layouts (per_phase / per_scene, internal #806 review) ────────


def _two_phase_case() -> dict[str, Any]:
    case = _refinery_case()
    case["simulation"] = {
        "block_array": [{"uid": 1, "duration": 10}, {"uid": 2, "duration": 20}],
        "stage_array": [
            {"uid": 1, "first_block": 0, "count_block": 1},
            {"uid": 2, "first_block": 1, "count_block": 1},
        ],
        "phase_array": [
            {"uid": 1, "first_stage": 0, "count_stage": 1},
            {"uid": 2, "first_stage": 1, "count_stage": 1},
        ],
        "scenario_array": [{"uid": 1}],
    }
    case["system"]["diesel_tank_array"] = []
    return case


def _layout_outputs(root: Path, layout: str, fmt: str) -> None:
    """Supply and demand of the two-phase case in one gtopt layout.

    Phase 1 = stage 1 / block 1, phase 2 = stage 2 / block 2 (scene 1).
    """
    supply = {
        (1, 1): long_table([(1, 1, 1, u, v) for u, v in ((1, 4.0), (3, 6.0))]),
        (1, 2): long_table([(1, 2, 2, u, v) for u, v in ((2, 3.0), (4, 1.0))]),
    }
    demand = {
        (1, 1): long_table([(1, 1, 1, 1, 10.0)]),
        (1, 2): long_table([(1, 2, 2, 2, 4.0)]),
    }
    write_stream(root, "DieselSupply/flow_sol", supply, layout=layout, fmt=fmt)
    write_stream(root, "DieselDemand/load_sol", demand, layout=layout, fmt=fmt)


@pytest.mark.parametrize("fmt", ["parquet", "csv"])
@pytest.mark.parametrize("layout", LAYOUTS)
def test_reads_every_output_layout(tmp_path: Path, layout: str, fmt: str) -> None:
    out = tmp_path / "output"
    _layout_outputs(out, layout, fmt)
    if fmt == "parquet":
        leaf = out / "DieselSupply" / "flow_sol.parquet" / "scene=1"
        assert (leaf / "part.parquet").exists() == (layout == "per_scene")
    case = CaseBalance(_two_phase_case(), out)
    rows = aggregate(case.build(), case.products, case.probability, lambda st: f"s{st}")

    def cell(flow: str, period: str, process: str = "") -> float:
        return sum(
            r.value
            for r in rows
            if r.scenario == 1
            and r.product == "diesel"
            and r.flow == flow
            and r.period == period
            and (not process or r.process == process)
        )

    # stage 1 (10 h): refinery 40 + import 60 = demand 100
    assert cell("TOTTRANF", "s1", "TREFINER") == pytest.approx(40.0)
    assert cell("IMPORTS", "s1") == pytest.approx(60.0)
    assert cell("TFC", "s1") == pytest.approx(100.0)
    # stage 2 (20 h): refinery 60 + import 20 = demand 80
    assert cell("TOTTRANF", "s2", "TREFINER") == pytest.approx(60.0)
    assert cell("IMPORTS", "s2") == pytest.approx(20.0)
    assert cell("TFC", "s2") == pytest.approx(80.0)
    assert max_statdiff(rows) < 1e-9
