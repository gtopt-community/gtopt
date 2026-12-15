# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Node-breaker reduction edge cases and ``python -m pf2gtopt``."""

from __future__ import annotations

from pathlib import Path

from gtopt_shared.testing.roundtrip import run_module
from pf2gtopt.dgs_reader import parse_dgs_text
from pf2gtopt.tests.dgs_builder import DgsBuilder
from pf2gtopt.topology import UnionFind, build_topology


def test_union_find() -> None:
    uf = UnionFind()
    for k in "abcd":
        uf.add(k)
    uf.union("d", "c")
    uf.union("c", "b")
    uf.union("b", "d")  # already joined
    assert uf.find("d") == "b"
    assert uf.find("a") == "a"


def test_coupler_edge_cases() -> None:
    b = DgsBuilder()
    b.add(
        "ElmTerm",
        ["ID(a:40)", "loc_name(a:40)", "uknom(r)", "systype(i)"],
        [1, "A", 110, 0],
        [2, "B", 110, 0],
        [3, "DC", 0, 1],
        [4, "C", 110, 0],
    )
    b.add(
        "ElmCoup",
        ["ID(a:40)", "loc_name(a:40)", "on_off(i)"],
        [10, "one-sided", 1],
        [11, "open cubicle", 1],
        [12, "to DC", 1],
        [13, "ok", 1],
    )
    b.connect(10, 0, 1)
    b.connect(11, 0, 1).connect(11, 1, 2, closed=False)
    b.connect(12, 0, 1).connect(12, 1, 3)
    b.connect(13, 0, 4).connect(13, 1, 2)
    b.add(
        "StaCubic",
        ["ID(a:40)", "loc_name(a:40)", "fold_id(p)", "obj_id(p)", "obj_bus(i)"],
        [20, "dangling", 99, 10, 0],
        [21, "no element", 1, None, 0],
    )
    topo = build_topology(parse_dgs_text(b.render()))
    assert topo.couplers_total == 4 and topo.couplers_closed == 1
    assert topo.dangling_cubicles == 2
    assert topo.group_of["2"] == topo.group_of["4"] != topo.group_of["1"]
    assert topo.dropped_terminals == {"3": "DC terminal"}


def test_python_m(synthetic_path: Path, tmp_path: Path) -> None:
    proc = run_module("pf2gtopt", "--info", synthetic_path, cwd=tmp_path)
    assert proc.returncode == 0, proc.stderr
    assert "PowerFactory DGS case" in proc.stdout
