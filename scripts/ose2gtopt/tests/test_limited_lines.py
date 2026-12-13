# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--keep-limited-lines`` and ``ose2gtopt binding-lines``."""

from __future__ import annotations

import csv
import json
from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from ose2gtopt.binding import binding_lines, find_planning, write_binding_lines
from ose2gtopt.main import main
from ose2gtopt.reduce_ose import reduce_like_ose
from ose2gtopt.reduce_plp import reduce_to_plp
from ose2gtopt.reduction import (
    EquivalentOptions,
    limited_line_buses,
    proxy_flows,
    read_line_list,
)
from ose2gtopt.tests.test_reduce_ose import _bar
from ose2gtopt.tests.test_reduce_plp import _build, _bus, _line, _plp


def _chain(tmax: float = 30.0, **extra: Any) -> Any:
    """K - m - n - B: 50 MW from K's generator to n's load, m-n limited."""
    buses = [_bus(1, "K 220"), _bus(2, "m 220"), _bus(3, "n 220"), _bus(4, "B 220")]
    lines = [
        _line(1, "K 220", "m 220", 1.0),
        _line(2, "m 220", "n 220", 1.0, tmax_ab=tmax, tmax_ba=tmax, **extra),
        _line(3, "n 220", "B 220", 50.0),
    ]
    elements = {
        "demand_array": [{"uid": 1, "name": "d", "bus": "n 220", "lmax": 50.0}],
        "generator_array": [{"uid": 1, "name": "g", "bus": "K 220", "pmax": 100.0}],
    }
    return _build(buses, lines, elements=elements)


GROUP = {"K 220": "K 220", "m 220": "K 220", "n 220": "K 220", "B 220": "B 220"}


def test_proxy_flows() -> None:
    pairs, flows = proxy_flows(_chain())
    assert len(pairs) == 4 and set(flows) == {1, 2, 3}
    assert flows[2][0] == pytest.approx(50.0, rel=1e-6)
    _pairs, only = proxy_flows(_chain(), [2])
    assert set(only) == {2}


def test_auto_flags_loaded_lines() -> None:
    added, rep = limited_line_buses(_chain(), GROUP, "auto")
    assert added == ["m 220", "n 220"]
    assert rep.flagged == ["m 220->n 220 2"] and rep.candidates == 1
    # 50 MW on a 100 MW line: 0.5 < 0.8, unless the margin lifts it
    assert not limited_line_buses(_chain(100.0), GROUP, "auto")[0]
    added, _rep = limited_line_buses(_chain(100.0), GROUP, "auto", margin=2.0)
    assert added == ["m 220", "n 220"]
    # an out-of-service line never binds
    build = _chain(active="active")
    for stage in (1, 2):
        build.schedules.add("Line", "active", 2, 0.0, stage=stage)
    assert not limited_line_buses(build, GROUP, "auto")[0]
    # nothing inside a group
    alone = {b: b for b in GROUP}
    assert limited_line_buses(_chain(), alone, "auto")[1].candidates == 0


def test_file_source(tmp_path: Path) -> None:
    path = tmp_path / "lines.csv"
    with path.open("w", newline="", encoding="utf-8") as fh:
        csv.writer(fh).writerows(
            [["line", "uid"], ["m 220->n 220 2", "2"], ["ghost", "9"], ["", ""]]
        )
    added, rep = limited_line_buses(_chain(), GROUP, str(path))
    assert added == ["m 220", "n 220"] and rep.unknown == ["ghost"]
    # by uid; a line that is already a corridor (3) is not a candidate
    uids = tmp_path / "uids.csv"
    uids.write_text("uid\n2\n3\n", encoding="utf-8")
    assert limited_line_buses(_chain(), GROUP, str(uids))[0] == ["m 220", "n 220"]
    plain = tmp_path / "plain.csv"
    plain.write_text("m 220->n 220 2\n", encoding="utf-8")
    assert read_line_list(plain) == ["m 220->n 220 2"]
    empty = tmp_path / "empty.csv"
    empty.write_text("", encoding="utf-8")
    assert not read_line_list(empty)


def test_options_validation() -> None:
    with pytest.raises(ValueError, match="> 0"):
        EquivalentOptions(limited_threshold=0.0)
    with pytest.raises(ValueError, match="> 0"):
        EquivalentOptions(limited_margin=-1.0)


def test_modes_keep_the_ends() -> None:
    plp = _plp(["K220", "B220"], [("K220", "B220", 300.0, 300.0)])
    opts = EquivalentOptions(keep_limited="auto")
    build = _chain()
    report = reduce_to_plp(build, plp, options=opts)
    names = {b["name"] for b in build.planning["system"]["bus_array"]}
    assert {"m 220", "n 220"} <= names
    assert report.equivalents["limited_lines"]["kept_added"] == ["m 220", "n 220"]
    lines = build.planning["system"]["line_array"]
    assert any({ln["bus_a"], ln["bus_b"]} == {"m 220", "n 220"} for ln in lines)
    # nothing to add: the report still says so
    build = _chain(100.0)
    report = reduce_to_plp(build, plp, options=opts)
    assert report.equivalents["limited_lines"]["kept_added"] == []

    bars = [_bar("K 220", "x", tip="TxT"), _bar("B 220", "x", tip="TxT")]
    bars += [_bar(n, "x", aso="K 220") for n in ("m 220", "n 220")]
    build = _chain()
    ose = reduce_like_ose(build, bars, [], options=opts)
    assert ose.kept_by["limited_line"] == 2 and ose.buses == 4
    assert ose.equivalents["limited_lines"]["flagged"] == ["m 220->n 220 2"]
    build = _chain(100.0)
    ose = reduce_like_ose(build, bars, [], options=opts)
    assert "limited_line" not in ose.kept_by


def _solved_case(root: Path) -> Path:
    case = root / "case"
    (case / "Line").mkdir(parents=True)
    (case / "results" / "Line").mkdir(parents=True)
    planning = {
        "simulation": {
            "block_array": [{"uid": 1, "duration": 2.0}, {"uid": 2, "duration": 3.0}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
        },
        "system": {
            "line_array": [
                {"uid": 1, "name": "a", "tmax_ab": 100.0, "tmax_ba": 50.0},
                {"uid": 2, "name": "b", "tmax_ab": "tmax_ab", "tmax_ba": "tmax_ba"},
                {"uid": 3, "name": "c"},
            ]
        },
    }
    (case / "case.json").write_text(json.dumps(planning), encoding="utf-8")
    (case / "other.json").write_text("[]", encoding="utf-8")
    for fld, val in (("tmax_ab", 10.0), ("tmax_ba", 0.0)):
        pq.write_table(
            pa.table(
                {"stage": [1, 1], "block": [1, 2], "uid": [2, 2], "value": [val] * 2}
            ),
            case / "Line" / f"{fld}.parquet",
        )
    pq.write_table(
        pa.table(
            {
                "stage": [1, 1, 1, 1, 1, 1, 1],
                "block": [1, 2, 1, 2, 1, 2, 1],
                "uid": [1, 1, 2, 2, 3, 3, 9],
                "value": [100.0, -50.0, 10.0, -5.0, 1e6, 1e6, 1.0],
            }
        ),
        case / "results" / "Line" / "flow_sol.parquet",
    )
    return case


def test_binding_lines_and_cli(tmp_path: Path) -> None:
    case = _solved_case(tmp_path)
    rows = binding_lines(case)
    assert rows == [
        {"line": "a", "uid": 1, "binding_hours": 5.0},
        {"line": "b", "uid": 2, "binding_hours": 2.0},
    ]
    assert binding_lines(case, threshold=1.5) == []
    out = tmp_path / "x" / "bind.csv"
    write_binding_lines(rows, out)
    assert read_line_list(out) == ["a", "b"]
    assert main(["binding-lines", str(case), "-o", str(out)]) == 0
    with pytest.raises(ValueError, match="no gtopt planning"):
        find_planning(tmp_path)
    assert main(["binding-lines", str(tmp_path), "-o", str(out)]) == 2
    named = tmp_path / "named"
    named.mkdir()
    (named / "named.json").write_text(
        json.dumps({"system": {}, "simulation": {}}), encoding="utf-8"
    )
    assert find_planning(named) == {"system": {}, "simulation": {}}


def test_convert_keep_limited(tmp_path: Path, flat_dir: Path) -> None:
    keep = tmp_path / "keep.csv"
    keep.write_text("bar\nNorte 220\n", encoding="utf-8")
    out = tmp_path / "red"
    argv = [
        "convert", str(flat_dir), "-o", str(out), "--last-stage", "2007-02",
        "--simulations", "1", "--method", "monolithic",
        "--reduce-network", "ose", "--keep-bars", str(keep),
        "--keep-limited-lines", "auto", "--limited-lines-threshold", "0.5",
        "--limited-lines-margin", "3",
    ]  # fmt: skip
    assert main(argv) == 0
    rep: dict[str, Any] = json.loads((out / "reduce_ose_report.json").read_text())
    lim = rep["equivalents"]["limited_lines"]
    assert lim["source"] == "auto" and lim["margin"] == 3.0


def test_station_couplers_are_never_candidates() -> None:
    build = _chain()
    build.planning["system"]["line_array"][1]["reactance"] = 1e-4  # a coupler
    added, rep = limited_line_buses(build, GROUP, "auto")
    assert not added and rep.candidates == 0
