# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Limits of intra-group lines on the reduced network (``intra_limits``)."""

from __future__ import annotations

from typing import Any

import numpy as np
import pytest

from ose2gtopt.builder import CaseBuild
from ose2gtopt.intra_limits import line_ptdf_rows, snapshot_network
from ose2gtopt.reduction import EquivalentOptions, finish_reduction
from ose2gtopt.tests.test_reduce_plp import _build, _bus, _line, _table

#: coupler reactance [ohm at 220 kV]: 0.01 ohm = 2e-5 pu (a station coupler)
COUPLER_X = 0.01
#: per-block B->A limit of the coupler: (stage, block) -> MW
COUPLER_BA = {(1, 1): 80.0, (1, 2): 70.0, (2, 3): 60.0, (2, 4): 60.0}


def _coupler_build(*, extra_path: bool = False, second_feed: bool = False) -> CaseBuild:
    buses = [_bus(1, "G 220"), _bus(2, "A 220"), _bus(3, "Aux 220"), _bus(4, "H 220")]
    lines = [
        _line(1, "G 220", "Aux 220", 10.0, tmax_ab=500.0, tmax_ba=500.0),
        _line(2, "Aux 220", "A 220", COUPLER_X, tmax_ab=100.0, tmax_ba="tmax_ba"),
        _line(3, "G 220", "H 220", 10.0, tmax_ab=400.0, tmax_ba=400.0),
    ]
    if extra_path:
        lines.append(_line(4, "G 220", "A 220", 20.0, tmax_ab=300.0, tmax_ba=300.0))
    if second_feed:
        lines.append(_line(5, "H 220", "Aux 220", 10.0, tmax_ab=300.0, tmax_ba=300.0))
    build = _build(buses, lines)
    for (stage, block), val in COUPLER_BA.items():
        build.schedules.add("Line", "tmax_ba", 2, val, stage=stage, block=block)
    return build


def _group() -> dict[str, str]:
    return {"G 220": "G 220", "A 220": "A 220", "Aux 220": "A 220", "H 220": "H 220"}


def _corridor(build: CaseBuild, a: str, b: str) -> dict[str, Any]:
    (line,) = [
        ln
        for ln in build.planning["system"]["line_array"]
        if {ln["bus_a"], ln["bus_b"]} == {a, b}
    ]
    return line


def _limits(build: CaseBuild, line: dict[str, Any], fld: str) -> dict[Any, float]:
    val = line[fld]
    if not isinstance(val, str):
        return {k: float(val) for k in COUPLER_BA}
    return {(s, b): v for s, b, u, v in _table(build, "Line", fld) if u == line["uid"]}


def test_line_ptdf_rows() -> None:
    build = _coupler_build(extra_path=True)
    full = snapshot_network(build)
    rows = line_ptdf_rows(full.buses, full.lines.values(), [1, 2, 4, 99])
    assert set(rows) == {1, 2, 4}
    idx = {b: i for i, b in enumerate(full.buses)}
    # 1 MW from G to A: 2/3 over G-Aux-A (10 + 2e-5 ohm vs 20 ohm)
    share = rows[1][idx["G 220"]] - rows[1][idx["A 220"]]
    assert share == pytest.approx(20.0 / (20.0 + 10.0 + COUPLER_X))
    assert rows[2][idx["G 220"]] - rows[2][idx["A 220"]] == pytest.approx(share)
    assert rows[4][idx["G 220"]] - rows[4][idx["A 220"]] == pytest.approx(1 - share)
    # H hangs off G radially: no G-A line carries an H injection
    assert rows[1][idx["H 220"]] - rows[1][idx["G 220"]] == pytest.approx(0.0)


@pytest.mark.parametrize("equivalent", ["corridor", "kron"])
def test_coupler_limits_series(equivalent: str) -> None:
    # default: the coupler inside the A group is unmonitored
    build = _coupler_build()
    finish_reduction(build, _group(), EquivalentOptions(equivalent=equivalent))
    line = _corridor(build, "G 220", "A 220")
    assert _limits(build, line, "tmax_ab") == dict.fromkeys(COUPLER_BA, 500.0)

    build = _coupler_build()
    opts = EquivalentOptions(equivalent=equivalent, coupler_limits=True)
    _net, extra = finish_reduction(build, _group(), opts)
    rep = extra["coupler_limits"]
    assert rep["couplers"] == 1 and rep["corridors"] == 1
    assert rep["applied"] == ["Aux 220->A 220 2"] and not rep["not_in_series"]
    line = _corridor(build, "G 220", "A 220")
    # the coupler's A->B (Aux -> A) caps the corridor's G -> A direction
    fwd, bwd = (
        ("tmax_ab", "tmax_ba") if line["bus_a"] == "G 220" else ("tmax_ba", "tmax_ab")
    )
    assert _limits(build, line, fwd) == pytest.approx(dict.fromkeys(COUPLER_BA, 100.0))
    assert _limits(build, line, bwd) == pytest.approx(COUPLER_BA)
    # a corridor without a coupler keeps its scalar limits
    assert _corridor(build, "G 220", "H 220")["tmax_ab"] == 400.0


def test_coupler_limits_not_in_series() -> None:
    # a parallel G-A path: the coupler carries 2/3 of the corridor
    build = _coupler_build(extra_path=True)
    opts = EquivalentOptions(equivalent="kron", coupler_limits=True)
    _net, extra = finish_reduction(build, _group(), opts)
    rep = extra["coupler_limits"]
    assert rep["not_in_series"] == ["Aux 220->A 220 2"] and rep["corridors"] == 0
    # the coupler feeds two corridors (G-A and H-A): none of them alone
    build = _coupler_build(second_feed=True)
    _net, extra = finish_reduction(build, _group(), opts)
    assert extra["coupler_limits"]["not_in_series"] == ["Aux 220->A 220 2"]


def test_coupler_limits_out_of_service_and_unlimited() -> None:
    build = _coupler_build()
    system = build.planning["system"]
    # the corridor member is unlimited; the coupler is out in stage 2
    del system["line_array"][0]["tmax_ab"], system["line_array"][0]["tmax_ba"]
    system["line_array"][1]["active"] = "active"
    for stage, on in ((1, 1.0), (2, 0.0)):
        build.schedules.add("Line", "active", 2, on, stage=stage)
    opts = EquivalentOptions(equivalent="corridor", coupler_limits=True)
    finish_reduction(build, _group(), opts)
    line = _corridor(build, "G 220", "A 220")
    fwd = "tmax_ab" if line["bus_a"] == "G 220" else "tmax_ba"
    got = _limits(build, line, fwd)
    assert got[(1, 1)] == pytest.approx(100.0)
    # out of service: the corridor stays open (a large limit)
    assert got[(2, 3)] >= 1e5


def test_coupler_options() -> None:
    with pytest.raises(ValueError, match="coupler share"):
        EquivalentOptions(coupler_share=0.0)
    assert EquivalentOptions().coupler_limits is False
    # no stages: nothing to cap
    build = _coupler_build()
    build.planning["simulation"]["stage_array"] = []
    opts = EquivalentOptions(equivalent="corridor", coupler_limits=True)
    _net, extra = finish_reduction(build, _group(), opts)
    assert extra["coupler_limits"]["corridors"] == 0
    assert np.isfinite(_corridor(build, "G 220", "A 220")["tmax_ab"])


def _uc_rhs(build: CaseBuild, uid: int) -> dict[Any, float]:
    return {
        (s, b): v for s, b, u, v in _table(build, "UserConstraint", "rhs") if u == uid
    }


def test_flowgates_meshed(tmp_path: Any) -> None:
    csv_path = tmp_path / "binding.csv"
    csv_path.write_text(
        "line,uid\nAux 220->A 220 2,2\nnot a line,77\n", encoding="utf-8"
    )
    build = _coupler_build(extra_path=True)
    # the coupler is out of service in stage 2
    system = build.planning["system"]
    system["line_array"][1]["active"] = "active"
    for stage, on in ((1, 1.0), (2, 0.0)):
        build.schedules.add("Line", "active", 2, on, stage=stage)
    opts = EquivalentOptions(
        equivalent="kron", coupler_limits=True, flowgates=str(csv_path)
    )
    _net, extra = finish_reduction(build, _group(), opts)
    assert extra["flowgates_unknown"] == ["not a line"]
    gates = extra["flowgates"]
    assert gates["lines"] == ["Aux 220->A 220 2"] and gates["constraints"] == 2
    ucs = system["user_constraint_array"]
    assert [u["name"] for u in ucs] == [
        "flowgate Aux 220->A 220 2 ab",
        "flowgate Aux 220->A 220 2 ba",
    ]
    line = _corridor(build, "G 220", "A 220")
    share = 20.0 / (20.0 + 10.0 + COUPLER_X)
    sign = 1.0 if line["bus_a"] == "G 220" else -1.0
    coef = f"{share:.6g} * line({line['uid']}).flow"
    assert ucs[0]["expression"] == ("" if sign > 0 else "-") + coef + " <= 0"
    assert ucs[1]["expression"] == ("-" if sign > 0 else "") + coef + " <= 0"
    assert all(u["rhs"] == "rhs" for u in ucs)
    ab, ba = _uc_rhs(build, ucs[0]["uid"]), _uc_rhs(build, ucs[1]["uid"])
    assert ab[(1, 1)] == 100.0 and ba[(1, 2)] == 70.0
    # out of service: an open (large) right-hand side
    assert ab[(2, 3)] >= 1e5 and ba[(2, 4)] >= 1e5
    # the corridor keeps its own limits (the coupler is not in series)
    assert extra["coupler_limits"]["not_in_series"] == ["Aux 220->A 220 2"]


def test_flowgates_prune_and_skip(tmp_path: Any) -> None:
    csv_path = tmp_path / "binding.csv"
    csv_path.write_text("uid\n2\n", encoding="utf-8")
    # every term below the prune: no constraint, the line is reported
    build = _coupler_build(extra_path=True)
    opts = EquivalentOptions(
        equivalent="kron", flowgates=str(csv_path), flowgate_prune=1.0
    )
    _net, extra = finish_reduction(build, _group(), opts)
    gates = extra["flowgates"]
    assert gates["constraints"] == 0 and gates["unknown"] == ["Aux 220->A 220 2"]
    assert gates["pruned_max"] == pytest.approx(20.0 / (30.0 + COUPLER_X), abs=1e-6)
    # a coupler applied by --coupler-limits gets no flowgate
    build = _coupler_build()
    opts = EquivalentOptions(
        equivalent="kron", coupler_limits=True, flowgates=str(csv_path)
    )
    _net, extra = finish_reduction(build, _group(), opts)
    assert extra["coupler_limits"]["corridors"] == 1
    assert extra["flowgates"]["constraints"] == 0 and not extra["flowgates"]["lines"]
    # no stages: nothing to emit
    build = _coupler_build(extra_path=True)
    build.planning["simulation"]["stage_array"] = []
    opts = EquivalentOptions(equivalent="kron", flowgates=str(csv_path))
    _net, extra = finish_reduction(build, _group(), opts)
    assert extra["flowgates"]["constraints"] == 0
    with pytest.raises(ValueError, match="flowgate prune"):
        EquivalentOptions(flowgate_prune=-1.0)


def test_flowgates_auto() -> None:
    build = _coupler_build(extra_path=True)
    build.planning["system"]["generator_array"] = [
        {"uid": 1, "name": "g", "bus": "G 220", "pmax": 500.0}
    ]
    build.planning["system"]["demand_array"] = [
        {"uid": 1, "name": "d", "bus": "A 220", "lmax": 150.0}
    ]
    # 150 MW G -> A puts 100 MW on the coupler: its 100 MW A->B limit binds
    opts = EquivalentOptions(equivalent="kron", flowgates="auto")
    _net, extra = finish_reduction(build, _group(), opts)
    assert extra["flowgates"]["lines"] == ["Aux 220->A 220 2"]
    assert extra["flowgates"]["source"] == "auto"


def _station_build(*, limited: bool = False) -> CaseBuild:
    buses = [
        _bus(1, "A Aux 220"),
        _bus(2, "A 220"),
        _bus(3, "B 220"),
        _bus(4, "A Aux S 220"),
    ]
    coupler: dict[str, Any] = {"tmax_ab": 50.0, "tmax_ba": 50.0} if limited else {}
    lines = [
        _line(1, "A Aux 220", "A 220", COUPLER_X, **coupler),
        _line(2, "A Aux S 220", "A Aux 220", COUPLER_X),
        _line(3, "A Aux 220", "B 220", 10.0, tmax_ab=100.0, tmax_ba=100.0),
    ]
    elements = {
        "generator_array": [{"uid": 1, "name": "g", "bus": "B 220", "pmax": 200.0}],
        "demand_array": [{"uid": 1, "name": "d", "bus": "A 220", "lmax": 150.0}],
    }
    return _build(buses, lines, elements=elements)


def _all_kept(build: CaseBuild) -> dict[str, str]:
    return {b["name"]: b["name"] for b in build.planning["system"]["bus_array"]}


def test_merge_station_couplers() -> None:
    build = _station_build()
    opts = EquivalentOptions(equivalent="kron", merge_station_couplers=True)
    group = _all_kept(build)
    _net, extra = finish_reduction(build, group, opts)
    rep = extra["station_couplers"]
    assert rep["couplers"] == 2 and not rep["kept_binding"]
    assert rep["merged"] == {"A Aux 220": "A 220", "A Aux S 220": "A 220"}
    assert group["A Aux S 220"] == "A 220"
    (line,) = build.planning["system"]["line_array"]
    assert {line["bus_a"], line["bus_b"]} == {"A 220", "B 220"}
    # default: the couplers stay as reduced lines
    build = _station_build()
    finish_reduction(build, _all_kept(build), EquivalentOptions(equivalent="kron"))
    assert len(build.planning["system"]["line_array"]) == 3


def test_merge_station_couplers_keeps_binding(tmp_path: Any) -> None:
    # 150 MW through the 50 MW coupler: it can bind, so it stays
    build = _station_build(limited=True)
    opts = EquivalentOptions(equivalent="kron", merge_station_couplers=True)
    _net, extra = finish_reduction(build, _all_kept(build), opts)
    rep = extra["station_couplers"]
    assert rep["kept_binding"] == ["A Aux 220->A 220 1"]
    assert rep["merged"] == {"A Aux S 220": "A Aux 220"}
    # named by a --flowgates FILE: stays even when the proxy says it cannot bind
    csv_path = tmp_path / "binding.csv"
    csv_path.write_text("line\nA Aux 220->A 220 1\n", encoding="utf-8")
    build = _station_build(limited=True)
    build.planning["system"]["demand_array"][0]["lmax"] = 1.0
    opts = EquivalentOptions(
        equivalent="kron", merge_station_couplers=True, flowgates=str(csv_path)
    )
    _net, extra = finish_reduction(build, _all_kept(build), opts)
    assert extra["station_couplers"]["kept_binding"] == ["A Aux 220->A 220 1"]


def test_flowgate_injection_terms(tmp_path: Any) -> None:
    # G - M - A radial, M merged into A; the M-A line is limited
    buses = [_bus(1, "G 220"), _bus(2, "M 220"), _bus(3, "A 220")]
    lines = [
        _line(1, "G 220", "M 220", 10.0),
        _line(2, "M 220", "A 220", 5.0, tmax_ab=100.0, tmax_ba=100.0),
    ]
    # M is closer to A: its elements move to A (the demand splits 2/3, 1/3)
    elements = {
        "generator_array": [
            {"uid": 1, "name": "g", "bus": "G 220", "pmax": 100.0},
            {"uid": 2, "name": "gm", "bus": "M 220", "pmax": 50.0},
        ],
        "demand_array": [{"uid": 1, "name": "dm", "bus": "M 220", "lmax": 40.0}],
        "battery_array": [
            {"uid": 1, "name": "bm", "bus": "M 220"},
            {"uid": 2, "name": "planned", "bus": "M 220", "active": "active"},
        ],
    }
    group = {"G 220": "G 220", "M 220": "A 220", "A 220": "A 220"}
    csv_path = tmp_path / "gates.csv"
    csv_path.write_text("uid\n2\n", encoding="utf-8")
    exprs = {}
    for inj in (False, True):
        build = _build(
            buses, [dict(ln) for ln in lines], elements=copy_elements(elements)
        )
        opts = EquivalentOptions(
            equivalent="kron", flowgates=str(csv_path), flowgate_injections=inj
        )
        _net, extra = finish_reduction(build, dict(group), opts)
        assert extra["flowgates"]["injections"] is inj
        skipped = extra["flowgates"]["skipped_batteries"]
        ucs = build.planning["system"]["user_constraint_array"]
        exprs[inj] = ucs[0]["expression"]
        demands = {d["name"]: d for d in build.planning["system"]["demand_array"]}
    corridor = "line(1).flow"
    assert corridor in exprs[False] and "generator" not in exprs[False]
    # M's injections reach A over the M-A line: +1 per MW generated at M,
    # -1 per MW of load at M (the part moved to A; the part at G adds 0)
    with_inj = exprs[True]
    assert "1 * generator(2).generation" in with_inj
    assert "generator(1)" not in with_inj
    assert with_inj.startswith("-1 * battery(1).charge + 1 * battery(1).discharge")
    # a battery with an active schedule is left out (gtopt cannot resolve it
    # while it is out of service)
    assert "battery(2)" not in with_inj
    assert skipped == ["planned"]
    on_a = [d for d in demands.values() if d["bus"] == "A 220"]
    assert on_a and f"- 1 * demand({on_a[0]['uid']}).load" in with_inj


def copy_elements(elements: dict[str, list[dict[str, Any]]]) -> dict[str, Any]:
    return {k: [dict(x) for x in v] for k, v in elements.items()}
