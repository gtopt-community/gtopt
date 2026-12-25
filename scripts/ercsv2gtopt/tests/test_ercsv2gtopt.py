# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of ercsv2gtopt on a synthetic 3-bus dataset.

The synthetic system (all values invented): units g1 (bus 1, 20 $/MWh,
100 MW, reserve offers 5 / 4 $/MW·h), g2 (bus 2, 30 $/MWh, 60 MW, 6 / 3),
g3 (bus 3, 0 MW, a synchronous condenser), a 120 MW load at bus 3 and a
triangle network whose 1-3 branch (x 0.05, 100 MW) is the shorter path.
Hand solution at 10 % reserve each way (12 MW): g1 100 MW is cheapest,
g2 covers the remaining 20 MW; the up reserve comes from g2 (6 $/MW·h,
headroom 40 MW), the down reserve also from g2 (3 < 4 $/MW·h, footroom
20 MW); no branch binds (1-3 carries 0.8·100 + 0.4·20 = 88 MW).  So every
nodal price is g2's 30 $/MWh, the up price 6 and the down price
3 $/MW·h, and the hourly cost 100·20 + 20·30 + 12·6 + 12·3 = 2708 $.
"""

from __future__ import annotations

import csv
import json
from pathlib import Path

import pytest

from ercsv2gtopt import (
    CaseOptions,
    build_case,
    load_mw,
    parse_requirement,
    read_dataset,
    reference_rows,
    write_case,
)
from ercsv2gtopt.__main__ import main
from ercsv2gtopt._reader import DatasetError
from gtopt_shared.dc_reference import solve_dc_reference

TABLES = {
    "bus_data": [
        ["Bus_id", "Gen_id", "Load_id", "Bus_type"],
        [1, 1, 0, 3],
        [2, 2, 0, 2],
        [3, 3, 1, 1],
    ],
    "gen_data": [
        [
            "Gen_id",
            "Energy_Cost",
            "Max_gen",
            "Min_gen",
            "Ramp_Limit",
            "Up_reserve_cost",
            "Dn_reserve_cost",
            "Redispatch_Cost",
            "Gen_Bus",
        ],
        [1, 20, 100, 0, 100, 5, 4, 2, 1],
        [2, 30, 60, 0, 50, 6, 3, 3, 2],
        [3, 0, 0, 0, 0, 0, 0, 0, 3],
    ],
    "branch_data": [
        ["From_Bus", "To_Bus", "Transmission_Capacity", "Reactance"],
        [1, 2, 1000, 0.1],
        [1, 3, 100, 0.05],
        [2, 3, 45, 0.1],
    ],
    "demand_data": [["Load_id", "Load_bus"], [1, 3]],
    "simulation_data": [
        ["d0", "K", "S", "T", "phi_1", "flag_ms", "L"],
        [120, 1, 100, 24, 0.9, "true", 2],
    ],
}


def write_tables(directory: Path, tables: dict | None = None, prefix: str = "") -> Path:
    """Write the semicolon tables (with a UTF-8 BOM, as the originals)."""
    directory.mkdir(parents=True, exist_ok=True)
    for name, rows in (tables or TABLES).items():
        with (directory / f"{prefix}{name}.csv").open(
            "w", encoding="utf-8-sig", newline=""
        ) as fh:
            csv.writer(fh, delimiter=";").writerows(rows)
    return directory


@pytest.fixture
def dataset(tmp_path: Path) -> Path:
    return write_tables(tmp_path / "Dataset - 3bus")


def test_read_dataset(dataset: Path) -> None:
    data = read_dataset(dataset)
    assert data.buses == [1, 2, 3] and data.reference_buses == [1]
    assert data.gens[1].ramp == pytest.approx(50.0)
    assert data.loads[0].mw is None
    assert data.simulation["flag_ms"] is True and data.hours == 24
    assert load_mw(data) == {1: 120.0}


def test_read_dataset_prefixed_and_active_load(tmp_path: Path) -> None:
    tables = dict(TABLES)
    tables["demand_data"] = [["Load_id", "Load_bus", "Active_load"], [1, 3, 90]]
    tables.pop("simulation_data")
    d = write_tables(tmp_path / "d", tables, prefix="sys_")
    (d / "._sys_bus_data.csv").write_text("junk")  # macOS resource fork
    data = read_dataset(d)
    assert load_mw(data) == {1: 90.0} and data.hours == 24


def test_read_dataset_errors(tmp_path: Path, dataset: Path) -> None:
    with pytest.raises(DatasetError, match="not a directory"):
        read_dataset(tmp_path / "missing")
    (dataset / "x_bus_data.csv").write_text("Bus_id\n1\n")
    with pytest.raises(DatasetError, match="several"):
        read_dataset(dataset)
    for name, row, msg in (
        ("gen_data", [9, 1, 1, 0, 1, 0, 0, 0, 7], "unknown bus 7"),
        ("branch_data", [1, 8, 1, 0.1], "unknown bus"),
        ("demand_data", [2, 9], "unknown bus 9"),
    ):
        tables = {k: [list(r) for r in v] for k, v in TABLES.items()}
        tables[name].append(row)
        with pytest.raises(DatasetError, match=msg):
            read_dataset(write_tables(tmp_path / name, tables))
    tables = dict(TABLES)
    tables.pop("gen_data")
    with pytest.raises(DatasetError, match="gen_data"):
        read_dataset(write_tables(tmp_path / "nogen", tables))
    tables = dict(TABLES)
    tables["branch_data"] = [["From_Bus", "To_Bus", "Reactance"], [1, 2, 0.1]]
    with pytest.raises(DatasetError, match="transmission_capacity"):
        read_dataset(write_tables(tmp_path / "nocap", tables))


def test_load_without_d0(tmp_path: Path) -> None:
    tables = dict(TABLES)
    tables["simulation_data"] = [["K"], [1]]
    data = read_dataset(write_tables(tmp_path / "nod0", tables))
    with pytest.raises(DatasetError, match="d0"):
        load_mw(data)


def test_parse_requirement() -> None:
    assert parse_requirement("10%", 120) == pytest.approx(12.0)
    assert parse_requirement(" 25 ", 120) == pytest.approx(25.0)
    with pytest.raises(ValueError, match="MW or N%"):
        parse_requirement("ten", 1)
    with pytest.raises(ValueError, match="negative"):
        parse_requirement("-1", 1)


def test_build_case_and_hand_solution(dataset: Path) -> None:
    case = build_case(read_dataset(dataset), CaseOptions(name="t", hours=3))
    system = case["system"]
    assert [g["name"] for g in system["generator_array"]] == ["g1", "g2"]
    prov = system["reserve_provision_array"][1]
    assert prov["urmax"] == pytest.approx(50.0)  # Ramp_Limit < Max_gen
    zone = system["reserve_zone_array"][0]
    assert zone["urreq"] == pytest.approx(12.0) and zone["urcost"] == 1000.0
    assert system["bus_array"][0]["reference_theta"] == 0.0
    assert len(case["simulation"]["block_array"]) == 3
    ref = solve_dc_reference(case)
    assert ref.objective == pytest.approx(3 * 2708.0)
    assert ref.generation["g1"] == pytest.approx([100.0] * 3)
    assert ref.generation["g2"] == pytest.approx([20.0] * 3)
    assert ref.lmp["b3"] == pytest.approx([30.0] * 3)
    assert ref.up_price["system"] == pytest.approx([6.0] * 3)
    assert ref.down_price["system"] == pytest.approx([3.0] * 3)
    assert ref.up_reserve["g2"][0] == pytest.approx(12.0)
    assert ref.down_reserve["g2"][0] == pytest.approx(12.0)
    assert ref.flow["l1_3_1"][0] == pytest.approx(88.0)
    rows = reference_rows(ref)
    assert rows[0] == ("total_cost", "system", 0, pytest.approx(8124.0))


def test_shortage_cost_and_parallel_lines(dataset: Path) -> None:
    data = read_dataset(dataset)
    data.branches.append(data.branches[0])
    case = build_case(
        data,
        CaseOptions(name="t", reserve_up="200", reserve_shortage_cost=77.0),
    )
    names = [ln["name"] for ln in case["system"]["line_array"]]
    assert names[-1] == "l1_2_2"
    ref = solve_dc_reference(case)
    # 160 MW of capacity, 120 served: only 40 MW of up reserve exists
    assert ref.up_price["system"][0] == pytest.approx(77.0)


def test_cli(dataset: Path, tmp_path: Path) -> None:
    out = tmp_path / "out"
    assert (
        main(
            [
                str(dataset),
                "-o",
                str(out),
                "--reference",
                "--hours",
                "2",
                "--no-case-credential",
            ]
        )
        == 0
    )
    case = json.loads((out / "er_3b.json").read_text(encoding="utf-8"))
    assert case["options"]["model_options"]["scale_objective"] == 1000.0
    rows = list(csv.DictReader((out / "er_3b_reference.csv").open()))
    assert rows[0]["value"] == "5416.0"
    assert main([str(tmp_path / "nothing"), "-o", str(out)]) == 2
    assert main([str(dataset), "--reserve-up", "x", "-o", str(out)]) == 2


def test_write_case(dataset: Path, tmp_path: Path) -> None:
    case = build_case(read_dataset(dataset), CaseOptions(name="w"))
    path = write_case(case, tmp_path, credential=False)
    assert json.loads(path.read_text(encoding="utf-8"))["system"]["name"] == "w"


@pytest.mark.parametrize(
    ("argv", "flag"),
    [
        (["--hours", "0"], "--hours"),
        (["--hours", "-1"], "--hours"),
        (["--reserve-up", "nan"], "--reserve-up"),
        (["--reserve-down", "-3%"], "--reserve-down"),
        (["--reserve-up", "x"], "--reserve-up"),
        (["--reserve-shortage-cost", "inf"], "--reserve-shortage-cost"),
        (["--demand-fail-cost", "nan"], "--demand-fail-cost"),
    ],
)
def test_check_options_rejects_out_of_range(
    argv: list[str], flag: str, capsys: pytest.CaptureFixture[str]
) -> None:
    """[regresión] --check-options returned 0 for values the conversion
    rejects, or wrote as NaN: now rc 2 naming the option, without reading
    the input."""
    with pytest.raises(SystemExit) as exc:
        main(["no-dir", *argv, "--check-options"])
    assert exc.value.code == 2
    assert flag in capsys.readouterr().err


def test_check_options_accepts_valid(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit) as exc:
        main(["no-dir", "--reserve-up", "10%", "--check-options"])
    assert exc.value.code == 0, capsys.readouterr().err


# ── H15 of the 1.5.0 review ([regresión]) ─────────────────────────────────


def test_extra_column_is_a_dataset_error(tmp_path: Path) -> None:
    """DictReader filed the surplus field under ``None`` as a list and
    ``.strip()`` crashed with an AttributeError (a traceback, rc 1)."""
    tables = dict(TABLES)
    tables["branch_data"] = [*TABLES["branch_data"], [2, 3, 45, 0.1, "extra"]]
    d = write_tables(tmp_path / "d", tables)
    with pytest.raises(DatasetError, match=r"branch_data\.csv:5: .*extra"):
        read_dataset(d)
    assert main([str(d), "--no-case-credential", "-o", str(tmp_path / "o")]) == 2


@pytest.mark.parametrize("t_value", [0, -1])
def test_non_positive_horizon_rejected(tmp_path: Path, t_value: int) -> None:
    """``opts.hours or data.hours`` ignored --hours 0 and a simulation
    ``T = -1`` wrote ``block_array: []`` / ``count_block: -1`` with rc 0."""
    tables = dict(TABLES)
    tables["simulation_data"] = [
        TABLES["simulation_data"][0],
        [120, 1, 100, t_value, 0.9, "true", 2],
    ]
    d = write_tables(tmp_path / "d", tables)
    data = read_dataset(d)
    with pytest.raises(ValueError, match="simulation T must be >= 1"):
        build_case(data, CaseOptions(name="x"))
    with pytest.raises(ValueError, match="--hours must be >= 1"):
        build_case(
            read_dataset(write_tables(tmp_path / "ok")), CaseOptions(name="x", hours=0)
        )
    assert main([str(d), "--no-case-credential", "-o", str(tmp_path / "o")]) == 2
    for bad in ("0", "-1"):
        with pytest.raises(SystemExit) as exc:
            main([str(d), "--hours", bad, "-o", str(tmp_path / "o")])
        assert exc.value.code == 2


@pytest.mark.parametrize("token", ["nan", "inf", "-inf", "NaN"])
def test_non_finite_numbers_rejected(tmp_path: Path, token: str) -> None:
    for table, row, col in (("gen_data", 1, 1), ("branch_data", 2, 3),
                            ("simulation_data", 1, 4)):  # fmt: skip
        tables = {k: [list(r) for r in v] for k, v in TABLES.items()}
        tables[table][row][col] = token
        d = write_tables(tmp_path / f"{table}-{token}", tables)
        with pytest.raises(DatasetError, match="non-finite"):
            read_dataset(d)
    with pytest.raises(ValueError, match="non-finite"):
        parse_requirement(f"{token}%", 100.0)
