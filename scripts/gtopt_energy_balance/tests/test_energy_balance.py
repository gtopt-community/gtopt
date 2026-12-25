# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of gtopt_energy_balance on hand-made outputs (no solver needed)."""

from __future__ import annotations

import csv
import json
from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from gtopt_energy_balance import CaseBalance, aggregate, energy_pivot, main
from gtopt_energy_balance.balance import (
    SCENARIO_EXPECTED,
    max_statdiff,
    read_output,
)
from gtopt_energy_balance.main import long_records
from gtopt_energy_balance.products import coal_product_key, product_for

BLOCKS = [(1, 1), (1, 2), (2, 3), (2, 4)]  # (stage, block)


def _write(out: Path, cls: str, name: str, rows: list[tuple[Any, ...]]) -> None:
    d = out / cls
    d.mkdir(parents=True, exist_ok=True)
    with (d / f"{name}.csv").open("w", encoding="utf-8", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["scenario", "stage", "block", "uid", "value"])
        w.writerows(rows)


def _per_block(uid: int, values: list[float]) -> list[tuple[Any, ...]]:
    return [(1, st, bl, uid, v) for (st, bl), v in zip(BLOCKS, values)]


def _diesel_case() -> dict[str, Any]:
    """The cases/diesel_chain topology (hand solution in its README)."""
    return {
        "simulation": {
            "block_array": [{"uid": b, "duration": 1} for _, b in BLOCKS],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 2},
                {"uid": 2, "first_block": 2, "count_block": 2},
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "bus_array": [{"uid": 1, "name": "b1"}],
            "demand_array": [{"uid": 1, "name": "d1", "bus": "b1"}],
            "generator_array": [
                {"uid": 1, "name": "g_diesel", "bus": "b1"},
                {"uid": 2, "name": "g_backup", "bus": "b1"},
            ],
            "diesel_node_array": [
                {"uid": 1, "name": "terminal"},
                {"uid": 2, "name": "plant"},
            ],
            "diesel_supply_array": [
                {"uid": 1, "name": "ship", "diesel_node": "terminal"},
            ],
            "diesel_route_array": [
                {
                    "uid": 1,
                    "name": "truck",
                    "diesel_node_a": "terminal",
                    "diesel_node_b": "plant",
                    "efficiency": 0.9,
                },
            ],
            "diesel_tank_array": [
                {"uid": 1, "name": "plant_tank", "diesel_node": "plant", "eini": 2},
            ],
            "diesel_demand_array": [
                {
                    "uid": 1,
                    "name": "transport",
                    "type": "road",
                    "diesel_node": "terminal",
                    "load": 0.5,
                },
            ],
            "diesel_generator_link_array": [
                {
                    "uid": 1,
                    "name": "g_diesel_link",
                    "generator": "g_diesel",
                    "diesel_node": "plant",
                },
            ],
        },
    }


@pytest.fixture(name="diesel_out")
def fixture_diesel_out(tmp_path: Path) -> Path:
    """Outputs of a consistent diesel solution with a 10 % truck loss."""
    out = tmp_path / "output"
    # ship 2 m3/h; truck sends 1.5 m3/h, delivers 1.35; tank 2 -> 0.
    _write(out, "DieselSupply", "flow_sol", _per_block(1, [2.0] * 4))
    _write(out, "DieselRoute", "flow_sol", _per_block(1, [1.5] * 4))
    _write(out, "DieselTank", "energy_sol", _per_block(1, [1.5, 1.0, 0.5, 0.0]))
    _write(out, "DieselTank", "finp_sol", _per_block(1, [0.0] * 4))
    _write(out, "DieselTank", "fout_sol", _per_block(1, [0.5] * 4))
    _write(out, "DieselGeneratorLink", "fuel_sol", _per_block(1, [1.85] * 4))
    _write(out, "DieselDemand", "fail_sol", _per_block(1, [0.0] * 4))
    _write(
        out,
        "Generator",
        "generation_sol",
        _per_block(1, [7.4] * 4) + _per_block(2, [2.6] * 4),
    )
    _write(out, "Demand", "load_sol", _per_block(1, [10.0] * 4))
    _write(out, "Demand", "fail_sol", _per_block(1, [0.0] * 4))
    return out


def _cell(
    rows: list[Any],
    flow: str,
    product: str = "diesel",
    period: str = "stage1",
    scenario: int = 1,
) -> float:
    return sum(
        r.value
        for r in rows
        if r.flow == flow
        and r.product == product
        and r.period == period
        and r.scenario == scenario
    )


def test_diesel_balance_closes(diesel_out: Path) -> None:
    case = CaseBalance(_diesel_case(), diesel_out)
    entries = case.build()
    rows = aggregate(entries, case.products, case.probability, lambda st: f"stage{st}")
    # stage 1: imports 4, stock draw 1, power plants -3.7, losses -0.3,
    # road 1 -> STATDIFF 0.
    assert _cell(rows, "IMPORTS") == pytest.approx(4.0)
    assert _cell(rows, "STCHANAT") == pytest.approx(1.0)
    assert _cell(rows, "TOTTRANF") == pytest.approx(-3.7)
    assert _cell(rows, "DISTLOSS") == pytest.approx(-0.3)
    assert _cell(rows, "TFC") == pytest.approx(1.0)
    assert _cell(rows, "TES") == pytest.approx(5.0)
    assert max_statdiff(rows) == pytest.approx(0.0, abs=1e-9)
    # electricity: linked unit is a transformation output, backup is
    # production (fuel outside the model).
    assert _cell(rows, "TOTTRANF", "electric") == pytest.approx(14.8)
    assert _cell(rows, "INDPROD", "electric") == pytest.approx(5.2)
    assert _cell(rows, "TFC", "electric") == pytest.approx(20.0)
    # the expectation equals the only scenario
    assert _cell(rows, "IMPORTS", scenario=SCENARIO_EXPECTED) == pytest.approx(4.0)
    assert not [w for w in case.warnings if "eini" in w]


def test_energy_units_and_pivot(diesel_out: Path) -> None:
    case = CaseBalance(_diesel_case(), diesel_out)
    rows = aggregate(
        case.build(), case.products, case.probability, lambda st: "2027", basis="gcv"
    )
    imports = [r for r in rows if r.flow == "IMPORTS" and r.scenario == 1]
    assert len(imports) == 1
    # 8 m3 x 0.84 t/m3 x 10900 kcal/kg x 4.1868 kJ/kcal = 0.3067 TJ
    assert imports[0].energy_tj == pytest.approx(8 * 0.84 * 10_900 * 4.1868 / 1e6)
    recs = long_records(rows, case.products, "Tcal", "gcv", lang="es")
    header, table = energy_pivot(recs, 1, "2027", "bne_product")
    assert header[0:2] == ["flow", "detail"]
    assert "Petróleo Diésel" in header
    flows = [r[0] for r in table]
    assert flows.index("IMPORTS") < flows.index("TES") < flows.index("TFC")
    statdiff = [r for r in table if r[0] == "STATDIFF"]
    assert all(abs(float(v)) < 1e-9 for v in statdiff[0][2:])
    imp = [r for r in recs if r["flow"] == "IMPORTS" and r["scenario"] == 1]
    assert imp[0]["flow_label"] == "Importación"
    assert float(str(imp[0]["energy"])) == pytest.approx(8 * 0.84 * 10_900 / 1e6)


def test_coal_grades_blend_and_supply_types(tmp_path: Path) -> None:
    planning = {
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [{"uid": 1}],
            "scenario_array": [
                {"uid": 1, "probability_factor": 0.25},
                {"uid": 2, "probability_factor": 0.75},
            ],
        },
        "system": {
            "coal_grade_array": [
                {
                    "uid": 1,
                    "name": "sub",
                    "type": "sub_bituminous",
                    "heating_value": 20,
                },
                {"uid": 2, "name": "bit", "type": "bituminous"},
            ],
            "coal_node_array": [
                {"uid": 1, "name": "ps", "grade": "sub"},
                {"uid": 2, "name": "pb", "grade": "bit"},
            ],
            "coal_supply_array": [
                {"uid": 1, "name": "mine", "type": "mine", "coal_node": "ps"},
                {"uid": 2, "name": "rail", "type": "rail", "coal_node": "pb"},
            ],
            "coal_generator_link_array": [
                {
                    "uid": 1,
                    "name": "u1",
                    "generator": "g1",
                    "blend": [{"coal_node": "ps"}, {"coal_node": "pb"}],
                },
            ],
            "generator_array": [{"uid": 1, "name": "g1"}],
            "demand_array": [{"uid": 1, "name": "d1", "type": "mining"}],
        },
    }
    out = tmp_path / "out"
    _write(
        out,
        "CoalSupply",
        "flow_sol",
        [(1, 1, 1, 1, 4.0), (1, 1, 1, 2, 2.0), (2, 1, 1, 1, 8.0), (2, 1, 1, 2, 0.0)],
    )
    _write(
        out, "CoalGeneratorLink", "draw1_sol", [(1, 1, 1, 1, 4.0), (2, 1, 1, 1, 8.0)]
    )
    _write(
        out, "CoalGeneratorLink", "draw2_sol", [(1, 1, 1, 1, 2.0), (2, 1, 1, 1, 0.0)]
    )
    _write(out, "Generator", "generation_sol", [(1, 1, 1, 1, 10.0), (2, 1, 1, 1, 16.0)])
    _write(out, "Demand", "load_sol", [(1, 1, 1, 1, 10.0), (2, 1, 1, 1, 16.0)])
    mapping = {"coal_supply_array:rail": {"flow": "IMPORTS"}}
    case = CaseBalance(planning, out, mapping)
    rows = aggregate(case.build(), case.products, case.probability, lambda st: "y")
    sub = "coal_sub_bituminous:sub"
    assert case.products[sub].ncv == pytest.approx(20.0)
    assert _cell(rows, "INDPROD", sub, "y") == pytest.approx(4.0)
    assert _cell(rows, "IMPORTS", "coal_bituminous", "y") == pytest.approx(2.0)
    assert _cell(rows, "INDPROD", sub, "y", SCENARIO_EXPECTED) == pytest.approx(
        0.25 * 4 + 0.75 * 8
    )
    assert _cell(rows, "TOTTRANF", "electric", "y") == pytest.approx(10.0)
    mining = [r for r in rows if r.sector == "MINING" and r.scenario == 2]
    assert mining[0].value == pytest.approx(16.0)
    assert max_statdiff(rows) == pytest.approx(0.0, abs=1e-9)


def test_read_output_wide_and_missing(tmp_path: Path) -> None:
    d = tmp_path / "X"
    d.mkdir()
    with (d / "flow_sol.csv").open("w", encoding="utf-8", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["scenario", "stage", "block", "uid:3", "uid:4"])
        w.writerow([1, 1, 1, 1.5, 2.5])
    t = read_output(tmp_path, "X", "flow_sol")
    assert t.values == {(1, 1, 1, 3): 1.5, (1, 1, 1, 4): 2.5}
    assert not t.missing
    missing = read_output(tmp_path, "Y", "flow_sol")
    assert not missing.values and missing.missing


def test_missing_stream_warns(diesel_out: Path) -> None:
    """A missing output stream is reported, not read as zeros silently."""
    (diesel_out / "Generator" / "generation_sol.csv").unlink()
    case = CaseBalance(_diesel_case(), diesel_out)
    case.build()
    hits = [w for w in case.warnings if "Generator/generation_sol" in w]
    assert len(hits) == 1, case.warnings  # once, not per generator
    assert "output stream missing" in hits[0]


def test_complete_outputs_do_not_warn_missing(diesel_out: Path) -> None:
    case = CaseBalance(_diesel_case(), diesel_out)
    case.build()
    assert not [w for w in case.warnings if "output stream missing" in w]


def test_products_registry() -> None:
    diesel = product_for("diesel")
    assert diesel.ncv * 74.1 / 1000 == pytest.approx(2.68, abs=0.01)
    assert diesel.gcv / diesel.ncv == pytest.approx(1.06, abs=0.01)
    assert coal_product_key("lignite") == "coal"
    with pytest.raises(KeyError, match="unknown energy product"):
        product_for("plutonium")


def test_cli_writes_report(
    diesel_out: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    case_json = tmp_path / "case.json"
    case_json.write_text(json.dumps(_diesel_case()), encoding="utf-8")
    report = tmp_path / "report"
    rc = main(
        [
            str(case_json),
            "-o",
            str(diesel_out),
            "-r",
            str(report),
            "--stage-periods",
            "1=2027,2=2027",
            "--energy-unit",
            "Tcal",
            "--columns",
            "bne",
            "--lang",
            "es",
            "--basis",
            "gcv",
        ]
    )
    assert rc == 0
    assert (report / "energy_balance.parquet").exists()
    with (report / "energy_balance_s1_2027.csv").open(encoding="utf-8") as fh:
        table = list(csv.reader(fh))
    assert table[0][2] in ("Petróleo Diésel", "Electricidad")
    assert "max relative |STATDIFF|" in capsys.readouterr().out


def test_cli_flags_unbalanced(diesel_out: Path, tmp_path: Path) -> None:
    planning = _diesel_case()
    planning["system"]["diesel_route_array"][0]["efficiency"] = 1.0
    case_json = tmp_path / "case.json"
    case_json.write_text(json.dumps(planning), encoding="utf-8")
    rc = main([str(case_json), "-o", str(diesel_out), "-r", str(tmp_path / "r")])
    assert rc == 1  # 0.3 m3 per stage now unaccounted


def test_warnings_and_parquet_input(tmp_path: Path) -> None:
    planning = {
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "diesel_node_array": [{"uid": 1, "name": "n"}],
            "diesel_supply_array": [
                {"uid": 1, "name": "enap", "type": "refinery", "diesel_node": "n"},
            ],
            "diesel_route_array": [
                {
                    "uid": 1,
                    "name": "r",
                    "diesel_node_a": "n",
                    "diesel_node_b": "n",
                    "efficiency": [[0.9]],
                },
            ],
            "diesel_tank_array": [{"uid": 1, "name": "t", "diesel_node": "n"}],
            "diesel_demand_array": [
                {"uid": 1, "name": "x", "diesel_node": "n", "load": [[1]]},
            ],
            "line_array": [{"uid": 1, "name": "l"}],
        },
    }
    out = tmp_path / "out"
    (out / "DieselSupply").mkdir(parents=True)
    pq.write_table(
        pa.table(
            {"scenario": [1], "stage": [1], "block": [1], "uid": [1], "value": [3.0]}
        ),
        out / "DieselSupply" / "flow_sol.parquet",
    )
    _write(out, "DieselTank", "energy_sol", [(1, 1, 1, 1, 3.0)])
    case = CaseBalance(planning, out)
    rows = aggregate(case.build(), case.products, case.probability, lambda st: "y")
    text = "\n".join(case.warnings)
    assert "refinery crude input allocated at energy efficiency 1" in text
    assert "scheduled efficiency not supported" in text
    assert "no scalar eini" in text
    assert "no served/load output" in text
    assert "line losses" in text
    refinery = [
        r
        for r in rows
        if r.process == "TREFINER" and r.scenario == 1 and r.product == "diesel"
    ]
    assert refinery[0].value == pytest.approx(3.0)
    assert _cell(rows, "STCHANAT", period="y") == pytest.approx(-3.0)


def test_sparse_partitioned_outputs(tmp_path: Path) -> None:
    """gtopt writes ``<field>_sol_s<scene>_p<phase>.csv`` and omits zeros.

    The tank values are those of the real cases/diesel_chain HiGHS run:
    the level is 0 at the end of both stages, so it is never written.
    """
    out = tmp_path / "output"

    def part(cls: str, name: str, rows: list[tuple[Any, ...]]) -> None:
        _write(out, cls, f"{name}_s0_p0", rows)

    part("DieselSupply", "flow_sol", _per_block(1, [2.0] * 4))
    part("DieselRoute", "flow_sol", _per_block(1, [1.5] * 4))
    part("DieselTank", "eini_sol", [(1, 1, 0, 1, 2.0)])
    part("DieselTank", "energy_sol", [(1, 1, 1, 1, 1.0), (1, 2, 3, 1, 1.0)])
    part("DieselTank", "finp_sol", [(1, 2, 3, 1, 1.0)])
    part(
        "DieselTank",
        "fout_sol",
        [(1, 1, 1, 1, 1.0), (1, 1, 2, 1, 1.0), (1, 2, 4, 1, 1.0)],
    )
    part(
        "DieselGeneratorLink",
        "fuel_sol",
        [
            (1, 1, 1, 1, 2.35),
            (1, 1, 2, 1, 2.35),
            (1, 2, 3, 1, 0.35),
            (1, 2, 4, 1, 2.35),
        ],
    )
    part("DieselDemand", "load_sol", _per_block(1, [0.5] * 4))
    planning = _diesel_case()
    planning["system"]["diesel_tank_array"][0].pop("eini")
    case = CaseBalance(planning, out)
    rows = aggregate(
        case.build(), case.products, case.probability, lambda st: f"stage{st}"
    )
    assert _cell(rows, "STCHANAT", period="stage1") == pytest.approx(2.0)
    assert _cell(rows, "STCHANAT", period="stage2") == pytest.approx(0.0)
    assert _cell(rows, "TFC", period="stage2") == pytest.approx(1.0)
    assert _cell(rows, "DISTLOSS", period="stage1") == pytest.approx(-0.3)
    diesel = [r for r in rows if r.flow == "STATDIFF" and r.product == "diesel"]
    assert all(abs(r.value) < 1e-9 for r in diesel)
    assert not [w for w in case.warnings if "eini" in w]


def test_check_options_prints_effective_options(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """``--check-options`` prints the parsed options and exits 0 before
    the planning is read (the file need not exist)."""
    planning = tmp_path / "missing.json"
    with pytest.raises(SystemExit) as exc:
        main([str(planning), "--check-options", "--energy-unit", "ktoe"])
    assert exc.value.code == 0
    out = json.loads(capsys.readouterr().out)
    assert out["options"]["planning"] == str(planning)
    assert out["options"]["energy_unit"] == "ktoe"
