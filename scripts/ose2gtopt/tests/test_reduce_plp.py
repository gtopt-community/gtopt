# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--reduce-network plp``: bus matching, grouping, equivalents, report."""

from __future__ import annotations

import csv
import json
from collections import defaultdict
from pathlib import Path
from typing import Any

import pyarrow.parquet as pq
import pytest

from ose2gtopt.builder import CaseBuild, Schedules
from ose2gtopt.equivalents import apply_groups
from ose2gtopt.main import main
from ose2gtopt.reduction import EquivalentOptions
from ose2gtopt.reduce_plp import (
    BusMatch,
    PlpLine,
    PlpNetwork,
    _abbrev_score,
    _ose_parts,
    _plp_parts,
    _shortest_path,
    load_aliases,
    match_buses,
    nearest_groups,
    pin_plp_paths,
    read_plp_network,
    reduce_to_plp,
    write_reduction,
)

# ---------------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------------


def _plp(buses: list[str], lines: list[tuple[str, str, float, float]]) -> PlpNetwork:
    return PlpNetwork(
        buses=tuple(buses),
        lines=tuple(
            PlpLine(
                name=f"{a}->{b}",
                bus_a=a,
                bus_b=b,
                tmax_ab=ab,
                tmax_ba=ba,
                operational=True,
            )
            for a, b, ab, ba in lines
        ),
    )


def _adj(lines: list[tuple[str, str]]) -> dict[str, set[str]]:
    out: dict[str, set[str]] = defaultdict(set)
    for a, b in lines:
        out[a].add(b)
        out[b].add(a)
    return out


def _line(uid: int, a: str, b: str, x: float = 10.0, **extra: Any) -> dict[str, Any]:
    return {
        "uid": uid,
        "name": f"{a}->{b} {uid}",
        "bus_a": a,
        "bus_b": b,
        "voltage": 220.0,
        "reactance": x,
        **extra,
    }


def _build(
    buses: list[dict[str, Any]],
    lines: list[dict[str, Any]],
    *,
    stages: int = 2,
    blocks: int = 2,
    elements: dict[str, list[dict[str, Any]]] | None = None,
) -> CaseBuild:
    block_array = [{"uid": i + 1, "duration": 1.0} for i in range(stages * blocks)]
    stage_array = [
        {"uid": s + 1, "first_block": s * blocks, "count_block": blocks}
        for s in range(stages)
    ]
    system: dict[str, Any] = {"bus_array": buses, "line_array": lines}
    system.update(elements or {})
    return CaseBuild(
        planning={
            "options": {},
            "simulation": {"block_array": block_array, "stage_array": stage_array},
            "system": system,
        },
        schedules=Schedules(),
        issues=[],
        summary={},
    )


def _bus(uid: int, name: str, **extra: Any) -> dict[str, Any]:
    return {"uid": uid, "name": name, "voltage": 220.0, **extra}


def _table(build: CaseBuild, cls: str, fld: str) -> list[tuple[Any, ...]]:
    cols = build.schedules.cols[(cls, fld)]
    keys = [k for k in ("stage", "block", "uid", "value") if k in cols]
    return list(zip(*(cols[k] for k in keys)))


# ---------------------------------------------------------------------------
# name parsing and scoring
# ---------------------------------------------------------------------------


def test_plp_parts() -> None:
    assert _plp_parts("PAzucar220_aux2") == (["p", "azucar"], [], 220.0, True)
    assert _plp_parts("Coronel066") == (["coronel"], [], 66.0, False)
    assert _plp_parts("Tuniche154_II") == (["tuniche"], ["ii"], 154.0, False)
    assert _plp_parts("SFcoMost066")[0] == ["s", "fco", "most"]
    assert _plp_parts("Ancoa500auxS")[3] is True
    assert _plp_parts("Tuniche_1") == (["tuniche", "1"], [], None, False)
    # a 4-digit run is not read as kV from its last digits.
    assert _plp_parts("X2200") == (["x", "2200"], [], None, False)


def test_ose_parts() -> None:
    assert _ose_parts("Pan de Azucar Aux 220") == (["pan", "de", "azucar"], 220.0, True)
    assert _ose_parts("Talca 1 066") == (["talca", "1"], 66.0, False)
    assert _ose_parts("Esperanza 220 SING") == (["esperanza", "sing"], 220.0, False)
    assert _ose_parts("Cholguan 13.2") == (["cholguan"], 13.2, False)
    assert _ose_parts("Nodo") == (["nodo"], None, False)


def test_abbrev_score() -> None:
    assert _abbrev_score(["p", "azucar"], ["pan", "de", "azucar"]) == 2
    assert _abbrev_score(["ohiggins"], ["o", "higgins"]) == 0
    assert _abbrev_score(["s", "fco", "most"], ["san", "francisco", "de", "mostazal"])
    assert _abbrev_score(["nva", "cardones"], ["nueva", "cardones"]) == 2
    # unmatched words cost: 2 per word, 1 per section word, 0 per stop word
    assert _abbrev_score(["coronel"], ["coronel", "a"]) == 1
    assert _abbrev_score(["talinay"], ["tap", "talinay"]) == 2
    assert _abbrev_score(["talca"], ["talcahuano"]) == 2
    assert _abbrev_score(["x"], ["pan"]) is None


# ---------------------------------------------------------------------------
# bus matching
# ---------------------------------------------------------------------------


def test_match_methods() -> None:
    ose = [
        "Alto Norte 110",
        "Atacama 220",
        "Pan de Azucar 220",
        "Pan de Azucar Aux 220",
        "Coronel A 066",
        "Coronel B 066",
        "Talca 1 066",
        "Talcahuano 066",
        "Nueva Cardones 500",
    ]
    plp = _plp(
        [
            "AltoNorte110",
            "Atacama220_BP1",
            "PAzucar220",
            "PAzucar220_aux",
            "Coronel066",
            "Talca066",
            "NvaCardones500",
            "Ghost220",
            "Aliased220",
            "Dropped220",
        ],
        [],
    )
    aliases = {"Aliased220": "Atacama 220", "Dropped220": None}
    got = match_buses(plp, ose, {}, aliases)
    assert got["AltoNorte110"] == BusMatch("Alto Norte 110", "exact")
    assert got["Atacama220_BP1"].ose == "Atacama 220"
    assert got["Atacama220_BP1"].method == "abbrev"  # suffix tokens cost 2
    assert got["PAzucar220"].ose == "Pan de Azucar 220"
    assert got["PAzucar220_aux"].ose == "Pan de Azucar Aux 220"
    assert got["Coronel066"].method == "sections"
    assert got["Coronel066"].ose == "Coronel A 066"
    assert got["Coronel066"].sections == ("Coronel B 066",)
    assert got["Talca066"].ose == "Talca 1 066"  # a number word is cheap
    assert got["NvaCardones500"].ose == "Nueva Cardones 500"
    assert got["Ghost220"] == BusMatch(None, "none")
    assert got["Aliased220"] == BusMatch("Atacama 220", "alias")
    assert got["Dropped220"] == BusMatch(None, "none")


def test_match_name_method_and_bad_alias() -> None:
    plp = _plp(["PanAzucar220"], [])
    got = match_buses(plp, ["Pan de Azucar 220"], {}, {})
    assert got["PanAzucar220"] == BusMatch("Pan de Azucar 220", "name")
    with pytest.raises(ValueError, match="no such bar"):
        match_buses(plp, ["Pan de Azucar 220"], {}, {"PanAzucar220": "Nowhere 220"})


def test_match_proximity_and_ambiguous() -> None:
    ose = ["Don Hector Norte 220", "Don Hector Sur 220", "Vecino 220", "Lejos 220"]
    adj = _adj(
        [
            ("Vecino 220", "Don Hector Norte 220"),
            ("Don Hector Norte 220", "Lejos 220"),
            ("Lejos 220", "Don Hector Sur 220"),
        ]
    )
    plp = _plp(["DonHector220", "Vecino220"], [("DonHector220", "Vecino220", 1, 1)])
    got = match_buses(plp, ose, adj, {})
    assert got["DonHector220"].method == "proximity"
    assert got["DonHector220"].ose == "Don Hector Norte 220"
    assert set(got["DonHector220"].candidates) == {
        "Don Hector Norte 220",
        "Don Hector Sur 220",
    }
    # no matched neighbour: nothing to tell the candidates apart
    alone = _plp(["DonHector220"], [])
    got = match_buses(alone, ose, adj, {})
    assert got["DonHector220"].method == "ambiguous"
    assert got["DonHector220"].ose is None
    # a neighbour at the same distance from both: still ambiguous
    tie = _adj(
        [("Vecino 220", "Don Hector Norte 220"), ("Vecino 220", "Don Hector Sur 220")]
    )
    got = match_buses(plp, ose, tie, {})
    assert got["DonHector220"].method == "ambiguous"


def test_load_aliases(tmp_path: Path) -> None:
    bundled = load_aliases([None])
    assert bundled["Chuquicamata100"] == "Chuquicamata 110"
    extra = tmp_path / "a.csv"
    extra.write_text(
        "plp_bus,ose_bus,note\n"
        "Chuquicamata100,,no counterpart\n"
        "#Comment,X 220,\n"
        ",Y 220,\n"
        "New220,Nueva 220,\n"
        "\n",
        encoding="utf-8",
    )
    got = load_aliases([None, extra])
    assert got["Chuquicamata100"] is None
    assert got["New220"] == "Nueva 220"
    assert "#Comment" not in got
    bad = tmp_path / "bad.csv"
    bad.write_text("plp,ose\nA,B\n", encoding="utf-8")
    with pytest.raises(ValueError, match="plp_bus,ose_bus"):
        load_aliases([bad])


# ---------------------------------------------------------------------------
# grouping and path pinning
# ---------------------------------------------------------------------------


def test_nearest_groups() -> None:
    buses = ["A", "m1", "m2", "B", "island", "island2"]
    edges = [
        ("A", "m1", 1.0),
        ("m1", "m2", 5.0),
        ("m2", "B", 1.0),
        ("m2", "B", 0.5),  # parallel: the smaller weight counts
        ("island", "island2", 1.0),
    ]
    got = nearest_groups(buses, edges, ["A", "B"])
    assert got == {
        "A": "A",
        "m1": "A",
        "m2": "B",
        "B": "B",
        "island": "island",
        "island2": "island2",
    }
    with pytest.raises(ValueError, match="no kept bus"):
        nearest_groups(buses, edges, [])


def test_shortest_path() -> None:
    adj = {"a": [("b", 1.0)], "b": [("a", 1.0), ("c", 2.0)], "c": [("b", 2.0)]}
    assert _shortest_path(adj, "a", "c") == [("a", 0.0), ("b", 1.0), ("c", 3.0)]
    assert not _shortest_path(adj, "a", "zz")


def test_pin_plp_paths() -> None:
    # A - t1 - t2 - B, with t1/t2 nearer to C (a third kept bus) than to A/B
    edges = [
        ("A", "t1", 3.0),
        ("t1", "t2", 0.5),
        ("t2", "B", 3.0),
        ("t1", "C", 1.0),
        ("t2", "C", 1.0),
        ("A", "K", 1.0),
        ("K", "B", 1.0),
        ("B", "D", 1.0),
        ("D", "J", 1e-6),  # J is part of D's station
        ("J", "E", 1.0),
    ]
    buses = ["A", "t1", "t2", "B", "C", "K", "D", "J", "E"]
    plp = _plp(
        ["A", "B", "C", "K", "D", "E"],
        [("A", "B", 1, 1), ("B", "E", 1, 1), ("A", "K", 1, 1)],
    )
    matches = {n: BusMatch(n, "exact") for n in plp.buses}
    group = nearest_groups(buses, edges, plp.buses)
    assert group["t1"] == "C" and group["t2"] == "C"
    pinned, via = pin_plp_paths(plp, matches, group, edges)
    # A-B runs through K (a kept bus): left alone; B-E through D's station
    assert pinned == 0
    assert via == {"A->B": ["K"], "B->E": ["D"]}
    # without K, the A-B path through t1/t2 is pinned to A and B
    edges2 = [e for e in edges if "K" not in e[:2]]
    buses2 = [b for b in buses if b != "K"]
    plp2 = _plp(["A", "B", "C"], [("A", "B", 1, 1), ("A", "C", 1, 1)])
    matches2 = {n: BusMatch(n, "exact") for n in plp2.buses}
    group2 = nearest_groups(buses2, edges2, plp2.buses)
    pinned, via = pin_plp_paths(plp2, matches2, group2, edges2)
    assert pinned == 1 and "A->B" not in via
    assert group2["t1"] == "A" and group2["t2"] == "B"


def test_pin_respects_earlier_pins() -> None:
    # PLP lines A-B and C-D share the inner bar m (nearest to E); the first
    # pin takes m, the second path then runs through A's group
    edges = [
        ("A", "m", 1.0),
        ("m", "B", 1.0),
        ("C", "m", 1.0),
        ("m", "D", 1.0),
        ("m", "E", 0.5),
    ]
    buses = ["A", "m", "B", "C", "D", "E"]
    plp = _plp(["A", "B", "C", "D", "E"], [("A", "B", 1, 1), ("C", "D", 1, 1)])
    matches = {n: BusMatch(n, "exact") for n in plp.buses}
    group = nearest_groups(buses, edges, plp.buses)
    assert group["m"] == "E"
    pinned, via = pin_plp_paths(plp, matches, group, edges)
    assert pinned == 1 and via == {"C->D": ["A"]}
    assert group["m"] == "A"


# ---------------------------------------------------------------------------
# the reduction
# ---------------------------------------------------------------------------


def _three_bus_build() -> CaseBuild:
    """A - m - B, two parallel A-m lines, m-B scheduled, a dropped island."""
    buses = [
        _bus(1, "A 220"),
        _bus(2, "m 220", reference_theta=0.0),
        _bus(3, "B 220"),
        _bus(4, "Tap 220", active="active"),
    ]
    lines = [
        _line(1, "A 220", "m 220", 10.0, tmax_ab=100.0, tmax_ba=90.0),
        _line(2, "m 220", "A 220", 10.0, tmax_ab=50.0, tmax_ba=40.0),
        _line(
            3,
            "m 220",
            "B 220",
            1.0,
            tmax_ab="tmax_ab",
            tmax_ba="tmax_ba",
            active="active",
            use_line_losses=True,
            loss_segments=3,
            resistance=0.5,
        ),
        _line(4, "B 220", "Tap 220", 0.0),  # no reactance: DC
    ]
    elements = {
        "demand_array": [{"uid": 1, "name": "d", "bus": "m 220"}],
        "generator_array": [{"uid": 1, "name": "g", "bus": "Tap 220"}],
        "flow_array": [{"uid": 1, "name": "f", "junction": "j"}, "not-a-dict"],
    }
    build = _build(buses, lines, elements=elements)
    sch = build.schedules
    for stage, blocks in ((1, (1, 2)), (2, (3, 4))):
        sch.add("Line", "active", 3, 1.0 if stage == 1 else 0.0, stage=stage)
        sch.add("Bus", "active", 4, 1.0 if stage == 2 else 0.0, stage=stage)
        for block in blocks:
            sch.add("Line", "tmax_ab", 3, 10.0 * block, stage=stage, block=block)
            sch.add("Line", "tmax_ba", 3, 5.0 * block, stage=stage, block=block)
    return build


def test_reduce_scalar_scheduled_and_dc() -> None:
    build = _three_bus_build()
    plp = _plp(["A220", "B220", "Tap220"], [("A220", "B220", 300.0, 200.0)])
    report = reduce_to_plp(build, plp)
    system = build.planning["system"]
    assert [b["name"] for b in system["bus_array"]] == ["A 220", "B 220", "Tap 220"]
    # m (with the reference angle) joined A (nearer: 10||10 = 5 < 1? no: 1)
    ref = [b["name"] for b in system["bus_array"] if "reference_theta" in b]
    assert len(ref) == 1
    lines = {ln["name"]: ln for ln in system["line_array"]}
    assert report.buses == 3 and report.buses_full == 4
    assert report.kept_buses == 3 and report.island_buses == 0
    dc = [ln for ln in lines.values() if ln.get("type") == "dc"]
    assert len(dc) == 1 and "reactance" not in dc[0]
    # elements follow their bar
    assert system["demand_array"][0]["bus"] in {"A 220", "B 220"}
    assert system["generator_array"][0]["bus"] == "Tap 220"
    assert report.plp_line_status == {"represented": 1}
    assert len(report.busmap) == 4
    assert {r.rule for r in report.linemap} <= {"inter-cluster", "intra-cluster"}
    assert build.summary["buses_full"] == 4 and build.summary["bus_array"] == 3
    assert any("--reduce-network plp: 4 -> 3 buses" in i for i in build.issues)


def _sum_options() -> EquivalentOptions:
    """The old corridor rule: the sum of the member limits."""
    return EquivalentOptions(corridor_capacity="sum")


def test_reduce_limits_share_by_direction() -> None:
    # two equal-reactance parallel A-m lines split the flow 50/50: the
    # corridor binds when its weaker member does (2 x min), not at the sum
    build = _three_bus_build()
    reduce_to_plp(build, _plp(["A220", "m220", "B220", "Tap220"], []))
    lines = build.planning["system"]["line_array"]
    am = next(ln for ln in lines if {ln["bus_a"], ln["bus_b"]} == {"A 220", "m 220"})
    forward = am["bus_a"] == "A 220"
    ab, ba = (2 * min(100.0, 40.0), 2 * min(90.0, 50.0))
    assert (am["tmax_ab"], am["tmax_ba"]) == pytest.approx(
        (ab, ba) if forward else (ba, ab)
    )
    # the single-member m-B corridor keeps its member's schedule exactly
    mb = next(ln for ln in lines if {ln["bus_a"], ln["bus_b"]} == {"m 220", "B 220"})
    fwd = mb["bus_a"] == "m 220"
    tab = {
        (s, b): v for s, b, u, v in _table(build, "Line", "tmax_ab") if u == mb["uid"]
    }
    first = 10.0 if fwd else 5.0
    assert tab == {(1, 1): first, (1, 2): 2 * first, (2, 3): 0.0, (2, 4): 0.0}


def test_reduce_limits_share_unequal_reactance() -> None:
    # X 1 and 3 ohm in parallel: shares 3/4 and 1/4; the 1-ohm line (100 MW)
    # binds first at 133.3 MW although the members sum to 200 MW
    buses = [_bus(1, "A 220"), _bus(2, "B 220")]
    lines = [
        _line(1, "A 220", "B 220", 1.0, tmax_ab=100.0, tmax_ba=100.0),
        _line(2, "A 220", "B 220", 3.0, tmax_ab=100.0, tmax_ba=100.0),
    ]
    build = _build(buses, lines, stages=1, blocks=1)
    reduce_to_plp(build, _plp(["A220", "B220"], []))
    (eq,) = build.planning["system"]["line_array"]
    assert eq["tmax_ab"] == pytest.approx(400.0 / 3)
    assert eq["tmax_ba"] == pytest.approx(400.0 / 3)
    # the old rule stays reachable
    build = _build(buses, lines, stages=1, blocks=1)
    reduce_to_plp(build, _plp(["A220", "B220"], []), options=_sum_options())
    (eq,) = build.planning["system"]["line_array"]
    assert (eq["tmax_ab"], eq["tmax_ba"]) == (200.0, 200.0)


def test_reduce_limits_share_scheduled_operation() -> None:
    # stage 2: line 1 is out, line 2 carries the whole corridor alone
    buses = [_bus(1, "A 220"), _bus(2, "B 220")]
    lines = [
        _line(1, "A 220", "B 220", 1.0, tmax_ab=100.0, tmax_ba=100.0, active="active"),
        _line(2, "A 220", "B 220", 1.0, tmax_ab=60.0, tmax_ba=60.0),
    ]
    build = _build(buses, lines)
    build.schedules.add("Line", "active", 1, 1.0, stage=1)
    build.schedules.add("Line", "active", 1, 0.0, stage=2)
    reduce_to_plp(build, _plp(["A220", "B220"], []))
    (eq,) = build.planning["system"]["line_array"]
    tab = {(s, b): v for s, b, _u, v in _table(build, "Line", "tmax_ab")}
    assert tab == pytest.approx(
        {(1, 1): 120.0, (1, 2): 120.0, (2, 3): 60.0, (2, 4): 60.0}
    )
    assert eq["tmax_ab"] == "tmax_ab"
    # an unlimited member never binds: the limited one caps the corridor
    unl = [
        _line(1, "A 220", "B 220", 1.0),
        _line(2, "A 220", "B 220", 1.0, tmax_ab=60.0, tmax_ba=60.0),
    ]
    build = _build(buses, unl, stages=1, blocks=1)
    reduce_to_plp(build, _plp(["A220", "B220"], []))
    (eq,) = build.planning["system"]["line_array"]
    assert (eq["tmax_ab"], eq["tmax_ba"]) == pytest.approx((120.0, 120.0))
    # every member unlimited: an unlimited corridor
    both = [_line(1, "A 220", "B 220", 1.0), _line(2, "A 220", "B 220", 2.0)]
    build = _build(buses, both, stages=1, blocks=1)
    reduce_to_plp(build, _plp(["A220", "B220"], []))
    (eq,) = build.planning["system"]["line_array"]
    assert "tmax_ab" not in eq and "tmax_ba" not in eq
    # scheduled operation, both unlimited: still unlimited in every row
    sched = [
        _line(1, "A 220", "B 220", 1.0, active="active"),
        _line(2, "A 220", "B 220", 2.0),
    ]
    build = _build(buses, sched)
    build.schedules.add("Line", "active", 1, 1.0, stage=1)
    build.schedules.add("Line", "active", 1, 0.0, stage=2)
    reduce_to_plp(build, _plp(["A220", "B220"], []))
    (eq,) = build.planning["system"]["line_array"]
    assert "tmax_ab" not in eq and "tmax_ba" not in eq
    assert ("Line", "tmax_ab") not in build.schedules.cols


def test_corridor_capacity_rule_is_validated() -> None:
    with pytest.raises(ValueError, match="corridor_capacity"):
        EquivalentOptions(corridor_capacity="max")
    build = _build([_bus(1, "A 220")], [], stages=1, blocks=1)
    with pytest.raises(ValueError, match="capacity must be"):
        apply_groups(build, {"A 220": "A 220"}, capacity="max")


def test_reduce_limits_sum_by_direction() -> None:
    build = _three_bus_build()
    # keep A and m: the two parallel A-m lines become one equivalent
    plp = _plp(["A220", "m220", "B220", "Tap220"], [])
    reduce_to_plp(build, plp, options=_sum_options())
    lines = build.planning["system"]["line_array"]
    am = next(ln for ln in lines if {ln["bus_a"], ln["bus_b"]} == {"A 220", "m 220"})
    forward = am["bus_a"] == "A 220"
    ab, ba = (100.0 + 40.0, 90.0 + 50.0)
    assert (am["tmax_ab"], am["tmax_ba"]) == ((ab, ba) if forward else (ba, ab))
    assert am["reactance"] == pytest.approx(5.0 * 100 / 220**2)
    assert "active" not in am and "use_line_losses" not in am
    # m-B: one scheduled member -> its schedule (times its operation)
    mb = next(ln for ln in lines if {ln["bus_a"], ln["bus_b"]} == {"m 220", "B 220"})
    assert mb["tmax_ab"] == "tmax_ab" and mb["active"] == "active"
    assert mb["use_line_losses"] is True and mb["loss_segments"] == 3
    assert "loss_envelope" not in mb
    uid = mb["uid"]
    fwd = mb["bus_a"] == "m 220"
    tab = {(s, b): v for s, b, u, v in _table(build, "Line", "tmax_ab") if u == uid}
    first = 10.0 if fwd else 5.0
    assert tab == {(1, 1): first, (1, 2): 2 * first, (2, 3): 0.0, (2, 4): 0.0}
    act = {s: v for s, u, v in _table(build, "Line", "active") if u == uid}
    assert act == {1: 1.0, 2: 0.0}
    # Tap's bus schedule is kept (it is a kept bus of its own)
    bus_act = _table(build, "Bus", "active")
    assert bus_act == [(1, 4, 0.0), (2, 4, 1.0)]


def test_reduce_unlimited_members() -> None:
    buses = [_bus(1, "A 220"), _bus(2, "B 220"), _bus(3, "C 220")]
    lines = [
        _line(1, "A 220", "B 220", use_line_losses=True, loss_envelope=300.0),
        _line(2, "A 220", "B 220", tmax_ab=100.0, tmax_ba=100.0, use_line_losses=True),
        _line(3, "B 220", "C 220", use_line_losses=True),  # no rating
        _line(4, "A 220", "C 220", tmax_ab="tmax_ab", tmax_ba=20.0),
    ]
    build = _build(buses, lines, stages=1, blocks=1)
    build.schedules.add("Line", "tmax_ab", 4, 70.0, stage=1, block=1)
    plp = _plp(["A220", "B220", "C220"], [])
    report = reduce_to_plp(build, plp, options=_sum_options())
    out = {
        frozenset((ln["bus_a"], ln["bus_b"])): ln
        for ln in build.planning["system"]["line_array"]
    }
    ab = out[frozenset(("A 220", "B 220"))]
    assert "tmax_ab" not in ab and ab["loss_envelope"] == pytest.approx(400.0)
    assert ab["use_line_losses"] is True
    bc = out[frozenset(("B 220", "C 220"))]
    assert "use_line_losses" not in bc and "tmax_ab" not in bc
    assert report.lossless_unlimited_equivalents == 1
    # a scheduled member with a scalar reverse limit
    ac = out[frozenset(("A 220", "C 220"))]
    assert ac["tmax_ab"] == "tmax_ab"


def test_reduce_envelope_voltage_fallbacks_and_no_corridor() -> None:
    buses = [_bus(1, "A 220"), _bus(2, "B 220"), _bus(3, "C 220"), _bus(4, "t 220")]
    lines = [
        _line(1, "A 220", "B 220", use_line_losses=True, loss_envelope=300.0),
        _line(2, "A 220", "B 220", tmax_ab="tmax_ab", tmax_ba="tmax_ba"),
        # no line voltage: gtopt's V = 1
        {"uid": 3, "name": "l3", "bus_a": "B 220", "bus_b": "t 220", "reactance": 4.0},
        {"uid": 4, "name": "l4", "bus_a": "t 220", "bus_b": "C 220", "reactance": 4.0},
    ]
    build = _build(buses, lines, stages=1, blocks=1)
    build.schedules.add("Line", "tmax_ab", 2, 70.0, stage=1, block=1)
    build.schedules.add("Line", "tmax_ba", 2, 90.0, stage=1, block=1)
    plp = _plp(["A220", "B220", "C220"], [("A220", "C220", 1.0, 1.0)])
    report = reduce_to_plp(build, plp, options=_sum_options())
    out = {
        frozenset((ln["bus_a"], ln["bus_b"])): ln
        for ln in build.planning["system"]["line_array"]
    }
    assert out[frozenset(("A 220", "B 220"))]["loss_envelope"] == pytest.approx(390.0)
    assert report.plp_line_status == {"no_corridor": 1}
    assert report.plp_lines_not_represented[0]["via"] == "B 220"
    assert any("runs through B 220" in i for i in build.issues)
    # no line voltage: V = 1, the equivalent keeps X / V^2
    pu = _build(
        [{"uid": 1, "name": "A 220"}, {"uid": 2, "name": "B 220"}],
        [{"uid": 1, "name": "l", "bus_a": "A 220", "bus_b": "B 220", "reactance": 0.2}],
    )
    reduce_to_plp(pu, _plp(["A220", "B220"], []))
    eq = pu.planning["system"]["line_array"][0]
    assert eq["reactance"] / eq["voltage"] ** 2 == pytest.approx(0.2)


def test_reduce_plp_ratings_and_errors() -> None:
    build = _three_bus_build()
    plp = _plp(
        ["A220", "B220", "Tap220", "Ghost220"],
        [("A220", "B220", 300.0, 200.0), ("B220", "Ghost220", 1.0, 1.0)],
    )
    report = reduce_to_plp(build, plp, line_ratings="plp")
    ab = next(
        ln
        for ln in build.planning["system"]["line_array"]
        if {ln["bus_a"], ln["bus_b"]} == {"A 220", "B 220"}
    )
    want = (300.0, 200.0) if ab["bus_a"] == "A 220" else (200.0, 300.0)
    assert (ab["tmax_ab"], ab["tmax_ba"]) == want
    assert report.plp_line_status == {"represented": 1, "unmatched": 1}
    assert report.unmatched_plp_buses == ["Ghost220"]
    assert report.plp_lines_not_represented[0]["status"] == "unmatched"
    assert any("Ghost220" in i for i in build.issues)
    with pytest.raises(ValueError, match="corridor\\|plp"):
        reduce_to_plp(_three_bus_build(), plp, line_ratings="nope")
    bad = _three_bus_build()
    bad.schedules.add("Line", "tcost", 1, 1.0, stage=1)
    with pytest.raises(ValueError, match="tcost"):
        reduce_to_plp(bad, plp)


def test_reduce_sections_internal_and_reference() -> None:
    buses = [
        _bus(1, "Coronel A 066", voltage=66.0),
        _bus(2, "Coronel B 066", voltage=66.0, reference_theta=0.0),
        _bus(3, "Lagunillas 154", voltage=154.0),
        _bus(4, "Lone 066", voltage=66.0),
    ]
    lines = [
        _line(1, "Coronel A 066", "Coronel B 066", 1.0, voltage=66.0),
        _line(2, "Coronel B 066", "Lagunillas 154", 5.0, voltage=154.0),
        {"uid": 3, "name": "pu", "bus_a": "Lone 066", "bus_b": "Coronel A 066"},
    ]
    build = _build(buses, lines)
    plp = _plp(
        ["Coronel066", "Lagunillas154", "Coronel066_aux"],
        [
            ("Coronel066", "Lagunillas154", 10.0, 10.0),
            ("Coronel066", "Coronel066_aux", 1.0, 1.0),
        ],
    )
    # corridor: Lone 066 hangs off a line without reactance (a transport
    # link), which Kron cannot eliminate (it would keep Lone 066)
    report = reduce_to_plp(
        build,
        plp,
        aliases={"Coronel066_aux": "Coronel A 066"},
        options=EquivalentOptions(equivalent="corridor"),
    )
    names = [b["name"] for b in build.planning["system"]["bus_array"]]
    assert names == ["Coronel A 066", "Lagunillas 154"]
    ref = [b for b in build.planning["system"]["bus_array"] if "reference_theta" in b]
    assert [b["name"] for b in ref] == ["Coronel A 066"]
    assert report.plp_line_status == {"internal": 1, "represented": 1}
    assert report.shared_ose_buses == {
        "Coronel A 066": ["Coronel066", "Coronel066_aux"]
    }
    assert report.match_methods == {"alias": 1, "exact": 1, "sections": 1}


def test_reduce_drops_reference_falls_back() -> None:
    # the reference bar is an island bar that is not kept -> first kept bus
    buses = [_bus(1, "A 220"), _bus(2, "B 220"), _bus(3, "Iso 220")]
    buses[2]["reference_theta"] = 0.0
    lines = [_line(1, "A 220", "B 220")]
    build = _build(buses, lines)
    reduce_to_plp(build, _plp(["A220", "B220"], [("A220", "B220", 1, 1)]))
    out = build.planning["system"]["bus_array"]
    # Iso is an island: kept as it is, with its reference angle
    assert [b["name"] for b in out if "reference_theta" in b] == ["Iso 220"]


def test_reduce_island_buses_and_not_operational() -> None:
    buses = [
        _bus(1, "A 220"),
        _bus(2, "B 220"),
        _bus(3, "Iso 220"),
        _bus(4, "Iso2 220"),
    ]
    lines = [_line(1, "A 220", "B 220"), _line(2, "Iso 220", "Iso2 220")]
    build = _build(buses, lines)
    plp = PlpNetwork(
        buses=("A220", "B220"),
        lines=(PlpLine("off", "A220", "B220", 1.0, 1.0, False),),
    )
    report = reduce_to_plp(build, plp)
    assert report.island_buses == 2
    assert report.plp_line_status == {"not_operational": 1}


def test_reduce_bus_activity_or() -> None:
    buses = [
        _bus(1, "A 220", active="active"),
        _bus(2, "m 220", active="active"),
        _bus(3, "B 220"),
    ]
    lines = [_line(1, "A 220", "m 220", 1.0), _line(2, "m 220", "B 220", 9.0)]
    build = _build(buses, lines)
    for stage in (1, 2):
        build.schedules.add("Bus", "active", 1, float(stage == 2), stage=stage)
        build.schedules.add("Bus", "active", 2, float(stage == 1), stage=stage)
    reduce_to_plp(build, _plp(["A220", "B220"], []))
    out = {b["name"]: b for b in build.planning["system"]["bus_array"]}
    assert "active" not in out["A 220"]  # A or m operates every stage
    assert ("Bus", "active") not in build.schedules.cols


def test_write_reduction(tmp_path: Path) -> None:
    build = _three_bus_build()
    report = reduce_to_plp(build, _plp(["A220", "B220", "Tap220"], []))
    write_reduction(report, tmp_path / "out")
    data = json.loads((tmp_path / "out" / "reduce_plp_report.json").read_text())
    assert data["buses"] == 3 and "busmap" not in data
    assert data["matches"]["A220"]["method"] == "exact"
    with (tmp_path / "out" / "busmap.csv").open(encoding="utf-8") as fh:
        assert len(list(csv.DictReader(fh))) == 4
    assert (tmp_path / "out" / "linemap.csv").exists()


# ---------------------------------------------------------------------------
# PLP files and the command line
# ---------------------------------------------------------------------------


def _write_plp(root: Path, bars: list[str], lines: list[str]) -> Path:
    root.mkdir(parents=True, exist_ok=True)
    rows = "\n".join(f"  {i + 1}   '{b}'" for i, b in enumerate(bars))
    (root / "plpbar.dat").write_text(
        f"# bars\n# Numero de Barras\n {len(bars)}\n# Numero Nombre\n{rows}\n",
        encoding="utf-8",
    )
    (root / "plpcnfli.dat").write_text(
        "# lines\n# Num  Perd  ERM  Ang\n"
        f" {len(lines)}  T  'M'  1000.d0\n# Caracteristicas\n"
        + "\n".join(lines)
        + "\n",
        encoding="utf-8",
    )
    return root


def test_read_plp_network(tmp_path: Path) -> None:
    root = _write_plp(
        tmp_path / "plp",
        ["Norte220", "Sur154"],
        ["'Norte220->Sur154'  150.0  140.0  1  2  220.0  1.0  10.0  T  3  T"],
    )
    net = read_plp_network(root)
    assert net.buses == ("Norte220", "Sur154")
    assert net.lines[0] == PlpLine(
        "Norte220->Sur154", "Norte220", "Sur154", 150.0, 140.0, True
    )
    assert net.neighbours() == {"Norte220": {"Sur154"}, "Sur154": {"Norte220"}}
    with pytest.raises(ValueError, match="not a directory"):
        read_plp_network(tmp_path / "missing")
    bad = _write_plp(
        tmp_path / "bad",
        ["Norte220"],
        ["'X'  1.0  1.0  1  9  220.0  1.0  10.0  T  3  T"],
    )
    with pytest.raises(ValueError, match="unknown bar number"):
        read_plp_network(bad)


def test_convert_reduce_network(tmp_path: Path, flat_dir: Path) -> None:
    plp = _write_plp(
        tmp_path / "plp",
        ["Norte220", "Sur154"],
        ["'Norte220->Sur154'  150.0  140.0  1  2  220.0  1.0  10.0  T  3  T"],
    )
    out = tmp_path / "red"
    argv = [
        "convert",
        str(flat_dir),
        "-o",
        str(out),
        "--last-stage",
        "2007-02",
        "--simulations",
        "1",
        "--method",
        "monolithic",
        "--reduce-network",
        "plp",
        "--plp",
        str(plp),
    ]
    assert main(argv) == 0
    plan = json.loads((out / "red.json").read_text())
    names = sorted(b["name"] for b in plan["system"]["bus_array"])
    assert names == ["Norte 220", "Sur 154"]
    assert all(
        ln["bus_a"] in names and ln["bus_b"] in names
        for ln in plan["system"]["line_array"]
    )
    report = json.loads((out / "reduce_plp_report.json").read_text())
    assert report["plp_line_status"] == {"represented": 1}
    assert (out / "busmap.csv").exists()
    if (out / "Line" / "tmax_ab.parquet").exists():
        table = pq.read_table(out / "Line" / "tmax_ab.parquet")
        uids = {ln["uid"] for ln in plan["system"]["line_array"]}
        assert set(table.column("uid").to_pylist()) <= uids
    # --plp is required with --reduce-network plp
    assert main(argv[:-2] + ["-o", str(tmp_path / "x")]) == 2


def test_reduce_ignores_never_active_lines() -> None:
    # A - m - B, plus a retired line that would pull m to B
    build = _build(
        [_bus(1, "A 220"), _bus(2, "m 220"), _bus(3, "B 220")],
        [
            _line(1, "A 220", "m 220", 1.0),
            _line(2, "m 220", "B 220", 30.0),
            _line(3, "B 220", "m 220", 0.1, active=False),
        ],
    )
    report = reduce_to_plp(build, _plp(["A220", "B220"], [("A220", "B220", 1.0, 1.0)]))
    assert report.equivalents["inactive_lines"] == 1 and report.lines_full == 3
    # without the retired line m is nearer A (1 < 30)
    assert {r.original_bus_uid: r.cluster_bus_uid for r in report.busmap}[2] == 1
    assert any(r.rule == "never-active" for r in report.linemap)


def test_bundled_ancoa_aux_s_alias_gives_charrua_corridors() -> None:
    """Ancoa500auxS is the S section: both Charrua 500 lines get a corridor."""
    names = [
        "Alto Jahuel 500",
        "Ancoa Aux 500",
        "Ancoa 500",
        "Ancoa Aux S 500",
        "Charrua Aux 500",
        "Charrua 500",
        "Nueva Charrua Aux N 500",
        "Nueva Charrua 500",
    ]
    pairs = [
        ("Alto Jahuel 500", "Ancoa Aux 500", 10.0),
        ("Ancoa Aux 500", "Ancoa 500", 1e-5),
        ("Ancoa 500", "Ancoa Aux S 500", 1e-5),
        ("Ancoa Aux S 500", "Charrua Aux 500", 10.0),
        ("Charrua Aux 500", "Charrua 500", 1e-5),
        ("Ancoa Aux S 500", "Nueva Charrua Aux N 500", 10.0),
        ("Nueva Charrua Aux N 500", "Nueva Charrua 500", 1e-5),
    ]
    build = _build(
        [_bus(i + 1, n, voltage=500.0) for i, n in enumerate(names)],
        [
            _line(i + 1, a, b, x, voltage=500.0, tmax_ab=1000.0, tmax_ba=1000.0)
            for i, (a, b, x) in enumerate(pairs)
        ],
        stages=1,
        blocks=1,
    )
    plp = _plp(
        ["AJahuel500", "Ancoa500", "Ancoa500auxS", "Charrua500", "EntreRios500"],
        [
            ("Ancoa500", "AJahuel500", 2800.0, 2800.0),
            ("Charrua500", "Ancoa500auxS", 2078.0, 2078.0),
            ("EntreRios500", "Ancoa500auxS", 1663.0, 1663.0),
            ("Ancoa500auxS", "Ancoa500", 2400.0, 1920.0),
        ],
    )
    aliases = load_aliases([None])
    assert aliases["Ancoa500auxS"] == "Ancoa Aux S 500"
    report = reduce_to_plp(build, plp, aliases=aliases)
    assert not report.plp_lines_not_represented
    corridors = {
        frozenset((ln["bus_a"], ln["bus_b"]))
        for ln in build.planning["system"]["line_array"]
    }
    assert frozenset(("Charrua 500", "Ancoa Aux S 500")) in corridors
    assert frozenset(("Nueva Charrua 500", "Ancoa Aux S 500")) in corridors
