# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of pwxlsx2gtopt on the synthetic 4-bus workbook."""

from __future__ import annotations

import csv
import json
import logging
import math
from pathlib import Path

import pytest

from gtopt_shared.dc_reference import solve_dc_reference
from pwxlsx2gtopt import (
    CaseOptions,
    build_case,
    build_dynamics,
    dc_power_flow,
    from_sheets,
    parse_gams,
    parse_pout,
    read_dispatch,
    read_gams,
    read_workbook,
    write_case,
    write_reference,
)
from pwxlsx2gtopt.__main__ import main
from pwxlsx2gtopt._gams import GamsDataError
from pwxlsx2gtopt._reader import WorkbookError
from pwxlsx2gtopt._reference import compare_gtopt, deviation

from ._synthetic import GAMS_TEXT, sheets

# --------------------------------------------------------------------------
# reader
# --------------------------------------------------------------------------


def test_read_workbook_records(workbook: Path) -> None:
    book = read_workbook(workbook)
    assert [b.number for b in book.buses] == [1, 2, 3, 4]
    assert book.buses[1].load_mw == pytest.approx(250.0)
    assert len(book.lines) == 7
    open_line = [ln for ln in book.lines if not ln.closed]
    assert len(open_line) == 1
    extra = [ln for ln in book.lines if ln.circuit == "9"][0]
    assert extra.r == pytest.approx(0.001) and extra.b == pytest.approx(0.02)
    gens = {g.label: g for g in book.gens}
    assert gens["Peaker"].cost is None
    assert gens["Windy"].genfactor == pytest.approx(0.25)
    assert gens["Windy"].qmin is None
    assert not gens["Off"].closed
    assert book.areas[0].int_mw == pytest.approx(150.0)
    assert book.pout is not None and set(book.pout) == {1, 2, 3, 4, 9}
    assert book.pout[9].area == "Outer Land"
    assert book.pout[2].gen_mw == pytest.approx(100.0)
    assert book.pout[2].load_mw == pytest.approx(250.0)
    # the OPEN branch of the outside network is skipped
    assert all(ckt != "7" for _, ckt, _ in book.pout[2].branches)


def test_read_workbook_without_optional_sheets(tmp_path: Path) -> None:
    data = sheets()
    del data["power flows"]
    del data["Area records"]
    book = from_sheets(data)
    assert book.pout is None and not book.areas


def test_missing_sheet_and_column() -> None:
    data = sheets()
    del data["Gen records"]
    with pytest.raises(WorkbookError, match="gen records"):
        from_sheets(data)
    data = sheets()
    data["Bus records"] = [data["Bus records"][0], ("Number", "Name")]
    with pytest.raises(WorkbookError, match="Nom kV"):
        from_sheets(data)
    data["Bus records"] = [("Bus Records",)]
    with pytest.raises(WorkbookError, match="no header"):
        from_sheets(data)


def test_parse_pout_errors() -> None:
    with pytest.raises(WorkbookError, match="before any BUS"):
        parse_pout(["LOAD 1 5.0"])
    with pytest.raises(WorkbookError, match="bad BUS"):
        parse_pout(["BUS x"])
    with pytest.raises(WorkbookError, match="bad TO"):
        parse_pout(["BUS 1 A 380.0 MW % 1.0 0.0 1 S", "TO garbage"])
    with pytest.raises(WorkbookError, match="bad GENERATOR"):
        parse_pout(["BUS 1 A 380.0 MW % 1.0 0.0 1 S", "GENERATOR"])


# --------------------------------------------------------------------------
# GAMS data blocks
# --------------------------------------------------------------------------


def test_parse_gams_data(gams_file: Path) -> None:
    data = read_gams(gams_file)
    assert data.scalars == {"Sb": 100.0, "Dt": 0.025, "angle_limit": 110.0}
    assert data.notes["clearing time"] == pytest.approx(0.2)
    assert data.notes["fault bus"] == pytest.approx(3.0)
    assert data.param("H")["1"] == pytest.approx(26.4)
    assert data.param("nothing") == {}
    assert data.shunts_pu() == {"3": pytest.approx(1.733)}
    fault = data.fault()
    assert fault is not None and fault[0] == "3" and fault[1] < -1e5
    assert [(i, j) for i, j, _ in data.outage_pairs()] == [("1", "3")]


def test_parse_gams_without_fault_tables() -> None:
    data = parse_gams("Parameters\n    H(g) /1 3/\n")
    assert data.fault() is None and not data.outage_pairs()
    data.tables["Y"] = {("1", "1"): 1.0}
    data.tables["Y_f"] = {("1", "1"): 2.0, ("2", "2"): 2.0}
    data.tables["theta_f"] = {("1", "1"): 1.0, ("2", "2"): 1.0}
    assert data.fault() is None  # two diagonals change: ambiguous


def test_parse_gams_errors() -> None:
    with pytest.raises(GamsDataError, match="bad item"):
        parse_gams("Parameters\n    H(g) /1 3 4/\n")
    with pytest.raises(GamsDataError, match="before a header"):
        parse_gams("Table Y(b,b)\n   1   2.0\n;\n")
    with pytest.raises(GamsDataError, match="too many"):
        parse_gams("Table Y(b,b)\n          1\n   1   2.0   3.0\n;\n")
    with pytest.raises(GamsDataError, match="bad value"):
        parse_gams("Table Y(b,b)\n          1\n   1   x2\n;\n")


# --------------------------------------------------------------------------
# OPF case
# --------------------------------------------------------------------------


def _by_name(items: list[dict]) -> dict[str, dict]:
    return {i["name"]: i for i in items}


def test_opf_case_clean(workbook: Path, caplog: pytest.LogCaptureFixture) -> None:
    book = read_workbook(workbook)
    with caplog.at_level(logging.WARNING):
        case = build_case(book, CaseOptions(name="t"))
    system = case["system"]
    gens = _by_name(system["generator_array"])
    assert set(gens) == {"g1_1", "g2_1", "g3_2"}
    assert gens["g3_2"]["gcost"] == 0.0 and "no cost" in caplog.text
    assert gens["g2_1"]["pmax"] == pytest.approx(400.0)
    assert gens["g1_1"]["vset"] == pytest.approx(1.04)
    assert "qmin" not in gens["g2_1"]
    loads = _by_name(system["demand_array"])
    assert loads["x4_1"]["lmax"] == pytest.approx(50.0)  # fixed export
    assert loads["d3_1"]["qload"] == pytest.approx(20.0)
    assert "d3_2" not in loads and "d1_1" not in loads
    lines = _by_name(system["line_array"])
    assert len(lines) == 6  # the open line is dropped
    assert lines["l2_3_1"]["tmax_ab"] == pytest.approx(300.0)
    assert "tmax_ab" not in lines["l1_2_1"]
    assert lines["l1_2_1"]["reactance"] == pytest.approx(0.02 * 380**2 / 100)
    assert lines["l3_1_9"]["resistance"] == pytest.approx(0.001 * 1444)
    assert lines["l3_1_9"]["shunt_q"] == pytest.approx(2.0)
    ref_bus = [b for b in system["bus_array"] if "reference_theta" in b]
    assert [b["name"] for b in ref_bus] == ["b1"]  # largest unit
    assert case["options"]["model_options"]["scale_objective"] == 1000.0
    assert "ac_check" not in case["options"]["model_options"]
    # the independent LP: the cost-less peaker runs flat out, wind next
    ref = solve_dc_reference(case)
    assert ref.generation["g3_2"][0] == pytest.approx(200.0)
    assert ref.generation["g2_1"][0] == pytest.approx(300.0)
    assert ref.generation["g1_1"][0] == pytest.approx(0.0)


def test_opf_case_tscopf_options(workbook: Path, gams_file: Path) -> None:
    book = read_workbook(workbook)
    opts = CaseOptions(
        name="t",
        use_genfactor=True,
        wind_fraction=0.25,
        line_rating_mva=2500.0,
        power_factor=0.95,
        vmin_pu=0.9,
        vmax_pu=1.05,
        flat_vset=1.0,
        ac_check="report",
        slack_bus=2,
        gams=read_gams(gams_file),
    )
    system = build_case(book, opts)["system"]
    gens = _by_name(system["generator_array"])
    assert gens["g2_1"]["pmin"] == gens["g2_1"]["pmax"] == pytest.approx(100.0)
    assert gens["g1_1"]["vset"] == pytest.approx(1.0)
    loads = _by_name(system["demand_array"])
    assert set(loads) == {"d2", "x4_1"}  # GAMS loads replace the records
    assert loads["d2"]["qload"] == pytest.approx(250 * math.tan(math.acos(0.95)))
    buses = _by_name(system["bus_array"])
    assert buses["b3"]["shunt_q"] == pytest.approx(173.3)
    assert buses["b2"]["reference_theta"] == 0.0
    assert buses["b1"]["vmin_pu"] == pytest.approx(0.9)
    lines = _by_name(system["line_array"])
    assert lines["l1_2_1"]["smax"] == pytest.approx(2500.0)


def test_gams_loads_keep_their_q(workbook: Path, gams_file: Path) -> None:
    opts = CaseOptions(name="t", gams=read_gams(gams_file))
    loads = _by_name(
        build_case(read_workbook(workbook), opts)["system"]["demand_array"]
    )
    assert loads["d2"]["qload"] == pytest.approx(82.17)


def test_bad_options(workbook: Path) -> None:
    book = read_workbook(workbook)
    with pytest.raises(ValueError, match="operating point"):
        build_case(book, CaseOptions(operating_point="nope"))
    with pytest.raises(ValueError, match="slack-bus"):
        build_case(book, CaseOptions(slack_bus=77))
    book.pout = None
    with pytest.raises(ValueError, match="Pout"):
        build_case(book, CaseOptions(operating_point="powerworld"))


def test_slack_without_units(workbook: Path) -> None:
    book = read_workbook(workbook)
    book.gens = []
    case = build_case(book, CaseOptions(name="t"))
    assert case["system"]["bus_array"][0]["reference_theta"] == 0.0


# --------------------------------------------------------------------------
# PowerWorld operating point and the power-flow reference
# --------------------------------------------------------------------------


def test_powerworld_point(workbook: Path, tmp_path: Path) -> None:
    book = read_workbook(workbook)
    case = build_case(book, CaseOptions(name="pf", operating_point="powerworld"))
    system = case["system"]
    gens = _by_name(system["generator_array"])
    # bus 1 injects 500 MW: the slack, with a +-50 MW margin
    assert gens["slack1"]["pmin"] == pytest.approx(450.0)
    assert "pf_g1" not in gens
    loads = _by_name(system["demand_array"])
    assert loads["pf_d2"]["lmax"] == pytest.approx(150.0)
    assert loads["pf_d3"]["lmax"] == pytest.approx(350.0)  # 200 load + 150 tie
    assert loads["pf_d4"]["lmax"] == pytest.approx(50.0)
    lines = _by_name(system["line_array"])
    assert "l3_1_9" not in lines  # not in the Pout report
    slack = _by_name(system["bus_array"])["b1"]
    assert slack["reference_theta"] == pytest.approx(math.radians(10.0))

    angles, flows = dc_power_flow(book, 1)
    dev = deviation(book, angles, flows)
    assert dev.angle_deg < 0.006 and dev.flow_mw < 1e-3

    # the reference LP reproduces the same flows
    ref = solve_dc_reference(case)
    assert ref.flow["l2_3_1"][0] == pytest.approx(flows["l2_3_1"], abs=1e-6)

    bus_csv, flow_csv = write_reference(book, tmp_path)
    rows = list(csv.DictReader(bus_csv.open(encoding="utf-8")))
    assert [int(r["bus"]) for r in rows] == [1, 2, 3, 4]
    assert len(list(csv.DictReader(flow_csv.open(encoding="utf-8")))) == 5

    # a fake gtopt output equal to the DC solution compares to ~0
    out = tmp_path / "out"
    (out / "Bus").mkdir(parents=True)
    (out / "Line").mkdir()
    uid_of = {int(b["name"][1:]): b["uid"] for b in system["bus_array"]}
    with (out / "Bus" / "theta_sol_s0.csv").open("w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["scenario", "stage", "block", "uid", "value"])
        for b, a in angles.items():
            w.writerow([1, 1, 1, uid_of[b], math.radians(a)])
    with (out / "Line" / "flow_sol.csv").open("w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["scenario", "stage", "block", "uid", "value"])
        for ln in system["line_array"]:
            w.writerow([1, 1, 1, ln["uid"], flows[ln["name"]]])
    dev = compare_gtopt(book, case, out)
    assert dev.angle_deg < 0.006 and dev.flow_mw < 1e-3
    assert (
        main([str(workbook), "--operating-point", "powerworld", "--compare", str(out)])
        == 0
    )
    missing = str(tmp_path / "missing")
    assert (
        main([str(workbook), "--operating-point", "powerworld", "--compare", missing])
        == 2
    )


def test_powerworld_slack_with_explicit_bus(workbook: Path) -> None:
    book = read_workbook(workbook)
    case = build_case(
        book, CaseOptions(operating_point="powerworld", slack_bus=3, flat_vset=1.02)
    )
    gens = _by_name(case["system"]["generator_array"])
    assert gens["slack3"]["pmin"] == 0.0 and gens["slack3"]["vset"] == 1.02
    assert "pf_g1" in gens


# --------------------------------------------------------------------------
# gtopt-dynamics inputs
# --------------------------------------------------------------------------


def test_dynamics(workbook: Path, gams_file: Path, tmp_path: Path) -> None:
    book = read_workbook(workbook)
    gams = read_gams(gams_file)
    opts = CaseOptions(name="t", wind_fraction=0.25, gams=gams)
    net, dyn, ref = build_dynamics(book, opts, gams)
    types = {b["uid"]: b["type"] for b in net["bus_array"]}
    assert types == {1: "slack", 2: "pq", 3: "pv", 4: "pv"}
    assert _by_name(net["bus_array"])["b3"]["b_shunt"] == pytest.approx(173.3)
    gens = _by_name(net["generator_array"])
    assert gens["g2_1"]["pgen"] == pytest.approx(100.0)  # 0.25 x 400
    assert gens["g4_1"]["pgen"] == pytest.approx(-50.0)
    assert [m["name"] for m in dyn["gencls_array"]] == [
        "g1_1.gencls",
        "g3_2.gencls",
        "g4_1.gencls",
    ]
    assert dyn["gencls_array"][0]["h"] == pytest.approx(26.4)
    assert [d["p"] for d in net["demand_array"]] == [pytest.approx(250.0)]
    assert dyn["zip_load_array"][0]["pz"] == 1.0
    kinds = [(e["type"], e.get("bus"), e.get("line")) for e in dyn["event_array"]]
    assert kinds[:2] == [("bus_fault", 3, None), ("clear_fault", 3, None)]
    assert kinds[2][0] == "line_trip"
    assert dyn["event_array"][1]["time"] == pytest.approx(0.3)
    assert ref["coi_excluded"] == ["g4_1"]
    assert ref["unmodeled_generators"] == ["g2_1"]
    assert ref["tripped_lines"] == ["open_l1_3_1", "open_l3_1_9"]
    assert ref["angle_limit_deg"] == pytest.approx(110.0)

    # dispatch from a gtopt run
    case = build_case(book, opts)
    out = tmp_path / "Generator"
    out.mkdir()
    with pytest.raises(FileNotFoundError):
        read_dispatch(tmp_path, case)
    gens = case["system"]["generator_array"]
    with (out / "generation_sol_s0.csv").open("w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["scenario", "stage", "block", "uid", "value"])
        for g in gens[:-1]:  # the last one is at 0 MW: no row (sparse output)
            w.writerow([1, 1, 1, g["uid"], 123.0])
            w.writerow([1, 1, 2, g["uid"], 999.0])
        w.writerow([1, 1, 1, 9999, 5.0])  # not in the case
    dispatch = read_dispatch(tmp_path, case)
    assert dispatch[gens[-1]["name"]] == 0.0
    assert set(dispatch.values()) == {123.0, 0.0}
    net, _dyn, ref = build_dynamics(book, opts, gams, dispatch)
    assert _by_name(net["generator_array"])["g1_1"]["pgen"] == pytest.approx(123.0)
    assert ref["dispatch"] == "gtopt OPF output"


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------


def test_cli_all_modes(workbook: Path, gams_file: Path, tmp_path: Path) -> None:
    out = tmp_path / "o"
    assert (
        main([str(workbook), "--name", "a", "-o", str(out), "--no-case-credential"])
        == 0
    )
    assert (out / "a.json").exists()
    assert (
        main(
            [
                str(workbook),
                "--name",
                "b",
                "-o",
                str(out),
                "--operating-point",
                "powerworld",
                "--reference",
                "--ac-check",
                "report",
                "--no-case-credential",
            ]
        )
        == 0
    )
    case = json.loads((out / "b.json").read_text(encoding="utf-8"))
    assert case["options"]["model_options"]["ac_check"] == "report"
    assert (out / "powerworld_buses.csv").exists()
    argv = [
        str(workbook),
        "--name",
        "c",
        "-o",
        str(out),
        "--legacy-profile",
        "tscopf",
        "--gams",
        str(gams_file),
        "--dynamics",
        "--line-rating",
        "1000",
        "--no-case-credential",
        "--dynamics-dir",
        str(out / "dyn"),
    ]
    assert main(argv) == 0
    case = json.loads((out / "c.json").read_text(encoding="utf-8"))
    line = case["system"]["line_array"][0]
    assert line["tmax_ab"] == pytest.approx(1000.0)  # explicit flag wins
    assert case["system"]["bus_array"][0]["vmax_pu"] == pytest.approx(1.05)
    for suffix in ("net.json", "dyn.json", "tscopf_reference.json"):
        assert (out / "dyn" / f"c.{suffix}").exists()
    # a --dispatch-from directory without generation output
    assert main([*argv, "--dispatch-from", str(tmp_path / "none")]) == 2


def test_cli_errors(workbook: Path, tmp_path: Path) -> None:
    with pytest.raises(SystemExit):
        main([str(workbook), "--dynamics"])
    bad = tmp_path / "bad.xlsx"
    from ._synthetic import make_workbook  # pylint: disable=import-outside-toplevel

    make_workbook(bad, drop="Bus records")
    assert main([str(bad), "-o", str(tmp_path)]) == 2


def test_cli_check_options(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    """--check-options shows the --legacy-profile values and validates
    --dynamics without --gams; nothing is read or written."""
    missing = tmp_path / "missing.xlsx"
    out = tmp_path / "out"
    with pytest.raises(SystemExit) as exc:
        main([str(missing), "--legacy-profile", "tscopf", "--check-options",
              "-o", str(out)])  # fmt: skip
    assert exc.value.code == 0
    opts = json.loads(capsys.readouterr().out)["options"]
    assert opts["line_rating"] == 2500.0 and opts["vmax"] == 1.05
    with pytest.raises(SystemExit) as exc:
        main([str(missing), "--dynamics", "--check-options", "-o", str(out)])
    assert exc.value.code == 2
    assert "--dynamics needs --gams" in capsys.readouterr().err
    assert not out.exists()


def test_write_case(workbook: Path, tmp_path: Path) -> None:
    case = build_case(read_workbook(workbook), CaseOptions(name="w"))
    path = write_case(case, tmp_path, credential=False)
    assert json.loads(path.read_text(encoding="utf-8"))["system"]["name"] == "w"


def test_gams_text_is_data_only() -> None:
    # equations after the data blocks are never parsed
    data = parse_gams(GAMS_TEXT)
    assert "total_cost" not in data.params and "z" not in data.scalars
