"""gtopt2pp: network rows of the source case vs rows of the pandapower net.

``write_network_rows_of`` writes the rows of the SOURCE gtopt case; the
rows of the net gtopt2pp builds (pandapower's MATPOWER model of it, in
gtopt uids) must be the same for a physical-unit case.
"""

import json
from pathlib import Path

import pandapower as pp
import pytest

from gtopt_check_fingerprint._network import diff_network_rows, load_network_rows
from gtopt2pp.convert import convert
from gtopt2pp.main import main, write_network_rows_of

_FIXTURES = Path(__file__).parents[2] / "pp2gtopt" / "tests" / "fixtures"


def _net_rows(case: dict, net: pp.pandapowerNet) -> list:
    """Rows of *net* with the case's bus / line uids and orientation."""
    # pylint: disable=import-outside-toplevel
    from pp2gtopt.network_rows import source_network_rows

    system = case["system"]
    keys, uids, orient = [], [], {}
    by_name = {}
    for table in ("line", "trafo"):
        for idx, name in getattr(net, table)["name"].items():
            by_name[str(name)] = (table, int(idx))
    bus_uid = {b["name"]: int(b["uid"]) for b in system["bus_array"]}
    for line in system["line_array"]:
        key = by_name.get(line["name"])
        if key is None:
            continue
        keys.append(key)
        uids.append(int(line["uid"]))
        ends = [bus_uid.get(e, e) for e in (line["bus_a"], line["bus_b"])]
        orient[int(line["uid"])] = (int(ends[0]), int(ends[1]))
    bus_uids = [int(b["uid"]) for b in system["bus_array"]]
    return source_network_rows(
        net, keys, bus_uids=bus_uids, branch_uids=uids, orient=orient
    )


def test_case30_rows_same(tmp_path: Path) -> None:
    pytest.importorskip("matpowercaseframes")
    # pylint: disable=import-outside-toplevel
    from pp2gtopt.convert import convert as pp2gtopt, load_network

    out = tmp_path / "c30.json"
    pp2gtopt(
        out, net=load_network(_FIXTURES / "pglib_opf_case30_ieee.m"),
        name="c30", solver_type="monolithic", ac=True,
    )  # fmt: skip
    case = json.loads(out.read_text())
    rows_path = write_network_rows_of(case, tmp_path / "c30_pp.json")
    assert rows_path is not None
    src = load_network_rows(rows_path).rows
    net_rows = _net_rows(case, convert(case))
    assert len(src) == len(net_rows)
    assert not diff_network_rows(src, net_rows, rel_tol=1e-8, abs_tol=1e-9)


def test_cli_writes_rows_and_skips_file_schedules(tmp_path: Path) -> None:
    case = {
        "simulation": {"block_array": [{"uid": 1, "duration": 1}]},
        "system": {
            "bus_array": [{"uid": 1, "name": "b1", "reference_theta": 0},
                          {"uid": 2, "name": "b2"}],
            "generator_array": [{"uid": 1, "bus": 1, "pmax": 10, "gcost": 1}],
            "demand_array": [{"uid": 1, "bus": 2, "lmax": 5}],
            "line_array": [{"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2,
                            "reactance": 0.1}],
        },
    }  # fmt: skip
    path = tmp_path / "case.json"
    path.write_text(json.dumps(case))
    assert main([str(path)]) == 0
    assert (tmp_path / "case_pp.network_rows.json").exists()
    case["system"]["bus_array"][1]["shunt_q"] = "file"
    assert write_network_rows_of(case, tmp_path / "x.json") is None
