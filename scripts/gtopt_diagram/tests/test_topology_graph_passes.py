# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The networkx passes of the topology builder on small synthetic grids.

Each pass (HV backbone k-core, focus distance, electrical loops,
betweenness, communities) is checked for its result on a grid where the
answer is known, and for its early exits (too few buses, no live line,
an empty core, an unknown focus bus).
"""

from __future__ import annotations

from typing import Any

import pytest

from gtopt_diagram._graph_model import FilterOptions
from gtopt_diagram.gtopt_diagram import TopologyBuilder

pytest.importorskip("networkx")


def _grid(n: int, edges: list[tuple[int, int]], **line_extra: Any) -> dict:
    buses = [{"uid": i, "name": f"b{i}", "voltage": 220} for i in range(1, n + 1)]
    lines = [
        {
            "uid": k,
            "name": f"l{a}_{b}",
            "bus_a": a,
            "bus_b": b,
            "reactance": 0.1 * k,
            **line_extra,
        }
        for k, (a, b) in enumerate(edges, start=1)
    ]
    return {"system": {"name": "g", "bus_array": buses, "line_array": lines}}


def _builder(planning: dict, **opts: Any) -> TopologyBuilder:
    opts.setdefault("draw_logical_elements", False)
    opts.setdefault("aggregate", "none")
    b = TopologyBuilder(planning, opts=FilterOptions(**opts))
    b.build()
    return b


def _bid(b: TopologyBuilder, uid: int) -> str:
    bus = next(x for x in b.sys["bus_array"] if x["uid"] == uid)
    return b._bid(bus)  # pylint: disable=protected-access


def _attr(b: TopologyBuilder, name: str) -> Any:
    """A pass result stashed on the model (set dynamically by the pass)."""
    return getattr(b.model, name)


def _ring(n: int) -> list[tuple[int, int]]:
    return [(i, i % n + 1) for i in range(1, n + 1)]


# ── HV backbone (k-core, k >= 3) ───────────────────────────────────────


def test_hv_backbone_is_the_three_core() -> None:
    # K4 on buses 1-4 (every degree 3) plus a pendant path 4-5-6-7-8
    k4 = [(1, 2), (1, 3), (1, 4), (2, 3), (2, 4), (3, 4)]
    b = _builder(_grid(8, [*k4, (4, 5), (5, 6), (6, 7), (7, 8)]))
    assert _attr(b, "hv_backbone_buses") == {_bid(b, u) for u in (1, 2, 3, 4)}


@pytest.mark.parametrize(
    ("n", "edges", "extra"),
    [
        (8, _ring(8), {}),  # a ring has no 3-core
        (8, _ring(8), {"active": False}),  # no live line at all
        (7, [(1, 2), (1, 3), (1, 4), (2, 3), (2, 4), (3, 4)], {}),  # < 8 buses
    ],
)
def test_hv_backbone_early_exits(n: int, edges: list, extra: dict) -> None:
    b = _builder(_grid(n, edges, **extra))
    assert not getattr(b.model, "hv_backbone_buses", None)


# ── focus distance ─────────────────────────────────────────────────────


def test_focus_distance_weighted_by_reactance() -> None:
    # path 1-2-3 plus an isolated bus 4; reactances 0.1, 0.2
    planning = _grid(4, [(1, 2), (2, 3)])
    b = _builder(planning, focus_buses=["b1"], focus_hops=10)
    dist = _attr(b, "bus_focus_distance")
    assert dist[_bid(b, 1)] == 0
    assert dist[_bid(b, 2)] == pytest.approx(0.1)
    assert dist[_bid(b, 3)] == pytest.approx(0.3)
    assert _bid(b, 4) not in dist  # unreachable


def test_focus_distance_multi_source_takes_the_nearest() -> None:
    b = _builder(_grid(3, [(1, 2), (2, 3)]), focus_buses=["b1", 3], focus_hops=10)
    dist = _attr(b, "bus_focus_distance")
    assert dist[_bid(b, 3)] == 0
    # b2 is 0.1 from b1 and 0.2 from b3: the nearest focus bus wins
    assert dist[_bid(b, 2)] == pytest.approx(0.1)
    assert dist[_bid(b, 1)] == 0


def test_focus_distance_zero_reactance_is_floored() -> None:
    planning = _grid(2, [(1, 2)])
    planning["system"]["line_array"][0]["reactance"] = 0.0
    b = _builder(planning, focus_buses=["b1"], focus_hops=10)
    assert _attr(b, "bus_focus_distance")[_bid(b, 2)] == pytest.approx(0.001)


def test_focus_distance_early_exits() -> None:
    # no lines at all
    no_lines = _grid(2, [])
    b = _builder(no_lines, focus_buses=["b1"])
    assert not getattr(b.model, "bus_focus_distance", None)
    # focus names that resolve to no bus
    b = _builder(_grid(2, [(1, 2)]), focus_buses=["nope"])
    assert not getattr(b.model, "bus_focus_distance", None)


# ── electrical loops ───────────────────────────────────────────────────


def test_electrical_loops_cycle_basis() -> None:
    b = _builder(_grid(5, [*_ring(4), (4, 5)]))
    loops = _attr(b, "electrical_loops")
    assert len(loops) == 1
    assert sorted(loops[0]) == sorted(_bid(b, u) for u in (1, 2, 3, 4))


@pytest.mark.parametrize(
    ("n", "edges"),
    [
        (5, [(1, 2), (2, 3), (3, 4), (4, 5)]),  # a tree: no cycle
        (3, [(1, 2), (2, 3)]),  # fewer than 3 edges
        (2, [(1, 2)]),  # fewer than 3 buses
    ],
)
def test_electrical_loops_none(n: int, edges: list) -> None:
    b = _builder(_grid(n, edges))
    assert not getattr(b.model, "electrical_loops", None)


# ── betweenness ────────────────────────────────────────────────────────


def test_backbone_betweenness_bridge_scores_highest() -> None:
    # two triangles joined by the bridge 3-4
    edges = [(1, 2), (2, 3), (1, 3), (3, 4), (4, 5), (5, 6), (4, 6)]
    b = _builder(_grid(6, edges))
    eb = _attr(b, "edge_betweenness")
    bridge = (_bid(b, 3), _bid(b, 4))
    assert eb[bridge] == pytest.approx(1.0)
    assert eb[bridge[::-1]] == pytest.approx(1.0)
    assert all(0.0 < v <= 1.0 for v in eb.values())
    assert eb[(_bid(b, 1), _bid(b, 2))] < 1.0


def test_backbone_betweenness_skips_dc_and_small_cases() -> None:
    edges = [(1, 2), (2, 3), (3, 4)]
    b = _builder(_grid(4, edges, type="HVDC"))  # every line DC
    assert not getattr(b.model, "edge_betweenness", None)
    b = _builder(_grid(3, [(1, 2), (2, 3)]))  # < 4 buses
    assert not getattr(b.model, "edge_betweenness", None)


# ── communities ────────────────────────────────────────────────────────


def test_communities_tag_two_regions() -> None:
    # two 4-cliques joined by one line
    a = [(1, 2), (1, 3), (1, 4), (2, 3), (2, 4), (3, 4)]
    c = [(5, 6), (5, 7), (5, 8), (6, 7), (6, 8), (7, 8)]
    b = _builder(_grid(8, [*a, *c, (4, 5)]))
    tags = {n.node_id: n.super_cluster for n in b.model.nodes if n.kind == "bus"}
    left = {tags[_bid(b, u)] for u in (1, 2, 3, 4)}
    right = {tags[_bid(b, u)] for u in (5, 6, 7, 8)}
    assert len(left) == 1 and len(right) == 1 and left != right
    assert all(t.startswith("community:") for t in left | right)


def test_communities_ignore_small_groups() -> None:
    # three disjoint pairs: every community has < 3 buses
    b = _builder(_grid(6, [(1, 2), (3, 4), (5, 6)]))
    assert not any(
        (n.super_cluster or "").startswith("community:") for n in b.model.nodes
    )


# ── static helpers ─────────────────────────────────────────────────────


@pytest.mark.parametrize(
    ("fuel", "family"),
    [
        ("Gas_EnelMejillones_GN_A", "Gas_EnelMejillones"),
        ("GLP_Plant_B", "GLP_Plant"),
        ("FuelOil_X_INF", "FuelOil_X"),
        ("Diesel_AguasBlancas", "Diesel_AguasBlancas"),
        ("Carbon_Unit_Tier_2", "Carbon_Unit_Tier_2"),  # not tier-subdivided
        ("Biomasa", "Biomasa"),
    ],
)
def test_fuel_family(fuel: str, family: str) -> None:
    assert TopologyBuilder._fuel_family(fuel) == family  # pylint: disable=protected-access


@pytest.mark.parametrize(
    ("line", "x", "x1"),
    [
        ({"reactance": 0.25}, 0.25, 0.25),
        ({"reactance": "0.5"}, 0.5, 0.5),
        ({}, 0.0, 1.0),
        ({"reactance": None}, 0.0, 1.0),
        ({"reactance": "n/a"}, 0.0, 1.0),
        ({"reactance": [1]}, 0.0, 1.0),
        ({"reactance": -0.1}, -0.1, 1.0),
    ],
)
def test_line_reactance(line: dict, x: float, x1: float) -> None:
    # pylint: disable=protected-access
    assert TopologyBuilder._line_reactance(line) == pytest.approx(x)
    assert TopologyBuilder._reactance_or_one(line) == pytest.approx(x1)


def test_bus_ref_resolver_names_and_uids() -> None:
    ref, by_uid = TopologyBuilder._bus_ref_resolver(  # pylint: disable=protected-access
        [{"uid": 1, "name": "A"}, {"uid": 2}, {"name": "no_uid"}]
    )
    assert ref == {1: 1, "1": 1, "A": 1, 2: 2, "2": 2}
    assert set(by_uid) == {1, 2}
