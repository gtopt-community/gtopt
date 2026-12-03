# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Topology repairs: overrides, island joins, level transformers."""

from __future__ import annotations

import csv
from pathlib import Path
from typing import Any

import pytest

from infotec2gtopt import _repair as rep
from infotec2gtopt._network import (
    Branch,
    BuildOptions,
    Bus,
    Network,
    Unit,
    build_network,
)
from infotec2gtopt._quality import Quality
from infotec2gtopt.tests.synthetic import raw_fixture

TEMPLATE = Path(rep.__file__).parent / "templates" / "overrides.csv"


def _bus(uid: int, site: str, kv: float, kind: str = "substation") -> Bus:
    return Bus(uid=uid, name=f"{site} {kv:g}", kv=kv, site=("s", site),
               site_name=site, kind=kind)  # fmt: skip


def _line(net: Network, a: int, b: int, **kw: Any) -> Branch:
    kw.setdefault("kind", "line")
    br = Branch(uid=len(net.branches) + 1, name=f"L{a}-{b}-{len(net.branches)}",
                bus_a=a, bus_b=b, kv=net.bus(a).kv, r_ohm=1.0, x_ohm=4.0, **kw)  # fmt: skip
    net.branches.append(br)
    return br


def _adder(net: Network):  # noqa: ANN202
    def add(**kw: Any) -> Branch:
        br = Branch(uid=len(net.branches) + 1, **kw)
        net.branches.append(br)
        return br

    return add


def _grid() -> Network:
    """Main: ALFA 220 - BETA 220 - BETA 66; apart: CENTRAL ALFA 220
    (plant, 100 MW), BETA 13.8 (a level of BETA, 20 MW), GAMMA 220 and
    GAMMA DOS 220 (two equal-score candidates for GAMMA I), OMEGA 110."""
    net = Network()
    for b in (
        _bus(1, "ALFA", 220), _bus(2, "BETA", 220), _bus(3, "BETA", 66),
        _bus(4, "CENTRAL ALFA", 220), _bus(5, "BETA", 13.8),
        _bus(6, "TAP GAMMA", 220), _bus(7, "TAP OFF GAMMA", 220),
        _bus(8, "GAMMA I", 220), _bus(9, "OMEGA", 110),
        _bus(10, "STAR", 220, "star"), _bus(11, "ZETA", 13.2),
    ):  # fmt: skip
        net.buses.append(b)
    _line(net, 1, 2)
    _line(net, 2, 3)
    _line(net, 2, 6)
    _line(net, 2, 7)
    net.units += [
        Unit(uid=1, name="BIG", kind="generator", bus=1, pmax=500),
        Unit(uid=2, name="PLANT", kind="generator", bus=4, pmax=100),
        Unit(uid=3, name="MV", kind="generator", bus=5, pmax=20),
        Unit(uid=4, name="G", kind="generator", bus=8, pmax=5),
        Unit(uid=5, name="O", kind="generator", bus=9, pmax=3),
    ]
    return net


def test_names_and_scores() -> None:
    assert rep.core_words("CENTRAL RAPEL (ENEL GENERACION)") == ["rapel"]
    assert rep.core_words("EST. N°129A (TAP MISTRAL)") == ["mistral"]
    assert rep.core_name("TAP OFF LA CRUZ") == "lacruz"
    assert rep.name_score("CENTRAL ALFA", "ALFA") == 1.0
    assert rep.name_score("LOS VIENTOS", "VALLE DE LOS VIENTOS") == 0.92
    assert rep.name_score("MALGARIDA I", "MALGARIDA") == 0.92
    assert rep.name_score("RUCUE II", "RUCUE") == 0.9
    assert rep.name_score("PETROQUIM", "TAP PETROQUÍMICAS") == 0.9
    assert rep.name_score("TALCA", "TALCAHUANO") < 0.85
    assert rep.name_score("MOVIL", "TAP VITOR N°2 MOVIL") < 0.85
    assert rep.name_score("CENTRAL", "ALFA") == 0.0
    assert 0 < rep.name_score("ALFA", "ALFO") < 0.85


def test_read_overrides(tmp_path: Path) -> None:
    rows = rep.read_overrides(TEMPLATE)
    assert [r.action for r in rows] == ["merge", "tie", "map_bus", "map_unit", "drop"]
    assert rows[1].x_ohm == 2.0 and rows[1].rate_mva == 80.0
    assert rows[2].share == 1.0 and rows[4].b == ""
    assert not rep.read_overrides(None)
    bad = tmp_path / "bad.csv"
    bad.write_text("action,a,b\nsplit,X,Y\n", encoding="utf-8")
    with pytest.raises(ValueError, match="unknown action"):
        rep.read_overrides(bad)


def test_template_applies_to_the_synthetic_network() -> None:
    ovs = rep.read_overrides(TEMPLATE)
    net = build_network(raw_fixture(), BuildOptions(overrides=ovs))
    ev = net.quality.events
    assert ev["override_merge"] == 1 and ev["override_tie"] == 1
    names = {b.uid: b.name for b in net.buses}
    planta = next(b.uid for b in net.buses if b.name == "PLANTA 220")
    assert all(planta not in (br.bus_a, br.bus_b) for br in net.branches)
    tie = next(br for br in net.branches if br.name.startswith("TIE "))
    assert {names[tie.bus_a], names[tie.bus_b]} == {"SUR 66", "CENTRO 66"}
    assert tie.x_ohm == 2.0 and tie.rate_mva == 80.0 and "override" in tie.notes


def test_overrides_not_found_and_typical_tie() -> None:
    net = _grid()
    q = Quality()
    ovs = [
        rep.Override("merge", "NOPE 1", "ALFA 220"),
        rep.Override("tie", "ALFA 220", "ALFA 220"),
        rep.Override("map_bus", "x", "y"),
        rep.Override("tie", "OMEGA 110", "BETA 66"),
    ]
    rep.apply_overrides(net, q, ovs, _adder(net))
    assert q.events["override_bus_not_found"] == 2
    tie = net.branches[-1]
    assert tie.notes == ["override"] and tie.r_ohm > 0 and tie.rate_mva


def test_components_and_move() -> None:
    net = _grid()
    root, main = rep.components(net)
    assert root[1] == root[3] == main and root[4] != main
    net.bus(4).shunt_q = 5.0
    _line(net, 4, 1)
    rep.move_buses(net, {4: 1})
    assert net.units[1].bus == 1 and net.bus(1).shunt_q == 5.0
    assert all(br.bus_a != br.bus_b for br in net.branches)  # self-loop gone
    assert rep.components(Network()) == ({}, 0)


def test_join_islands() -> None:
    net = _grid()
    q = Quality()
    done = rep.join_islands(net, q, 0.85, 0.07)
    joined = {d["bus"]: (d["into"], d["score"]) for d in done}
    assert joined["CENTRAL ALFA 220"] == ("ALFA 220", 1.0)
    assert "GAMMA I 220" not in joined  # two candidates with one score
    assert "BETA 13.8" not in joined  # no 13.8 kV bus in the main island
    assert "OMEGA 110" not in joined  # no name match
    assert net.units[1].bus == 1
    assert q.events["island_joined_by_name"] == 1


def test_level_transformers_and_report(tmp_path: Path) -> None:
    net = _grid()
    q = Quality()
    rep.join_islands(net, q, 0.85, 0.07)
    net.checks["line_problems"] = [{"line": "OMEGA - BETA 110KV", "problem": "x"}]
    assert rep.add_level_transformers(net, q, _adder(net)) == 1
    tr = net.branches[-1]
    assert tr.name == "TYPICAL BETA 66/BETA 13.8" and tr.notes == ["typical"]
    assert tr.sn_mva == 30.0 and tr.x_ohm > tr.r_ohm > 0
    rows = {r["bus"]: r for r in rep.island_rows(net, 0.07)}
    assert rows["OMEGA 110"]["cause"] == "line_lost"
    assert rows["GAMMA I 220"]["cause"] == "no_line_in_registry"
    assert rows["GAMMA I 220"]["score_1"] == rows["GAMMA I 220"]["score_2"]
    assert "ZETA 13.2" not in rows  # no units: not listed
    # an island that holds a level of a main-island site
    net2 = _grid()
    net2.bus(5).kind = "tap"  # not a substation: no typical transformer
    assert rep.add_level_transformers(net2, Quality(), _adder(net2)) == 0
    left = {r["bus"]: r["cause"] for r in rep.island_rows(net2, 0.07)}
    assert left["BETA 13.8"] == "level_not_linked"
    out = tmp_path / "x.csv"
    rep.write_rows(out, rep.ISLAND_COLUMNS, rep.island_rows(net2, 0.07))
    got = list(csv.DictReader(out.open(encoding="utf-8")))
    assert got and set(got[0]) == set(rep.ISLAND_COLUMNS)


def test_open_small_loops_opens_a_meshing_ssaa_transformer_only() -> None:
    """Plant 0.4 kV bus tied to the substation by its unit transformers
    and, wrongly, by a 75 kVA station-service unit: that one opens; a
    radial station-service transformer stays."""
    net = Network()
    net.buses += [_bus(1, "S", 13.2), _bus(2, "P", 23.0), _bus(3, "S", 0.4),
                  _bus(4, "Q", 0.4)]  # fmt: skip
    _line(net, 1, 2)
    unit = _line(net, 2, 3, kind="transformer", rate_mva=2.0)
    ssaa = _line(net, 1, 3, kind="transformer", rate_mva=0.075)
    radial = _line(net, 1, 4, kind="transformer", rate_mva=0.05)
    q = Quality()
    assert rep.open_small_loops(net, q, 1.0) == [ssaa.name]
    assert not ssaa.in_service and unit.in_service and radial.in_service
    assert q.events["small_transformer_loop_opened"] == 1


def test_open_small_loops_keeps_one_of_two_parallel_small_units() -> None:
    net = Network()
    net.buses += [_bus(1, "S", 13.2), _bus(2, "S", 0.4)]
    a = _line(net, 1, 2, kind="transformer", rate_mva=0.1)
    b = _line(net, 1, 2, kind="transformer", rate_mva=0.2)
    assert rep.open_small_loops(net, Quality(), 1.0) == [a.name]
    assert b.in_service
