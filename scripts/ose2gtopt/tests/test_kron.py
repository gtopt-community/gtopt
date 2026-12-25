# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--reduce-equivalent kron``: Kron (Ward) equivalents."""

from __future__ import annotations

import json
from collections.abc import Mapping, Sequence
from pathlib import Path
from typing import Any

import numpy as np
import pytest

from ose2gtopt.builder import CaseBuild
from ose2gtopt.kron import (
    _ac_lines,
    kron_matrices,
    promote_islands,
    reduce_with_kron,
)
from ose2gtopt.main import main
from ose2gtopt.reduce_ose import reduce_like_ose
from ose2gtopt.equivalents import _x_pu, nearest_groups, network_edges
from ose2gtopt.reduce_plp import reduce_to_plp
from ose2gtopt.reduction import EquivalentOptions
from ose2gtopt.tests.test_reduce_ose import _bar
from ose2gtopt.tests.test_reduce_plp import (
    _build,
    _bus,
    _line,
    _plp,
    _table,
    _write_plp,
)

KEPT = ["A 220", "C 220", "E 220"]


def _mesh(**line_extra: Any) -> CaseBuild:
    """Six buses, a ring plus two chords; A, C, E are kept."""
    names = ["A 220", "b 220", "C 220", "d 220", "E 220", "f 220"]
    spec = [
        ("A 220", "b 220", 10.0),
        ("b 220", "C 220", 20.0),
        ("C 220", "d 220", 30.0),
        ("d 220", "E 220", 15.0),
        ("E 220", "f 220", 25.0),
        ("f 220", "A 220", 10.0),
        ("b 220", "d 220", 40.0),
        ("A 220", "C 220", 50.0),
    ]
    lines = [
        _line(i + 1, a, b, x, tmax_ab=100.0, tmax_ba=100.0, **line_extra)
        for i, (a, b, x) in enumerate(spec)
    ]
    return _build([_bus(i + 1, n) for i, n in enumerate(names)], lines)


def _angles(
    buses: Sequence[str], lines: Sequence[Mapping[str, Any]], a: str, b: str
) -> dict[str, float]:
    """DC angles of a 1 p.u. transfer a -> b (pseudo-inverse of B)."""
    index = {n: i for i, n in enumerate(buses)}
    bmat = np.zeros((len(buses), len(buses)))
    for ln in lines:
        x = _x_pu(ln)
        if x is None:
            continue
        i, j = index[ln["bus_a"]], index[ln["bus_b"]]
        bmat[i, i] += 1 / x
        bmat[j, j] += 1 / x
        bmat[i, j] -= 1 / x
        bmat[j, i] -= 1 / x
    inj = np.zeros(len(buses))
    inj[index[a]], inj[index[b]] = 1.0, -1.0
    theta = np.linalg.pinv(bmat) @ inj
    return {n: float(theta[i]) for n, i in index.items()}


def _group(build: CaseBuild, kept: Sequence[str]) -> dict[str, str]:
    buses = [b["name"] for b in build.planning["system"]["bus_array"]]
    return nearest_groups(buses, network_edges(build), kept)


def test_ptdf_between_kept_buses_is_exact() -> None:
    build = _mesh()
    full = [dict(ln) for ln in build.planning["system"]["line_array"]]
    full_buses = [b["name"] for b in build.planning["system"]["bus_array"]]
    _net, report = reduce_with_kron(build, _group(build, KEPT), threshold=0.0)
    red = build.planning["system"]["line_array"]
    assert {b["name"] for b in build.planning["system"]["bus_array"]} == set(KEPT)
    assert report.dropped_branches == 0 and report.dropped_susceptance_share == 0
    # three kept buses, fully meshed: two corridors + no fill-in needed
    assert report.branches == 3
    for a, b in (("A 220", "C 220"), ("A 220", "E 220"), ("C 220", "E 220")):
        th_full = _angles(full_buses, full, a, b)
        th_red = _angles(KEPT, red, a, b)
        for x in KEPT:
            for y in KEPT:
                assert th_red[x] - th_red[y] == pytest.approx(
                    th_full[x] - th_full[y], abs=1e-9
                )


def test_kron_matrices_participation() -> None:
    build = _mesh()
    buses = [b["name"] for b in build.planning["system"]["bus_array"]]
    edges = _ac_lines(build.planning["system"]["line_array"])
    km = kron_matrices(buses, edges, KEPT)
    assert km.kept == KEPT and km.merged == ["b 220", "d 220", "f 220"]
    np.testing.assert_allclose(km.participation.sum(axis=0), 1.0, atol=1e-12)
    np.testing.assert_allclose(km.b_red.sum(axis=1), 0.0, atol=1e-9)
    assert (km.participation >= -1e-12).all()
    # nothing merged
    only = kron_matrices(KEPT, [("A 220", "C 220", 1.0)], KEPT)
    assert only.participation.shape == (3, 0)
    assert only.b_red[0, 1] == pytest.approx(-1.0)


def test_threshold_and_forced_pairs() -> None:
    build = _mesh()
    group = _group(build, KEPT)
    # the threshold is for fill-ins: every pair here is a corridor
    _net, report = reduce_with_kron(build, group, threshold=10.0, forced=[KEPT[:2]])
    lines = build.planning["system"]["line_array"]
    assert len(lines) == 3
    assert report.forced_branches == 1 and report.weak_corridors == 2
    assert report.dropped_branches == report.dropped_corridors == 0
    assert report.dropped_susceptance_share == 0.0
    with pytest.raises(ValueError, match="sum|ptdf"):
        reduce_with_kron(_mesh(), group, limits="max")
    with pytest.raises(ValueError, match=">= 0"):
        reduce_with_kron(_mesh(), group, threshold=-1.0)


def test_fill_in_branch_between_kept_buses() -> None:
    # A - m - B: no line between A and B, but m sits between them
    build = _build(
        [_bus(1, "A 220"), _bus(2, "m 220"), _bus(3, "B 220")],
        [
            _line(1, "A 220", "m 220", 10.0, tmax_ab=100.0, tmax_ba=100.0),
            _line(2, "m 220", "B 220", 10.0, tmax_ab=100.0, tmax_ba=100.0),
        ],
    )
    group = {"A 220": "A 220", "m 220": "A 220", "B 220": "B 220"}
    _net, report = reduce_with_kron(build, group, threshold=0.0)
    (line,) = build.planning["system"]["line_array"]
    assert line["reactance"] == pytest.approx(_x_pu(_line(0, "a", "b", 20.0)) or 0)
    assert report.corridor_branches == 1 and report.fill_in_branches == 0

    # star: kept A, B, C around a merged hub: A-B, A-C, B-C are fill-ins
    star = _build(
        [_bus(1, "A 220"), _bus(2, "B 220"), _bus(3, "C 220"), _bus(4, "h 220")],
        [
            _line(i + 1, n, "h 220", 10.0)
            for i, n in enumerate(["A 220", "B 220", "C 220"])
        ],
    )
    group = {"A 220": "A 220", "B 220": "B 220", "C 220": "C 220", "h 220": "A 220"}
    _net, report = reduce_with_kron(star, group, threshold=0.0)
    names = sorted(ln["name"] for ln in star.planning["system"]["line_array"])
    assert report.fill_in_branches == 1 and names[-1].endswith("kron")
    fill = [ln for ln in star.planning["system"]["line_array"] if "kron" in ln["name"]]
    assert "tmax_ab" not in fill[0] and "use_line_losses" not in fill[0]


def test_injections_move_by_participation_and_demands_split() -> None:
    build = _mesh()
    sys_ = build.planning["system"]
    sys_["demand_array"] = [
        {"uid": 1, "name": "load", "bus": "d 220", "lmax": "lmax", "lmin": 2.0},
        {"uid": 2, "name": "held", "bus": "b 220", "lmax": 10.0},
        {"uid": 3, "name": "kept", "bus": "A 220", "lmax": 1.0},
    ]
    sys_["generator_array"] = [{"uid": 1, "name": "g", "bus": "f 220"}]
    # an element that points at demand 2: it must not be split
    sys_["reserve_array"] = [{"uid": 1, "name": "r", "demand": "held"}]
    for stage in (1, 2):
        build.schedules.add("Demand", "lmax", 1, 30.0, stage=stage, block=stage)
    _net, report = reduce_with_kron(build, _group(build, KEPT), threshold=0.0)
    demands = {d["name"]: d for d in sys_["demand_array"]}
    parts = [d for n, d in demands.items() if n.startswith("load")]
    assert len(parts) > 1 and report.split_demands == 1
    assert report.split_demand_parts == len(parts)
    assert sum(d["lmin"] for d in parts) == pytest.approx(2.0)
    assert {d["bus"] for d in parts} <= set(KEPT)
    rows = _table(build, "Demand", "lmax")
    for stage in (1, 2):
        assert sum(v for s, _b, _u, v in rows if s == stage) == pytest.approx(30.0)
    assert demands["held"]["bus"] in KEPT and demands["held"]["lmax"] == 10.0
    assert demands["kept"]["bus"] == "A 220"
    assert sys_["generator_array"][0]["bus"] in KEPT
    assert report.moved_elements == {"demand": 2, "generator": 1}
    assert 0 < report.mean_dominant_share["demand"] < 1
    assert set(report.moved_off_nearest) <= {"demand", "generator"}

    # no splitting: every element goes to its dominant bus
    build = _mesh()
    build.planning["system"]["demand_array"] = [
        {"uid": 1, "name": "load", "bus": "d 220", "lmax": 5.0}
    ]
    _net, report = reduce_with_kron(
        build, _group(build, KEPT), threshold=0.0, split_demands=False
    )
    assert len(build.planning["system"]["demand_array"]) == 1
    assert report.split_demands == 0


def test_ptdf_limits() -> None:
    # two parallel A-B lines of reactance 1 and 2: shares 2/3 and 1/3
    def two(**extra: Any) -> CaseBuild:
        return _build(
            [_bus(1, "A 220"), _bus(2, "B 220"), _bus(3, "m 220")],
            [
                _line(1, "A 220", "B 220", 1.0, **extra),
                _line(2, "m 220", "B 220", 2.0, **extra),
                _line(3, "A 220", "m 220", 1e-6, tmax_ab=1e4, tmax_ba=1e4),
            ],
        )

    group = {"A 220": "A 220", "m 220": "A 220", "B 220": "B 220"}
    build = two(tmax_ab=100.0, tmax_ba=60.0)
    reduce_with_kron(build, dict(group), threshold=0.0, limits="ptdf")
    (line,) = build.planning["system"]["line_array"]
    assert line["tmax_ab"] == pytest.approx(150.0, rel=1e-4)
    assert line["tmax_ba"] == pytest.approx(90.0, rel=1e-4)
    # limits "sum" = the corridor rule: the susceptance share (default)
    # agrees with the PTDF on pure parallels; the old member sum on request
    build = two(tmax_ab=100.0, tmax_ba=60.0)
    reduce_with_kron(build, dict(group), threshold=0.0, limits="sum")
    (line,) = build.planning["system"]["line_array"]
    assert line["tmax_ab"] == pytest.approx(150.0, rel=1e-4)
    build = two(tmax_ab=100.0, tmax_ba=60.0)
    reduce_with_kron(build, dict(group), threshold=0.0, limits="sum", capacity="sum")
    (line,) = build.planning["system"]["line_array"]
    assert line["tmax_ab"] == pytest.approx(200.0)

    # scheduled limits: line 1 is out in stage 2 (B stays the full topology)
    build = two(tmax_ab="tmax_ab", tmax_ba="tmax_ba", active="active")
    sch = build.schedules
    for stage in (1, 2):
        sch.add("Line", "active", 1, 1.0 if stage == 1 else 0.0, stage=stage)
        sch.add("Line", "active", 2, 1.0, stage=stage)
        for block in (1, 2) if stage == 1 else (3, 4):
            for uid in (1, 2):
                sch.add("Line", "tmax_ab", uid, 100.0, stage=stage, block=block)
                sch.add("Line", "tmax_ba", uid, 100.0, stage=stage, block=block)
    reduce_with_kron(build, dict(group), threshold=0.0, limits="ptdf")
    rows = {(s, b): v for s, b, _u, v in _table(build, "Line", "tmax_ab")}
    assert rows[(1, 1)] == pytest.approx(150.0, rel=1e-4)
    assert rows[(2, 3)] == pytest.approx(300.0, rel=1e-4)


def test_islands_are_promoted() -> None:
    # A - m is AC; m - B is DC; B - n is AC: B's island has no kept bus
    build = _build(
        [_bus(1, "A 220"), _bus(2, "m 220"), _bus(3, "B 220"), _bus(4, "n 220")],
        [
            _line(1, "A 220", "m 220", 10.0),
            _line(2, "m 220", "B 220", 0.0, type="dc"),
            _line(3, "B 220", "n 220", 10.0),
        ],
    )
    buses = ["A 220", "m 220", "B 220", "n 220"]
    edges = _ac_lines(build.planning["system"]["line_array"])
    assert promote_islands(buses, edges, ["A 220"]) == ["B 220"]
    group = dict.fromkeys(buses, "A 220")
    _net, report = reduce_with_kron(build, group, threshold=0.0)
    assert report.promoted_buses == ["B 220"]
    assert group["n 220"] == "B 220"
    names = {b["name"] for b in build.planning["system"]["bus_array"]}
    assert names == {"A 220", "B 220"}
    assert any(ln.get("type") == "dc" for ln in build.planning["system"]["line_array"])


def test_dropped_corridor_drops_its_schedules() -> None:
    # m hangs off A but is grouped with B: the A-m corridor couples nothing
    build = _build(
        [_bus(1, "A 220"), _bus(2, "m 220"), _bus(3, "B 220"), _bus(4, "n 220")],
        [
            _line(1, "A 220", "m 220", 10.0, active="active"),
            _line(2, "B 220", "n 220", 10.0, active="active"),
        ],
    )
    for stage in (1, 2):
        for uid in (1, 2):
            build.schedules.add(
                "Line", "active", uid, 1.0 if stage == 1 else 0.0, stage=stage
            )
    group = {"A 220": "A 220", "m 220": "B 220", "B 220": "B 220", "n 220": "B 220"}
    net, report = reduce_with_kron(build, group)
    assert report.dropped_corridors == 1 and report.branches == 0
    assert not build.schedules.cols[("Line", "active")]["uid"]
    assert any(r.rule == "kron-dropped" for r in net.linemap)


def test_weak_fill_in_is_dropped() -> None:
    # A strong ring A-B-C; m joins A and C weakly but is grouped with B, so
    # A-C has no line of its own: a weak fill-in with another path.
    build = _build(
        [_bus(1, "A 220"), _bus(2, "B 220"), _bus(3, "C 220"), _bus(4, "m 220")],
        [
            _line(1, "A 220", "B 220", 1.0),
            _line(2, "B 220", "C 220", 1.0),
            _line(3, "A 220", "m 220", 500.0),
            _line(4, "m 220", "C 220", 500.0),
        ],
    )
    group = {"A 220": "A 220", "B 220": "B 220", "C 220": "C 220", "m 220": "B 220"}
    _net, report = reduce_with_kron(build, group)
    assert report.dropped_branches == 1 and report.weak_bridges == 0
    assert 0 < report.dropped_susceptance_share < 0.01
    assert report.branches == 2 and _islands(build) == 1


def _islands(build: CaseBuild) -> int:
    root = {b["name"]: b["name"] for b in build.planning["system"]["bus_array"]}

    def find(a: str) -> str:
        while root[a] != a:
            a = root[a]
        return a

    for ln in build.planning["system"]["line_array"]:
        root[find(ln["bus_a"])] = find(ln["bus_b"])
    return len({find(b) for b in root})


def test_threshold_keeps_the_lines_of_a_station_with_a_coupler() -> None:
    # Two stations, each a bar and an auxiliary bar joined by a stiff coupler:
    # the tie lines are weak next to the couplers, yet they are the network.
    names = ["P 220", "P aux 220", "Q 220", "Q aux 220"]
    build = _build(
        [_bus(i + 1, n) for i, n in enumerate(names)],
        [
            _line(1, "P 220", "P aux 220", 0.01),
            _line(2, "Q 220", "Q aux 220", 0.01),
            _line(3, "P 220", "Q 220", 20.0, tmax_ab=400.0, tmax_ba=400.0),
            _line(4, "P aux 220", "Q aux 220", 20.0, tmax_ab=290.0, tmax_ba=290.0),
        ],
    )
    net, report = reduce_with_kron(build, {n: n for n in names})
    assert report.threshold == 0.01 and report.weak_corridors == 2
    assert report.dropped_corridors == report.dropped_branches == 0
    assert _islands(build) == 1 and len(net.lines) == 4
    left = [ln.get("tmax_ab") for ln in build.planning["system"]["line_array"]]
    assert left.count(400.0) == left.count(290.0) == 1


def test_weak_fill_in_stays_when_it_is_the_only_path() -> None:
    # m hangs between A and C but is grouped with D, a stub of A: no line
    # joins the groups of A and C, only the fill-in through m.
    names = ["A 220", "m 220", "C 220", "D 220"]
    build = _build(
        [_bus(i + 1, n) for i, n in enumerate(names)],
        [
            _line(1, "A 220", "m 220", 10.0),
            _line(2, "m 220", "C 220", 10.0),
            _line(3, "A 220", "D 220", 10.0),
        ],
    )
    group = {"A 220": "A 220", "m 220": "D 220", "C 220": "C 220", "D 220": "D 220"}
    _net, report = reduce_with_kron(build, group, threshold=10.0)
    assert report.weak_bridges == 1 and _islands(build) == 1


def test_plp_and_ose_modes_use_kron(tmp_path: Path, flat_dir: Path) -> None:
    build = _mesh()
    plp = _plp(["A220", "C220", "E220"], [("A220", "C220", 300.0, 300.0)])
    kron = EquivalentOptions(equivalent="kron", kron_threshold=10.0)
    report = reduce_to_plp(build, plp, options=kron)
    assert report.equivalents["kron"]["forced_branches"] == 1
    assert report.plp_line_status == {"represented": 1}
    with pytest.raises(ValueError, match="corridor|kron"):
        EquivalentOptions(equivalent="ward")

    build = _mesh()
    bars = [
        _bar(n, "x", tip="TxT" if n in KEPT else "STx")
        for n in [b["name"] for b in build.planning["system"]["bus_array"]]
    ]
    exact = EquivalentOptions(equivalent="kron", kron_threshold=0.0)
    ose = reduce_like_ose(build, bars, [], options=exact)
    assert ose.equivalents["kron"]["threshold"] == 0.0 and ose.buses == 3

    out = tmp_path / "red"
    plp_dir = _write_plp(
        tmp_path / "plp",
        ["Norte220", "Sur154"],
        ["'Norte220->Sur154'  150.0  140.0  1  2  220.0  1.0  10.0  T  3  T"],
    )
    argv = [
        "convert", str(flat_dir), "-o", str(out), "--last-stage", "2007-02",
        "--simulations", "1", "--method", "monolithic",
        "--reduce-network", "plp", "--plp", str(plp_dir),
        "--reduce-equivalent", "kron", "--kron-threshold", "0",
        "--equivalent-limits", "ptdf",
    ]  # fmt: skip
    assert main(argv) == 0
    rep: dict[str, Any] = json.loads((out / "reduce_plp_report.json").read_text())
    kron_rep = rep["equivalents"]["kron"]
    assert kron_rep["limits"] == "ptdf" and kron_rep["threshold"] == 0.0
    assert rep["equivalents"]["corridor_capacity"] == "share"
    # --corridor-capacity sum: the old member-sum rule stays reachable
    assert main([*argv[:-2], "--corridor-capacity", "sum"]) == 0
    rep = json.loads((out / "reduce_plp_report.json").read_text())
    assert rep["equivalents"]["corridor_capacity"] == "sum"


def test_corridor_without_kron_coupling_is_dropped() -> None:
    # m hangs off A but is grouped with B: the A-m corridor couples nothing
    build = _build(
        [_bus(1, "A 220"), _bus(2, "m 220"), _bus(3, "B 220"), _bus(4, "n 220")],
        [_line(1, "A 220", "m 220", 10.0), _line(2, "B 220", "n 220", 10.0)],
    )
    group = {"A 220": "A 220", "m 220": "B 220", "B 220": "B 220", "n 220": "B 220"}
    net, report = reduce_with_kron(build, group, threshold=0.0)
    assert not build.planning["system"]["line_array"]
    assert report.dropped_corridors == 1 and report.branches == 0
    assert {r.rule for r in net.linemap} == {"kron-dropped", "intra-cluster"}


def _chain(**extra: Any) -> CaseBuild:
    """A - m - B, R/X 0.1 and 0.3: m merges into A."""
    return _build(
        [_bus(1, "A 220"), _bus(2, "m 220"), _bus(3, "B 220")],
        [
            _line(1, "A 220", "m 220", 10.0, resistance=1.0, **extra),
            _line(2, "m 220", "B 220", 10.0, resistance=3.0, **extra),
        ],
    )


CHAIN_GROUP = {"A 220": "A 220", "m 220": "A 220", "B 220": "B 220"}


@pytest.mark.parametrize(
    ("mode", "ohm"), [("direct", 3.0), ("scaled", 6.0), ("complex", 4.0)]
)
def test_kron_resistance_of_an_eliminated_chain(mode: str, ohm: float) -> None:
    build = _chain(tmax_ab=100.0, tmax_ba=100.0, use_line_losses=True)
    _net, report = reduce_with_kron(
        build, dict(CHAIN_GROUP), threshold=0.0, resistance=mode
    )
    (line,) = build.planning["system"]["line_array"]
    pu = _x_pu(_line(0, "a", "b", 1.0)) or 0.0
    # complex: the series resistance R1 + R2 of the chain is preserved
    assert _x_pu(line, "resistance") == pytest.approx(ohm * pu)
    assert _x_pu(line) == pytest.approx(20.0 * pu)
    assert report.resistance == mode and report.negative_resistance == 0


def test_complex_resistance_gives_fill_ins_losses() -> None:
    names = ["A 220", "B 220", "C 220"]
    star = _build(
        [_bus(i + 1, n) for i, n in enumerate([*names, "h 220"])],
        [
            _line(
                i + 1,
                n,
                "h 220",
                10.0,
                resistance=1.0,
                use_line_losses=True,
                loss_segments=3,
                tmax_ab=100.0 * (i + 1),
                tmax_ba=100.0 * (i + 1),
            )
            for i, n in enumerate(names)
        ],
    )
    group = {n: n for n in names} | {"h 220": "A 220"}
    _net, report = reduce_with_kron(star, group, threshold=0.0, resistance="complex")
    (fill,) = [
        ln for ln in star.planning["system"]["line_array"] if "kron" in ln["name"]
    ]
    pu = _x_pu(_line(0, "a", "b", 1.0)) or 0.0
    # a symmetric star: every Kron branch is 3 Z
    assert fill["resistance"] == pytest.approx(3.0 * pu)
    assert fill["reactance"] == pytest.approx(30.0 * pu)
    assert fill["use_line_losses"] and fill["loss_segments"] == 3
    assert fill["loss_envelope"] == pytest.approx(300.0)
    assert "tmax_ab" not in fill and report.lossy_fill_ins == 1
    # direct and scaled: the fill-in stays lossless
    for mode in ("direct", "scaled"):
        other = _build(
            [_bus(i + 1, n) for i, n in enumerate([*names, "h 220"])],
            [
                _line(i + 1, n, "h 220", 10.0, resistance=1.0)
                for i, n in enumerate(names)
            ],
        )
        reduce_with_kron(other, dict(group), threshold=0.0, resistance=mode)
        (fill,) = [
            ln for ln in other.planning["system"]["line_array"] if "kron" in ln["name"]
        ]
        assert "resistance" not in fill and "use_line_losses" not in fill


def test_complex_resistance_without_lossy_neighbours_or_resistance() -> None:
    # no line has losses: the fill-in gets no resistance
    star = _build(
        [_bus(1, "A 220"), _bus(2, "B 220"), _bus(3, "C 220"), _bus(4, "h 220")],
        [
            _line(i + 1, n, "h 220", 10.0, resistance=1.0)
            for i, n in enumerate(["A 220", "B 220", "C 220"])
        ],
    )
    group = {"A 220": "A 220", "B 220": "B 220", "C 220": "C 220", "h 220": "A 220"}
    _net, report = reduce_with_kron(star, group, threshold=0.0, resistance="complex")
    assert report.lossy_fill_ins == 0
    # no resistance at all: the corridor drops its (absent) resistance
    build = _chain()
    for ln in build.planning["system"]["line_array"]:
        del ln["resistance"]
    reduce_with_kron(build, dict(CHAIN_GROUP), threshold=0.0, resistance="complex")
    (line,) = build.planning["system"]["line_array"]
    assert "resistance" not in line


def test_kron_resistance_validation() -> None:
    with pytest.raises(ValueError, match="direct|complex|scaled"):
        reduce_with_kron(_chain(), dict(CHAIN_GROUP), resistance="real")
    with pytest.raises(ValueError, match="kron_resistance"):
        EquivalentOptions(kron_resistance="real")
    with pytest.raises(ValueError, match="needs --reduce-equivalent kron"):
        EquivalentOptions(equivalent="corridor", kron_resistance="complex")


def test_complex_resistance_negative_re_z_is_zero() -> None:
    """A mesh with mixed R/X: the B-C corridor has Re(Z) < 0 -> R = 0."""
    spec = [
        ("A 220", "m 220", 24.0, 30.0),
        ("m 220", "B 220", 47.0, 0.0),
        ("B 220", "n 220", 41.0, 0.0),
        ("n 220", "C 220", 16.0, 0.0),
        ("C 220", "m 220", 14.0, 0.0),
        ("A 220", "n 220", 21.0, 38.0),
    ]
    build = _build(
        [
            _bus(i + 1, n)
            for i, n in enumerate(["A 220", "B 220", "C 220", "m 220", "n 220"])
        ],
        [
            _line(i + 1, a, b, x, resistance=r, use_line_losses=True)
            for i, (a, b, x, r) in enumerate(spec)
        ],
    )
    group = {"A 220": "A 220", "B 220": "B 220", "C 220": "C 220"}
    group |= {"m 220": "B 220", "n 220": "C 220"}
    _net, report = reduce_with_kron(build, group, threshold=0.0, resistance="complex")
    assert report.negative_resistance >= 1
    (bc,) = [
        ln
        for ln in build.planning["system"]["line_array"]
        if {ln["bus_a"], ln["bus_b"]} == {"B 220", "C 220"}
    ]
    assert "resistance" not in bc


def _dc_loss(
    buses: Sequence[str], lines: Sequence[Mapping[str, Any]], a: str, b: str
) -> float:
    """gtopt's DC loss sum R f^2 (p.u.) of a 1 p.u. transfer a -> b."""
    theta = _angles(buses, lines, a, b)
    total = 0.0
    for ln in lines:
        x = _x_pu(ln)
        if x is None:
            continue
        flow = (theta[ln["bus_a"]] - theta[ln["bus_b"]]) / x
        total += (_x_pu(ln, "resistance") or 0.0) * flow * flow
    return total


def _check_dcloss(build: CaseBuild, group: dict[str, str], kept: list[str]) -> None:
    full = [dict(ln) for ln in build.planning["system"]["line_array"]]
    full_buses = [b["name"] for b in build.planning["system"]["bus_array"]]
    _net, report = reduce_with_kron(build, group, threshold=0.0, resistance="dcloss")
    assert report.negative_resistance == 0
    red = build.planning["system"]["line_array"]
    for i, a in enumerate(kept):
        for b in kept[i + 1 :]:
            assert _dc_loss(kept, red, a, b) == pytest.approx(
                _dc_loss(full_buses, full, a, b), rel=1e-9
            )


def test_dcloss_keeps_the_loss_form_of_a_chain() -> None:
    build = _chain(use_line_losses=True)
    _check_dcloss(build, dict(CHAIN_GROUP), ["A 220", "B 220"])
    (line,) = build.planning["system"]["line_array"]
    pu = _x_pu(_line(0, "a", "b", 1.0)) or 0.0
    # equal X: the series chain keeps R1 + R2
    assert _x_pu(line, "resistance") == pytest.approx(4.0 * pu)


def test_dcloss_keeps_the_loss_form_of_a_star_and_a_mesh() -> None:
    names = ["A 220", "B 220", "C 220"]
    star = _build(
        [_bus(i + 1, n) for i, n in enumerate([*names, "h 220"])],
        [
            _line(
                i + 1,
                n,
                "h 220",
                10.0 * (i + 1),
                resistance=1.0 + i,
                use_line_losses=True,
                tmax_ab=100.0,
                tmax_ba=100.0,
            )
            for i, n in enumerate(names)
        ],
    )
    _check_dcloss(star, {n: n for n in names} | {"h 220": "A 220"}, names)
    fill = [ln for ln in star.planning["system"]["line_array"] if "kron" in ln["name"]]
    assert fill and fill[0]["resistance"] > 0 and fill[0]["use_line_losses"]
    # a mesh with R/X 0.1 on every line
    mesh = _mesh(use_line_losses=True)
    for ln in mesh.planning["system"]["line_array"]:
        ln["resistance"] = 0.1 * ln["reactance"]
    _check_dcloss(mesh, _group(mesh, KEPT), KEPT)


def test_dcloss_negative_conductance_is_zero() -> None:
    """Mixed R/X: a Kron branch gets g < 0; it is lossless and counted."""
    spec = [
        ("A 220", "m 220", 24.0, 30.0),
        ("m 220", "B 220", 47.0, 0.0),
        ("B 220", "n 220", 41.0, 0.0),
        ("n 220", "C 220", 16.0, 0.0),
        ("C 220", "m 220", 14.0, 0.0),
        ("A 220", "n 220", 21.0, 38.0),
    ]
    names = ["A 220", "B 220", "C 220", "m 220", "n 220"]
    build = _build(
        [_bus(i + 1, n) for i, n in enumerate(names)],
        [
            _line(i + 1, a, b, x, resistance=r, use_line_losses=True)
            for i, (a, b, x, r) in enumerate(spec)
        ],
    )
    group = {n: n for n in names[:3]} | {"m 220": "A 220", "n 220": "A 220"}
    _net, report = reduce_with_kron(build, group, threshold=0.0, resistance="dcloss")
    assert report.negative_resistance >= 1
    lines = build.planning["system"]["line_array"]
    assert any("resistance" not in ln for ln in lines)


def _weak_star() -> tuple[CaseBuild, dict[str, str]]:
    names = ["A 220", "B 220", "C 220", "D 220"]
    buses = [_bus(i + 1, n) for i, n in enumerate(names)] + [_bus(9, "h 220")]
    # D hangs on the hub by a very weak line: its fill-ins are weak
    ohms = [10.0, 10.0, 10.0, 10000.0]
    lines = [_line(i + 1, n, "h 220", x) for i, (n, x) in enumerate(zip(names, ohms))]
    group = {n: n for n in names} | {"h 220": "A 220"}
    return _build(buses, lines), group


def test_fill_in_x_cap() -> None:
    build, group = _weak_star()
    _net, report = reduce_with_kron(build, dict(group), threshold=0.0)
    assert report.fill_in_branches == 3 and report.capped_fill_ins == 0
    assert report.fill_in_max_x is None

    build, group = _weak_star()
    _net, report = reduce_with_kron(
        build, dict(group), threshold=0.0, fill_in_max_x=10.0
    )
    names = {ln["name"] for ln in build.planning["system"]["line_array"]}
    # B-D and C-D (about 41 pu) go; B-C (0.04 pu) and the corridors stay
    assert report.capped_fill_ins == 2 and report.fill_in_branches == 1
    assert not any("D 220" in n and "kron" in n for n in names)
    assert report.branches == 4 and build.summary["line_array"] == 4
    assert 0 < report.capped_susceptance_share < 1e-3
    # weak is not negligible: D's injection left over its three weak
    # branches (1/3 each); now A-D carries all of it
    assert report.ptdf_max_dropped == pytest.approx(1 / 3, abs=1e-3)
    assert report.ptdf_max_change == pytest.approx(2 / 3, abs=1e-3)

    # a pinned pair is never dropped
    build, group = _weak_star()
    _net, report = reduce_with_kron(
        build,
        dict(group),
        threshold=0.0,
        forced=[("B 220", "D 220")],
        fill_in_max_x=10.0,
    )
    assert report.capped_fill_ins == 1

    # nothing above the cap
    build, group = _weak_star()
    _net, report = reduce_with_kron(
        build, dict(group), threshold=0.0, fill_in_max_x=1e3
    )
    assert report.capped_fill_ins == 0 and report.fill_in_max_x == 1e3

    with pytest.raises(ValueError, match="fill-in X cap"):
        reduce_with_kron(build, dict(group), fill_in_max_x=0.0)
    with pytest.raises(ValueError, match="needs --reduce-equivalent kron"):
        EquivalentOptions(equivalent="corridor", kron_fill_in_max_x=1.0)
    opts = EquivalentOptions(kron_fill_in_max_x=10.0)
    assert opts.kron_fill_in_max_x == 10.0


def test_fill_in_x_cap_keeps_bridges() -> None:
    from gtopt_reduce_network import LinemapRow

    from ose2gtopt.equivalents import GroupedNetwork
    from ose2gtopt.kron import KronReport, cap_fill_ins

    kept = ["A 220", "B 220", "C 220"]
    # C hangs on one weak fill-in: dropping it would split the island
    lines = [
        {"uid": 1, "name": "A-B", "bus_a": "A 220", "bus_b": "B 220", "reactance": 0.1},
        {
            "uid": 2,
            "name": "B-C kron",
            "bus_a": "B 220",
            "bus_b": "C 220",
            "reactance": 50.0,
        },
    ]
    build = _build([_bus(i + 1, b) for i, b in enumerate(kept)], list(lines))
    net = GroupedNetwork(
        buses_full=3,
        lines_full=1,
        reps=kept,
        lines=list(lines),
        lossless=0,
        busmap=[],
        linemap=[LinemapRow(1, 1, "inter-cluster")],
    )
    report = KronReport(threshold=0.0, limits="sum")
    cap_fill_ins(build, net, kept, 1.0, set(), report)
    assert report.capped_bridges == 1 and report.capped_fill_ins == 0
    assert len(net.lines) == 2
