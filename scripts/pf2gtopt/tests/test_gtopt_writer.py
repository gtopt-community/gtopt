# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Planning writer: arrays, dispatch modes, options."""

from __future__ import annotations

from collections import Counter

from typing import Any

import pytest

from pf2gtopt.gtopt_writer import (
    WriterOptions,
    build_options,
    build_planning,
    kv_bridge,
    line_impedance_units,
    name_rating_mismatches,
    radial_overloads,
    resolve_line_kv,
    slack_range,
)
from pf2gtopt.dgs_reader import DgsFile
from pf2gtopt.network import (
    Branch,
    Bus,
    ConvertOptions,
    Load,
    Network,
    Unit,
    extract_network,
)
from pf2gtopt.repairs import RepairOptions, repair_network


def _by_name(items: list[dict[str, Any]]) -> dict[str, dict[str, Any]]:
    return {i["name"]: i for i in items}


def test_opf_planning(synthetic_net: Network) -> None:
    planning, maps = build_planning(synthetic_net, WriterOptions(name="syn"))
    system = planning["system"]
    half, _ = build_planning(synthetic_net, WriterOptions(rating_pf=0.5))
    l1 = _by_name(half["system"]["line_array"])["L1"]
    assert l1["tmax_ab"] == pytest.approx(0.5 * l1["smax"], rel=1e-5)  # MW
    assert system["name"] == "syn"
    assert len(system["bus_array"]) == 8
    assert len(system["line_array"]) == 13
    buses = _by_name(system["bus_array"])
    assert buses["G1T"]["type"] == "slack" and buses["G1T"]["reference_theta"] == 0.0
    assert buses["TR3_star"]["description"] == "3-winding star point"
    assert "substation=S1; Norte" in buses["B1"]["description"]
    lines = _by_name(system["line_array"])
    assert lines["L1"]["tmax_ab"] == pytest.approx(823.071, rel=1e-5)
    assert lines["L1"]["smax"] == pytest.approx(823.071, rel=1e-5)  # MVA
    assert lines["TR1"]["tap_ratio"] == pytest.approx(1.025)
    assert "tap_ratio" not in lines["L1"]
    assert lines["GSU1"]["phase_shift_deg"] == pytest.approx(0.0202, abs=1e-4)
    assert "tmax_ab" not in lines["Z1"]
    gens = _by_name(system["generator_array"])
    assert gens["G1"]["pmin"] == 100.0 and gens["G1"]["pmax"] == 400.0
    assert gens["Grid"]["gcost"] == 10.0
    assert (gens["inj_LdNeg"]["pmin"], gens["inj_LdNeg"]["pmax"]) == (0.0, 15.0)
    assert gens["BESS1"]["pmin"] == 0.0
    demands = _by_name(system["demand_array"])
    assert demands["Ld1"]["lmax"] == [[120.0]] and demands["Ld1"]["qload"] == 30.0
    assert "qload" not in demands["LdIC"]
    assert not any(n.startswith("chg_") for n in demands)
    assert maps.bus[synthetic_net.units[0].bus] == buses["G1T"]["uid"]
    assert maps.line[("ElmTr3", "711")] == [8, 9, 10]
    assert maps.generator[("ElmLod", "1604")] == gens["inj_LdNeg"]["uid"]
    opts = planning["options"]["model_options"]
    assert opts["line_losses_mode"] == "none" and opts["use_kirchhoff"]
    assert "demand_fail_cost" not in opts and "ac_check" not in opts
    assert planning["simulation"]["block_array"][0]["duration"] == 1


def test_fixed_dispatch(synthetic_net: Network) -> None:
    planning, _ = build_planning(
        synthetic_net,
        WriterOptions(
            dispatch="fixed", xnet_cost=50.0, ac_check="report", ac_q_limits=False
        ),
    )
    system = planning["system"]
    gens = _by_name(system["generator_array"])
    slack = slack_range(synthetic_net)
    assert slack == pytest.approx(684.0 + 237.0 + 15.0 + 20.0 + 1.0)  # |p0|s + |load|s
    assert (gens["G1"]["pmin"], gens["G1"]["pmax"]) == (0.0, slack)  # reference
    assert gens["G2"]["pmin"] == gens["G2"]["pmax"] == 80.0
    assert gens["Grid"]["pmin"] == gens["Grid"]["pmax"] == 0.0
    assert gens["Grid"]["gcost"] == 50.0
    assert gens["SVC"]["pmax"] == 0.0
    assert gens["inj_LdNeg"]["pmin"] == gens["inj_LdNeg"]["pmax"] == 15.0
    assert gens["BESS1"]["pmax"] == 0.0
    demands = _by_name(system["demand_array"])
    assert demands["chg_BESS1"]["lmin"] == demands["chg_BESS1"]["lmax"] == [[10.0]]
    absorb = demands["absorb_G1"]
    assert absorb["lmax"] == [[slack]] and absorb["sink_price"] == 0.0
    assert "fcost" not in absorb
    assert absorb["bus"] == gens["G1"]["bus"]
    assert all("tmax_ab" not in ln for ln in system["line_array"])
    opts = planning["options"]["model_options"]
    assert opts["ac_check"] == "report" and opts["ac_check_q_limits"] is False


def test_single_bus_and_options(synthetic_net: Network) -> None:
    opt = WriterOptions(
        single_bus=True,
        demand_fail_cost=500.0,
        line_losses_mode="adaptive",
        ac_check="report",
    )
    planning, _ = build_planning(synthetic_net, opt)
    assert "line_array" not in planning["system"]
    model = build_options(opt)["model_options"]
    assert model["use_single_bus"] and not model["use_kirchhoff"]
    assert model["demand_fail_cost"] == 500.0
    assert model["line_losses_mode"] == "adaptive"
    assert "ac_check_q_limits" not in model
    # copper plate: no lines, so no impedance convention to declare
    assert "line_impedance_units" not in planning["options"]["model_options"]


def test_kv_bridge() -> None:
    """A line between 110 and 100 kV labels gets the kV ratio as a tap."""
    assert kv_bridge("line", 110.0, 100.0) == (100.0, pytest.approx(100 / 110))
    assert kv_bridge("series_capacitor", 13.2, 13.8) == (
        13.8,
        pytest.approx(13.8 / 13.2),
    )
    assert kv_bridge("line", 220.0, 220.0) is None
    assert kv_bridge("transformer", 220.0, 13.8) is None
    assert kv_bridge("impedance", 110.0, 100.0) is None
    assert kv_bridge("line", 0.0, 100.0) is None


def test_kv_bridge_in_planning(
    synthetic_net: Network, caplog: pytest.LogCaptureFixture
) -> None:
    """The planning carries the bridge; the physics is the PowerFactory one."""
    br = next(b for b in synthetic_net.branches if b.kind == "line")
    kv_a = synthetic_net.buses[br.bus_a].kv
    synthetic_net.buses[br.bus_b].kv = kv_a * 0.9
    with caplog.at_level("WARNING"):
        planning, _ = build_planning(synthetic_net, WriterOptions())
    line = next(ln for ln in planning["system"]["line_array"] if ln["name"] == br.name)
    assert line["voltage"] == pytest.approx(kv_a * 0.9)
    assert line["tap_ratio"] == pytest.approx(0.9)
    assert "join buses of different kV" in caplog.text


def test_line_impedance_units_declared(synthetic_net: Network) -> None:
    """Every line is written in ohm at its kV: the planning says so."""
    planning, _ = build_planning(synthetic_net, WriterOptions())
    model = planning["options"]["model_options"]
    assert model["line_impedance_units"] == "ohm_kv"
    assert all(ln["voltage"] > 0.0 for ln in planning["system"]["line_array"])


def test_line_impedance_units_low_voltage_cable() -> None:
    """A 0.4 kV collector cable in ohm is still ohm_kv (not per unit)."""
    lines = [
        {"name": "220 kV line", "voltage": 220.0, "reactance": 10.0},
        {"name": "0.4 kV cable", "voltage": 0.4, "reactance": 2.67e-4},
    ]
    assert line_impedance_units(lines) == "ohm_kv"


def test_line_impedance_units_missing_voltage(
    caplog: pytest.LogCaptureFixture,
) -> None:
    """A line without a kV leaves the convention undeclared, with a warning."""
    lines = [
        {"name": "ok", "voltage": 66.0},
        {"name": "no kv", "voltage": 0.0},
        {"name": "unset"},
    ]
    with caplog.at_level("WARNING"):
        assert line_impedance_units(lines) is None
    assert "2 line(s) without a voltage" in caplog.text
    assert "'no kv'" in caplog.text
    assert line_impedance_units([]) is None
    model = build_options(WriterOptions(), "ohm_kv")["model_options"]
    assert model["line_impedance_units"] == "ohm_kv"
    assert "line_impedance_units" not in build_options(WriterOptions())["model_options"]


def test_unique_names(synthetic_net: Network) -> None:
    synthetic_net.units[1].name = synthetic_net.units[0].name
    synthetic_net.units[2].name = ""
    planning, _ = build_planning(synthetic_net, WriterOptions())
    names = [g["name"] for g in planning["system"]["generator_array"]]
    assert names[1] == names[0] + "#2"
    assert names[2] == "ElmSym_3"


def _radial_net() -> Network:
    """b1 = b2 - b3 ring is meshed; b2 - t - b4 - c - b5 radial (BESS leg)."""
    net = Network()
    for key in ("b1", "b2", "b3", "b4", "b5"):
        net.buses[key] = Bus(key=key, name=key, kv=66.0, terminals=[key])

    def br(name: str, a: str, b: str, rate: float | None) -> Branch:
        return Branch("ElmLne", name, name, "line", a, b, 66.0, 0.1, 1.0, rate_mva=rate)

    net.branches = [
        br("l12", "b1", "b2", 100.0),
        br("l23", "b2", "b3", 100.0),
        br("l13", "b1", "b3", 1.0),  # meshed: never checked
        br("tr_leg", "b2", "b4", 5.5),
        br("cable", "b4", "b5", 50.0),
    ]
    net.units = [
        Unit("ElmGenstat", "u5", "bess", "static", "b5", 0.0, 50.0, 40.8),
        Unit("ElmSym", "u1", "g1", "sync", "b1", 0.0, 500.0, 100.0),
    ]
    net.loads = [Load("ElmLod", "d4", "d4", "b4", 1.0, 0.0)]
    return net


def test_radial_overloads(caplog: pytest.LogCaptureFixture) -> None:
    """A 40.8 MW unit behind a 5.5 MVA leg is reported, the ring is not."""
    net = _radial_net()
    with caplog.at_level("WARNING"):
        found = radial_overloads(net)
    assert [f.branch for f in found] == ["tr_leg"]
    assert found[0].flow_mw == pytest.approx(39.8)  # 40.8 MW - 1 MW load
    assert found[0].rate_mva == pytest.approx(5.5)
    assert "1 radial branch(es) carry more than 1.5 x their rating" in caplog.text
    assert "'tr_leg' 39.8 MW through 5.5 MVA" in caplog.text
    # the cable (40.8 MW through 50 MVA) is within its rating
    assert radial_overloads(net, factor=0.5)[1].branch == "cable"


def test_radial_overloads_none(caplog: pytest.LogCaptureFixture) -> None:
    """No overload, no rating, a parallel leg: nothing reported."""
    net = _radial_net()
    net.branches[3].rate_mva = None
    with caplog.at_level("WARNING"):
        assert not radial_overloads(net)
    assert "radial branch" not in caplog.text
    net = _radial_net()
    net.branches.append(net.branches[3])  # a parallel leg: split unknown
    assert not radial_overloads(net)


def test_radial_overloads_in_planning(
    synthetic_net: Network, caplog: pytest.LogCaptureFixture
) -> None:
    """build_planning runs the check (the synthetic case has none)."""
    with caplog.at_level("WARNING"):
        build_planning(synthetic_net, WriterOptions())
    assert "radial branch(es)" not in caplog.text


def test_name_rating_mismatches(caplog: pytest.LogCaptureFixture) -> None:
    """A '5.5MVA' unit rated 60.5 MVA by its type is reported."""
    net = Network()

    def tr(name: str, pf_id: str, rate: float | None) -> Branch:
        return Branch(
            "ElmTr3",
            pf_id,
            name,
            "transformer",
            "a",
            "b",
            22.0,
            0.0,
            1.0,
            rate_mva=rate,
        )

    net.branches = [
        tr("TR BESS 22/0.55/0.55kV 5.5MVA_hv", "t1", 60.5),
        tr("TR BESS 22/0.55/0.55kV 5.5MVA_mv", "t1", 30.25),
        tr("TR OK 220/66kV 75 MVA", "t2", 75.0),
        tr("TR SMALL 66/13.2kV 30MVA", "t3", 12.0),
        tr("TR NONAME 66/13.2kV", "t4", 12.0),
        tr("TR NORATE 2,5 MVA", "t5", None),
    ]
    with caplog.at_level("WARNING"):
        found = name_rating_mismatches(net)
    assert [f.transformer for f in found] == [
        "TR BESS 22/0.55/0.55kV 5.5MVA",
        "TR SMALL 66/13.2kV 30MVA",
    ]
    assert found[0].name_mva == pytest.approx(5.5)
    assert found[0].rate_mva == pytest.approx(60.5)
    assert "2 transformer(s) rated more than 1.5 x off" in caplog.text
    assert "5.50 MVA in the name, 60.50 MVA rated" in caplog.text
    caplog.clear()
    with caplog.at_level("WARNING"):
        assert not name_rating_mismatches(Network())
    assert not caplog.text


def test_pq_units_keep_load_flow_q(caplog: pytest.LogCaptureFixture) -> None:
    """A unit holding no voltage keeps its q0; a PV unit its range."""
    net = _radial_net()
    net.units[0].q0, net.units[0].qmin, net.units[0].qmax = 3.5, -10.0, 10.0
    net.units[1].vset, net.units[1].q0 = 1.02, 40.0
    net.units[1].qmin, net.units[1].qmax = -100.0, 200.0
    with caplog.at_level("INFO"):
        planning, _ = build_planning(net, WriterOptions())
    gens = _by_name(planning["system"]["generator_array"])
    assert gens["bess"]["qmin"] == gens["bess"]["qmax"] == pytest.approx(3.5)
    assert gens["g1"]["qmin"] == pytest.approx(-100.0)
    assert gens["g1"]["qmax"] == pytest.approx(200.0)
    assert "1 PQ unit(s) at their load-flow Q" in caplog.text
    # the behaviour before: the capability range
    net = _radial_net()
    net.units[0].q0, net.units[0].qmin, net.units[0].qmax = 3.5, -10.0, 10.0
    planning, _ = build_planning(net, WriterOptions(pq_fixed_q=False))
    gens = _by_name(planning["system"]["generator_array"])
    assert gens["bess"]["qmin"] == pytest.approx(-10.0)
    assert gens["bess"]["qmax"] == pytest.approx(10.0)


def test_stab_network_per_unit(synthetic_net: Network) -> None:
    from pf2gtopt.stab_network import _pu, build_stab_network  # noqa: PLC0415

    repair_network(synthetic_net, RepairOptions(island="all"))
    planning, maps = build_planning(synthetic_net, WriterOptions())
    stab = build_stab_network(synthetic_net, maps, "syn", s_base=100.0)
    case = stab.case
    assert case["options"] == {"name": "syn", "s_base": 100.0, "f_base": 50.0}
    sys_ = planning["system"]
    assert [b["uid"] for b in case["bus_array"]] == [
        b["uid"] for b in sys_["bus_array"]
    ]
    lines = {ln["uid"]: ln for ln in sys_["line_array"]}
    for ln in case["line_array"]:
        ref = lines[ln["uid"]]
        kv = ref["voltage"]
        assert ln["x"] == pytest.approx(ref["reactance"] * 100.0 / kv**2, rel=1e-6)
        assert ln.get("tap", 1.0) == pytest.approx(ref.get("tap_ratio", 1.0))
    # the slack buses are the planning's reference buses
    refs = {b["uid"] for b in sys_["bus_array"] if "reference_theta" in b}
    assert {b["uid"] for b in case["bus_array"] if b.get("type") == "slack"} == refs
    assert all(("v_set" in g) != ("qgen" in g) for g in case["generator_array"])
    # D12: every stability uid exists in the planning, same array
    plan_gens = {g["uid"]: g["name"] for g in sys_["generator_array"]}
    plan_dems = {d["uid"]: d["name"] for d in sys_["demand_array"]}
    assert all(plan_gens[g["uid"]] == g["name"] for g in case["generator_array"])
    assert all(plan_dems[d["uid"]] == d["name"] for d in case["demand_array"])
    assert all(d["p"] >= 0.0 for d in case["demand_array"])
    inj = [g for g in case["generator_array"] if g["name"].startswith("inj_")]
    assert inj and all(g["pgen"] > 0.0 for g in inj)
    assert any(r["kind"] == "pgen_fallback" for r in stab.repairs)
    with pytest.raises(ValueError, match="voltage level"):
        _pu(1.0, 0.0, 100.0)


def test_repairs_reach_the_planning(synthetic_dgs: DgsFile) -> None:
    from pf2gtopt.stab_network import build_stab_network  # noqa: PLC0415

    synthetic_net = extract_network(
        synthetic_dgs, ConvertOptions(keep_dead_islands=True)
    )
    n_all = len(synthetic_net.buses)
    res = repair_network(
        synthetic_net, RepairOptions(island="main", z_min=10.0, z_min_tap=10.0)
    )
    assert len(synthetic_net.buses) < n_all
    kinds = Counter((r.element, r.kind) for r in res.repairs)
    assert kinds[("bus", "outside_island")] == n_all - len(synthetic_net.buses)
    assert kinds[("line", "z_floor")] == len(synthetic_net.branches)
    wopt = WriterOptions(repair_notes=res.descriptions())
    planning, maps = build_planning(synthetic_net, wopt)
    stab = build_stab_network(synthetic_net, maps, "syn", repairs=res.records())
    sys_ = planning["system"]
    # the planning holds exactly the repaired network of the stability case
    assert {b["uid"] for b in sys_["bus_array"]} == {
        b["uid"] for b in stab.case["bus_array"]
    }
    plan = {ln["uid"]: ln for ln in sys_["line_array"]}
    for ln in stab.case["line_array"]:
        kv = plan[ln["uid"]]["voltage"]
        assert plan[ln["uid"]]["resistance"] == 0.0
        assert plan[ln["uid"]]["reactance"] == pytest.approx(10.0 * kv**2 / 100.0)
        assert ln["x"] == pytest.approx(10.0)
        assert plan[ln["uid"]]["description"].startswith("repair z_floor: |z|")
    recs = stab.repairs
    floors = [r for r in recs if r["kind"] == "z_floor"]
    assert floors and all(r["uid"] in plan for r in floors)
    assert all("uid" not in r for r in recs if r["kind"] == "outside_island")
    assert sum(b.get("type") == "slack" for b in stab.case["bus_array"]) == 1
    with pytest.raises(ValueError, match="main or all"):
        repair_network(synthetic_net, RepairOptions(island="largest"))


def test_repairs_off(synthetic_net: Network) -> None:
    res = repair_network(
        synthetic_net, RepairOptions(island="all", z_min=0.0, z_min_tap=0.0)
    )
    assert not [r for r in res.repairs if r.kind in ("z_floor", "outside_island")]
    synthetic_net.branches[0].kv = 0.0
    assert not [
        r
        for r in repair_network(synthetic_net, RepairOptions()).repairs
        if r.kind == "z_floor" and r.obj is synthetic_net.branches[0]
    ]


def test_reference_repairs(synthetic_net: Network) -> None:
    for bus in synthetic_net.buses.values():
        bus.reference = False
    for u in synthetic_net.units:
        u.reference = False
    res = repair_network(synthetic_net, RepairOptions())
    added = [r for r in res.repairs if r.kind == "reference_added"]
    assert len(added) == 1
    ref_bus = next(b for b in synthetic_net.buses.values() if b.reference)
    assert any(u.reference and u.bus == ref_bus.key for u in synthetic_net.units)
    for bus in synthetic_net.buses.values():
        bus.reference = False
    for bus in list(synthetic_net.buses.values())[:2]:
        bus.reference = True
    for u in synthetic_net.units:
        u.reference = True
    synthetic_net.branches[0].note = "tie (no impedance data)"
    synthetic_net.branches[1].note = "line-data: Infotécnica section 7"
    again = repair_network(synthetic_net, RepairOptions())
    kinds = Counter(r.kind for r in again.repairs)
    assert kinds["reference_demoted"] == 1
    assert sum(b.reference for b in synthetic_net.buses.values()) == 1
    ref_key = next(k for k, b in synthetic_net.buses.items() if b.reference)
    assert all(u.bus == ref_key for u in synthetic_net.units if u.reference)
    assert kinds["missing_impedance_tie"] == 1
    data = next(r for r in again.repairs if r.kind == "line_data")
    assert data.detail == "Infotécnica section 7"
    _, maps = build_planning(
        synthetic_net, WriterOptions(repair_notes=again.descriptions())
    )
    demoted = next(r for r in again.records() if r["kind"] == "reference_demoted")
    assert demoted["uid"] in maps.bus.values()


def test_declare_impedance_units(synthetic_net: Network) -> None:
    # every line has a kV: declared without the flag (line_impedance_units)
    plain, _ = build_planning(synthetic_net, WriterOptions())
    assert plain["options"]["model_options"]["line_impedance_units"] == "ohm_kv"
    decl, _ = build_planning(synthetic_net, WriterOptions(declare_impedance_units=True))
    assert decl["options"]["model_options"]["line_impedance_units"] == "ohm_kv"
    single, _ = build_planning(
        synthetic_net, WriterOptions(declare_impedance_units=True, single_bus=True)
    )
    assert "line_impedance_units" not in single["options"]["model_options"]


def _kv_net(line_kv: float, kv_a: float, kv_b: float) -> Network:
    """One line ``l1`` between ``a`` and ``b`` (a unit and a load)."""
    net = Network()
    net.buses["a"] = Bus(key="a", name="a", kv=kv_a, terminals=["a"])
    net.buses["b"] = Bus(key="b", name="b", kv=kv_b, terminals=["b"])
    net.branches = [Branch("ElmLne", "l1", "l1", "line", "a", "b", line_kv, 0.1, 1.0)]
    net.units = [Unit("ElmSym", "u1", "g1", "sync", "a", 0.0, 100.0, 10.0)]
    net.loads = [Load("ElmLod", "d1", "d1", "b", 10.0, 0.0)]
    return net


def test_line_kv_own(caplog: pytest.LogCaptureFixture) -> None:
    """A line with its own kV keeps it, whatever its buses say."""
    net = _kv_net(220.0, 0.0, 0.0)
    with caplog.at_level("WARNING"):
        planning, _ = build_planning(net, WriterOptions())
    (line,) = planning["system"]["line_array"]
    assert line["voltage"] == pytest.approx(220.0)
    assert "nominal kV of their terminal bus" not in caplog.text


@pytest.mark.parametrize(("kv_a", "kv_b"), [(110.0, 110.0), (110.0, 0.0), (0.0, 110.0)])
def test_line_kv_bus_fallback(
    caplog: pytest.LogCaptureFixture, kv_a: float, kv_b: float
) -> None:
    """A line without kV takes its from-bus kV (the to-bus one when the
    from-bus has none), with one warning that lists the line."""
    net = _kv_net(0.0, kv_a, kv_b)
    with caplog.at_level("WARNING"):
        assert resolve_line_kv(net) == ["l1"]
        planning, _ = build_planning(net, WriterOptions())
    (line,) = planning["system"]["line_array"]
    assert line["voltage"] == pytest.approx(110.0)
    assert net.branches[0].kv == pytest.approx(110.0)
    assert planning["options"]["model_options"]["line_impedance_units"] == "ohm_kv"
    msgs = [r.getMessage() for r in caplog.records]
    hits = [m for m in msgs if "nominal kV of their terminal bus" in m]
    assert hits == [
        "1 line(s) without a kV of their own take the nominal kV of "
        "their terminal bus: l1"
    ]


def test_line_kv_bus_mismatch_is_a_transformer() -> None:
    """No line kV and buses of different kV: a misclassified transformer."""
    net = _kv_net(0.0, 220.0, 110.0)
    with pytest.raises(ValueError, match=r"line 'l1'.*misclassified transformer"):
        build_planning(net, WriterOptions())


def test_line_kv_missing_everywhere() -> None:
    """No kV on the line nor on its buses: an error naming the line."""
    net = _kv_net(0.0, 0.0, 0.0)
    with pytest.raises(ValueError, match=r"line 'l1' without a voltage level"):
        build_planning(net, WriterOptions())
