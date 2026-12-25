# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of jooshaki2gtopt on synthetic 5-node workbooks."""

from __future__ import annotations

import json
from pathlib import Path

import openpyxl
import pytest

from jooshaki2gtopt.build import BuildOptions, build_planning
from jooshaki2gtopt.fmea import fmea, remove_switches
from jooshaki2gtopt.main import main
from jooshaki2gtopt.reader import (
    WorkbookError,
    detect_layout,
    parse_quantity,
    parse_ranges,
    read_workbook,
)

# Hand FMEA of the fixtures with section l5 (3-4) open: feeders S-1-2-3
# and S-4 (see conftest): EENS 9.7 MWh/yr, SAIDI 0.97 h/(cust·yr),
# SAIFI 0.28 int./(cust·yr).
EENS, SAIDI, SAIFI = 9.7, 0.97, 0.28


def test_parse_helpers() -> None:
    assert parse_ranges(" 21-24") == [21, 22, 23, 24]
    assert parse_ranges("136") == [136]
    assert parse_ranges("50-52, 60; x") == [50, 51, 52, 60]
    assert parse_quantity("5 h") == 5.0
    assert parse_quantity("26.7 k$") == pytest.approx(26700.0)
    assert parse_quantity("0.120 k$/MWh") == pytest.approx(120.0)
    assert parse_quantity(0.1) == 0.1
    assert parse_quantity("3") == 3.0
    assert parse_quantity("x y") is None
    assert parse_quantity("2 parsecs") is None
    assert parse_quantity(None) is None
    assert parse_quantity(True) is None


def test_detect_layout() -> None:
    assert detect_layout(["Nodes", "Lines"], []) == "bphe"
    assert detect_layout(["Branches", "Candidate Tie Lines"], []) == "79a7"
    assert detect_layout(["Branches"], [["Branches"], ["Branch", "Node 1"]]) == "79a7"
    assert detect_layout(["Load Nodes", "Branches"], [["From", "to"]]) == "tj2p"
    with pytest.raises(WorkbookError, match="no 'Branches'"):
        detect_layout(["Sheet"], [])


def test_read_tj2p(tj2p_xlsx: Path) -> None:
    net = read_workbook(tj2p_xlsx)
    assert net.layout == "tj2p"
    assert net.name == "5_node"
    assert [n.name for n in net.nodes] == ["n1", "n2", "n3", "n4"]
    assert net.substations == ["n5"]
    assert net.weights == {"eens": 1.0, "saidi": 2.0, "saifi": 3.0}
    assert [b.name for b in net.branches] == ["l1", "l2", "l3", "l4", "l5"]
    b2 = net.branches[1]
    assert (b2.bus_a, b2.bus_b, b2.length_km) == ("n1", "n2", 2.0)
    assert b2.failure_rate_yr == pytest.approx(0.2)
    assert (b2.repair_h, b2.switching_h) == (4.0, 1.0)


def test_read_tj2p_plain(tj2p_plain_xlsx: Path) -> None:
    net = read_workbook(tj2p_plain_xlsx, "tj2p")
    assert net.substations == ["n5"]
    assert not net.weights
    assert [b.name for b in net.branches] == ["l1", "l2", "l3", "l4"]


def test_read_79a7(x79a7_xlsx: Path) -> None:
    net = read_workbook(x79a7_xlsx)
    assert net.layout == "79a7"
    assert net.substations == ["n5"]
    ties = [b for b in net.branches if b.tie]
    assert [(t.name, t.bus_a, t.bus_b) for t in ties] == [("r1", "n3", "n4")]
    assert net.branches[0].switching_h is None
    assert net.branches[0].repair_h == 4.0


def test_read_bphe(bphe_xlsx: Path) -> None:
    net = read_workbook(bphe_xlsx)
    assert net.layout == "bphe"
    assert net.substations == ["Substation"]
    assert net.other["repair time"] == 4.0
    assert net.other["fcb inv cost"] == pytest.approx(26700.0)
    assert "odd" not in net.other
    assert net.scheme["saidi"]["reward_rate"] == pytest.approx(30000.0)
    assert net.scheme["saifi"]["penalty_rate"] == pytest.approx(70000.0)
    assert net.scheme["saidi"]["reward_cap_point"] == 0.05
    assert net.scheme["saifi"]["penalty_cap_point"] == 0.4
    tie = net.branches[-1]
    assert tie.tie and tie.failure_rate_yr is None
    assert all(b.switching_h == 1.0 for b in net.branches if not b.tie)


@pytest.mark.parametrize("fixture", ["tj2p_xlsx", "x79a7_xlsx", "bphe_xlsx"])
def test_fmea_all_layouts(fixture: str, request: pytest.FixtureRequest) -> None:
    net = read_workbook(request.getfixturevalue(fixture))
    idx = fmea(net, {"l5"})  # l5: the tj2p row of the tie (others: tie)
    # 79a7 has no switching time: upstream customers are not counted.
    if net.layout == "79a7":
        assert idx.eens == pytest.approx(2.4 + 4.0 + 1.2 + 1.6)
    else:
        assert idx.eens == pytest.approx(EENS)
        assert idx.saidi == pytest.approx(SAIDI)
    assert idx.saifi == pytest.approx(SAIFI)


def test_fmea_repair_override_and_errors(tj2p_xlsx: Path) -> None:
    net = read_workbook(tj2p_xlsx)
    # 2 h/km: l1 2 h, l2 4 h, l3 2 h, l4 2 h.
    idx = fmea(net, {"l5"}, repair_time_per_km=2.0)
    assert idx.eens == pytest.approx(
        0.1 * 2 * 6 + 0.2 * (4 * 5 + 1) + 0.1 * (2 * 3 + 3) + 0.1 * 2 * 4
    )
    with pytest.raises(ValueError, match="loop"):
        fmea(net, set())
    with pytest.raises(ValueError, match="not supplied"):
        fmea(net, {"l4", "l5"})
    alt = fmea(net, {"l3"}, substations=["n5"])
    assert alt.saifi > 0.0


def test_build_weights(tj2p_xlsx: Path) -> None:
    net = read_workbook(tj2p_xlsx)
    plan = build_planning(net)
    sysj = plan["system"]
    mo = plan["options"]["model_options"]
    assert mo["reliability_mode"] == "radial_flow"
    assert mo["network_model"] == "lindistflow"
    assert mo["scale_objective"] == 1000.0
    assert plan["simulation"]["block_array"][0]["duration"] == 8760
    buses = {b["name"]: b for b in sysj["bus_array"]}
    assert buses["n5"]["reference_theta"] == 0
    assert buses["n5"]["uid"] == 5
    assert "reference_theta" not in buses["n1"]
    assert len(sysj["line_array"]) == 5
    l2 = sysj["line_array"][1]
    assert l2["failure_rate"] == pytest.approx(0.1)
    assert l2["length"] == 2.0
    assert l2["switchable"] is True
    assert l2["tmax_ab"] == pytest.approx(20.0)
    demands = sysj["demand_array"]
    assert [d["customers"] for d in demands] == [10, 20, 30, 40]
    zone = sysj["reliability_zone_array"][0]
    assert zone["eens_cost"] == 1.0
    assert zone["saidi_incentive_rate"] == 2.0
    assert zone["saifi_incentive_rate"] == 3.0
    assert zone["saidi_benchmark"] == 0.0


def test_build_options(tj2p_xlsx: Path) -> None:
    net = read_workbook(tj2p_xlsx)
    plan = build_planning(
        net,
        BuildOptions(
            switchable="none",
            open_branches=("l5",),
            eens_weight=7.0,
            repair_time_per_km=3.0,
            rating_mw=9.0,
            ohm_per_km=(0.5, 0.5),
            upstream_form="first_branch",
        ),
    )
    lines = plan["system"]["line_array"]
    assert [ln["name"] for ln in lines] == ["l1", "l2", "l3", "l4"]
    assert all("switchable" not in ln for ln in lines)
    assert lines[1]["repair_time"] == pytest.approx(6.0)
    assert lines[1]["resistance"] == pytest.approx(1.0)
    assert lines[0]["tmax_ba"] == 9.0
    zone = plan["system"]["reliability_zone_array"][0]
    assert zone["eens_cost"] == 7.0
    mo = plan["options"]["model_options"]
    assert mo["reliability_upstream_form"] == "first_branch"
    with pytest.raises(ValueError, match="unknown section"):
        build_planning(net, BuildOptions(open_branches=("l99",)))
    with pytest.raises(ValueError, match="no reward-penalty"):
        build_planning(net, BuildOptions(objective="scheme"))


def test_build_79a7_ties(x79a7_xlsx: Path) -> None:
    net = read_workbook(x79a7_xlsx)
    plan = build_planning(net, BuildOptions(ties="switchable", switching_time=0.5))
    lines = plan["system"]["line_array"]
    tie = lines[-1]
    assert tie["name"] == "r1"
    assert tie["switchable"] is True
    assert "failure_rate" not in tie
    assert tie["length"] == 1.0
    assert lines[0]["switching_time"] == 0.5
    closed = build_planning(net, BuildOptions(switchable="none"))
    assert [ln["name"] for ln in closed["system"]["line_array"]] == [
        "l1",
        "l2",
        "l3",
        "l4",
    ]


def test_build_bphe_scheme(bphe_xlsx: Path) -> None:
    net = read_workbook(bphe_xlsx)
    plan = build_planning(net)
    zone = plan["system"]["reliability_zone_array"][0]
    assert zone["eens_cost"] == pytest.approx(120.0)
    assert zone["saidi_reward_rate"] == pytest.approx(30000.0)
    assert zone["saifi_penalty_cap_point"] == 0.4
    assert "saidi_incentive_rate" not in zone
    buses = {b["name"]: b for b in plan["system"]["bus_array"]}
    assert buses["Substation"]["reference_theta"] == 0
    weights = build_planning(net, BuildOptions(objective="weights"))
    wz = weights["system"]["reliability_zone_array"][0]
    assert wz["saidi_incentive_rate"] == 1.0
    net.other.clear()
    noeens = build_planning(net)["system"]["reliability_zone_array"][0]
    assert "eens_cost" not in noeens


def test_build_no_substation(tj2p_xlsx: Path) -> None:
    net = read_workbook(tj2p_xlsx)
    net.substations = []
    with pytest.raises(ValueError, match="no substation"):
        build_planning(net)
    plan = build_planning(net, BuildOptions(substations=("n5",)))
    assert plan["system"]["generator_array"][0]["bus"] == 5


def test_uid_collision(tj2p_xlsx: Path) -> None:
    net = read_workbook(tj2p_xlsx)
    net.nodes[3].name = "feeder_a"
    for b in net.branches:
        b.bus_a = "feeder_a" if b.bus_a == "n4" else b.bus_a
        b.bus_b = "feeder_a" if b.bus_b == "n4" else b.bus_b
    plan = build_planning(net)
    uids = {b["name"]: b["uid"] for b in plan["system"]["bus_array"]}
    assert len(set(uids.values())) == len(uids)
    assert uids["feeder_a"] == 4


def test_read_errors(tmp_path: Path, tj2p_xlsx: Path) -> None:
    wb = openpyxl.Workbook()
    path = tmp_path / "bad.xlsx"
    wb.save(path)
    with pytest.raises(WorkbookError):
        read_workbook(path)
    with pytest.raises(WorkbookError, match="unknown layout"):
        read_workbook(tj2p_xlsx, "nope")
    with pytest.raises(WorkbookError, match="missing sheet"):
        read_workbook(tj2p_xlsx, "bphe")
    wb2 = openpyxl.Workbook()
    ws = wb2.active
    assert ws is not None
    ws.title = "Branches"
    ws.append(
        [
            "From",
            "to ",
            "Length (km)",
            "Repair Time (h)",
            "Switching Time (h)",
            "Failure rate",
        ]
    )
    nodes = wb2.create_sheet("Nodes")
    nodes.append(["Node", "Average Load (MW)", "Number of Customers"])
    path2 = tmp_path / "empty.xlsx"
    wb2.save(path2)
    with pytest.raises(WorkbookError, match="no nodes"):
        read_workbook(path2)
    wb3 = openpyxl.Workbook()
    ws3 = wb3.active
    assert ws3 is not None
    ws3.title = "Branches"
    ws3.append(["From", "Length"])
    wb3.create_sheet("Nodes").append(["Node", "Load (MW)", "Customers"])
    path3 = tmp_path / "nocol.xlsx"
    wb3.save(path3)
    with pytest.raises(WorkbookError, match="no column"):
        read_workbook(path3)
    wb4 = openpyxl.Workbook()
    ws4 = wb4.active
    assert ws4 is not None
    ws4.title = "Branches"
    ws4.append(["x"])
    wb4.create_sheet("Nodes").append(["y"])
    path4 = tmp_path / "nohead.xlsx"
    wb4.save(path4)
    with pytest.raises(WorkbookError, match="no header"):
        read_workbook(path4)


def test_main_planning(
    tj2p_xlsx: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    out = tmp_path / "case.json"
    assert (
        main(
            [
                str(tj2p_xlsx),
                "-o",
                str(out),
                "--open-branches",
                "l5",
                "--ohm-per-km",
                "0.2,0.3",
            ]
        )
        == 0
    )
    plan = json.loads(out.read_text(encoding="utf-8"))
    assert len(plan["system"]["line_array"]) == 4
    assert plan["system"]["line_array"][0]["resistance"] == pytest.approx(0.2)
    assert main([str(tj2p_xlsx), "--switchable", "none", "--open-branches", "l5"]) == 0
    printed = json.loads(capsys.readouterr().out)
    assert printed["system"]["name"] == "5_node"
    assert main([str(tj2p_xlsx), "--name", "feeder"]) == 0
    assert json.loads(capsys.readouterr().out)["system"]["name"] == "feeder"


def test_main_fmea(bphe_xlsx: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert main([str(bphe_xlsx), "--fmea"]) == 0
    idx = json.loads(capsys.readouterr().out)
    assert idx["eens_mwh_per_yr"] == pytest.approx(EENS)
    assert idx["saidi_h_per_cust_yr"] == pytest.approx(SAIDI)
    assert idx["saifi_int_per_cust_yr"] == pytest.approx(SAIFI)
    assert (
        main(
            [
                str(bphe_xlsx),
                "--fmea",
                "--substations",
                "Substation",
                "--repair-time-per-km",
                "4",
            ]
        )
        == 0
    )


def test_main_errors(tj2p_xlsx: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert main([str(tj2p_xlsx), "--open-branches", "l42"]) == 2
    assert "unknown section" in capsys.readouterr().err
    with pytest.raises(SystemExit):
        main([str(tj2p_xlsx), "--ohm-per-km", "1"])
    with pytest.raises(SystemExit):
        main([str(tj2p_xlsx), "--ohm-per-km", "a,b"])


def test_read_79a7_230_node_variant(x79a7_xlsx: Path, tmp_path: Path) -> None:
    """230-node workbook: "Load Nodes" sheet, unnamed branches and a
    "Tie Line" name column."""
    wb = openpyxl.load_workbook(x79a7_xlsx)
    wb["Nodes"].title = "Load Nodes"
    br = wb["Branches"]
    for row in br.iter_rows(min_row=3):
        row[0].value = None
    wb["Candidate Tie Lines"]["A1"].value = "Tie Line"
    path = tmp_path / "230 Node Network.xlsx"
    wb.save(path)
    net = read_workbook(path)
    assert net.layout == "79a7"
    sections = [b.name for b in net.branches if not b.tie]
    assert sections == [f"l{k}" for k in range(1, len(sections) + 1)]
    assert [b.name for b in net.branches if b.tie] == ["r1"]
    assert len(net.nodes) == len(read_workbook(x79a7_xlsx).nodes)


def test_no_switches(x79a7_xlsx: Path, capsys: pytest.CaptureFixture[str]) -> None:
    """Without switches every fault interrupts its whole feeder until
    the repair: CID = sum(lambda_l * r_l) x feeder customers."""
    net = read_workbook(x79a7_xlsx)
    remove_switches(net)
    assert all(b.switching_h == b.repair_h for b in net.branches if not b.tie)
    assert next(b for b in net.branches if b.tie).switching_h is None
    idx = fmea(net, set())
    assert idx.saidi == pytest.approx(idx.saifi * 4.0)  # one repair time, 4 h
    remove_switches(net, repair_time_per_km=2.0)
    first = net.branches[0]
    assert first.switching_h == pytest.approx(2.0 * (first.length_km or 1.0))
    assert main([str(x79a7_xlsx), "--fmea", "--no-switches"]) == 0
    out = json.loads(capsys.readouterr().out)
    assert out["saidi_h_per_cust_yr"] == pytest.approx(idx.saifi * 4.0)
    assert main([str(x79a7_xlsx), "--no-switches", "--switchable", "none"]) == 0
    case = json.loads(capsys.readouterr().out)
    sec = case["system"]["line_array"][0]
    assert sec["switching_time"] == pytest.approx(sec["repair_time"])


def test_main_check_options(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    """--check-options prints the effective options and reads nothing."""
    with pytest.raises(SystemExit) as exc:
        main([str(tmp_path / "missing.xlsx"), "--layout", "bphe", "--check-options"])
    assert exc.value.code == 0
    doc = json.loads(capsys.readouterr().out)
    assert doc["options"]["layout"] == "bphe"
    assert doc["options"]["upstream_form"] == "feeder_label"
