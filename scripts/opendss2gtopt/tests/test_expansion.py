# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for opendss2gtopt.expansion (VAD and hosting studies)."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from opendss2gtopt import main as main_mod
from opendss2gtopt.convert import build_planning
from opendss2gtopt.dss_parser import DssParser, parse_dss
from opendss2gtopt.expansion import (
    add_hosting_candidates,
    add_vad_candidates,
    crf,
    item,
    load_vad_params,
    parse_conductors,
)
from opendss2gtopt.feeders import synthetic_feeder_dss
from opendss2gtopt.network import build_network

DATA = Path(__file__).parent / "data"


def _tiny():
    net = build_network(parse_dss(DATA / "tiny_feeder.dss"))
    return net, build_planning(
        net, network_model="lindistflow", time_mode="daily", export_sink=True
    )


def test_params_and_crf() -> None:
    p = load_vad_params()
    assert p["annuity_rate"] == pytest.approx(0.06)
    assert item(p, "cfld_sen_0_5pct") == pytest.approx(795.11)
    with pytest.raises(KeyError):
        item(p, "nope")
    assert crf(0.06, 40) == pytest.approx(float(p["crf_at_6pct"]["40"]), abs=1e-5)
    assert crf(0.0, 20) == pytest.approx(0.05)
    for it in p["items"]:
        assert it["source_url"].startswith("https://")


@pytest.mark.parametrize("integer", [False, True])
def test_vad_candidates(integer: bool) -> None:
    net, planning = _tiny()
    lmax0 = planning["system"]["demand_array"][0]["lmax"][0][5]
    add_vad_candidates(planning, net, growth=2.0, integer=integer)
    s = planning["system"]
    assert s["name"].endswith("_vad")
    assert s["demand_array"][0]["lmax"][0][5] == pytest.approx(2 * lmax0)
    assert all(b["vmin_pu"] == pytest.approx(0.94) for b in s["bus_array"][1:])
    cands = [x for x in s["line_array"] if x.get("type") == "candidate"]
    assert cands and all(c["capacity"] == 0 and "wacc" not in c for c in cands)
    # one social rate: the regulated VAD rate drives annuities and discounting
    assert planning["simulation"]["annual_discount_rate"] == pytest.approx(0.06)
    assert "annual_discount_rate" not in planning["options"]
    assert all("wacc" not in b for b in s["battery_array"])
    assert all(c["economic_life"] == 40 for c in cands)
    assert all(c.get("integer_expmod", False) is integer for c in cands)
    xfs = [x for x in s["line_array"] if x.get("type") == "transformer"]
    assert xfs and all(x.get("expmod") == 2 for x in xfs if "tmax_ab" not in x)
    sub = next(x for x in s["line_array"] if x.get("expmod") == 2)
    assert "tmax_ab" not in sub and sub["economic_life"] == 30
    bess = s["battery_array"][-1]
    assert bess["name"] == "bess_nwa" and bess["capacity"] == 0
    assert bess["overnight_capcost"] == pytest.approx(400_000.0)
    assert planning["options"]["model_options"]["demand_fail_cost"] == pytest.approx(
        795.11
    )
    assert all("forced" not in d for d in s["demand_array"])


def test_vad_serve_all() -> None:
    net, planning = _tiny()
    add_vad_candidates(planning, net, serve_all=True)
    demands = planning["system"]["demand_array"]
    loads = [d for d in demands if d.get("type") != "export"]
    assert loads and all(d["forced"] is True for d in loads)
    # the substation export sink is not a load: never forced, never grown
    sink = next(d for d in demands if d.get("type") == "export")
    assert "forced" not in sink


def test_vad_replace_regulators_capacitors() -> None:
    net, planning = _tiny()
    add_vad_candidates(
        planning,
        net,
        integer=True,
        line_candidates="replace",
        regulators=1,
        discrete_taps=True,
        capacitors=2,
    )
    s = planning["system"]
    lines = {x["name"]: x for x in s["line_array"]}
    rcs = [x for x in s["line_array"] if x["name"].endswith("_rc")]
    assert rcs
    for rc in rcs:
        old = lines[rc["replaces"]]
        assert rc["resistance"] == pytest.approx(0.5 * old["resistance"])
        assert rc["expcap"] == pytest.approx(2.0 * old["tmax_ab"])
        assert rc["integer_expmod"] is True
    regs = [x for x in s["line_array"] if x["name"].endswith("_reg")]
    assert len(regs) == 1
    reg = regs[0]
    assert reg["replaces"] in lines and reg["tap_steps"] == 32
    assert reg["tap_ratio_min"] == pytest.approx(0.9)
    assert reg["tap_ratio_max"] == pytest.approx(1.1)
    assert reg["overnight_capcost"] * reg["expcap"] == pytest.approx(166000.0)
    caps = s["capacitor_array"]
    assert len(caps) == 2 and all(c["switched"] for c in caps)
    assert caps[0]["bus"] != caps[1]["bus"]
    assert all(c["integer_expmod"] and c["integer_steps"] for c in caps)
    assert caps[0]["annual_capcost"] > 0.0
    with pytest.raises(ValueError):
        add_vad_candidates(planning, net, line_candidates="nope")


def test_vad_conductor_alternatives() -> None:
    """Several conductors per section: exclusive alternatives of one line."""
    net, planning = _tiny()
    conductors = parse_conductors("2:0.5:1, 3:0.33:1.6")
    add_vad_candidates(planning, net, line_candidates="replace", conductors=conductors)
    s = planning["system"]
    lines = {x["name"]: x for x in s["line_array"]}
    rc = [x for x in s["line_array"] if x["name"].endswith("_rc")]
    rc2 = [x for x in s["line_array"] if x["name"].endswith("_rc2")]
    assert rc and len(rc2) == len(rc)
    assert not any(x["name"].endswith("_rc3") for x in s["line_array"])
    for a in rc:
        b = lines[a["name"] + "2"]
        old = lines[a["replaces"]]
        assert b["replaces"] == a["replaces"]
        assert b["expcap"] == pytest.approx(3.0 * old["tmax_ab"])
        assert b["resistance"] == pytest.approx(0.33 * old["resistance"])
        # cost per MW: 1.6x the cost on 1.5x the rating
        assert b["overnight_capcost"] * b["expcap"] == pytest.approx(
            1.6 * a["overnight_capcost"] * a["expcap"]
        )
    uids = [x["uid"] for x in s["line_array"]]
    assert len(set(uids)) == len(uids)


def test_vad_default_conductor_unchanged() -> None:
    net, p1 = _tiny()
    _, p2 = _tiny()
    add_vad_candidates(p1, net, line_candidates="replace")
    add_vad_candidates(
        p2, net, line_candidates="replace", conductors=parse_conductors("2:0.5:1")
    )
    assert p1 == p2


@pytest.mark.parametrize("text", ["", "2:0.5", "2:0:1", "a:b:c"])
def test_parse_conductors_errors(text: str) -> None:
    with pytest.raises(ValueError):
        parse_conductors(text)


def test_vad_no_path() -> None:
    """Regulators need a path to the feeder end; none -> no candidate."""
    net, planning = _tiny()
    planning["system"]["line_array"] = []
    add_vad_candidates(planning, net, regulators=2, capacitors=1)
    assert not [
        x for x in planning["system"]["line_array"] if x["name"].endswith("_reg")
    ]


def test_hosting_candidates() -> None:
    _, planning = _tiny()
    add_hosting_candidates(planning, buses=["c3", "b5"], integer=True)
    gens = [g for g in planning["system"]["generator_array"] if "host" in g["name"]]
    assert [g["bus"] for g in gens] == ["c3", "b5"]
    assert all(g["integer_expmod"] for g in gens)
    prof = planning["system"]["generator_profile_array"][-1]["profile"][0][0]
    assert len(prof) == 24 and max(prof) == pytest.approx(1.0, abs=0.01)
    assert prof[0] == 0.0
    snap = build_planning(_tiny()[0], network_model="lindistflow")
    add_hosting_candidates(snap)
    assert snap["system"]["generator_profile_array"][-1]["profile"] == [[[1.0]]]


def test_synthetic_feeder() -> None:
    text = synthetic_feeder_dss(200, seed=3)
    net = build_network(DssParser().parse_text(text))
    assert len(net.buses) == 200
    assert len(net.branches) == 199
    assert sum(x.p_mw for x in net.loads) == pytest.approx(6.0)
    assert synthetic_feeder_dss(200, seed=3) == text


@pytest.mark.parametrize("study", ["vad", "hosting"])
def test_cli_study(study: str, tmp_path: Path) -> None:
    out = tmp_path / study
    argv = [str(DATA / "tiny_feeder.dss"), "-o", str(out), "--study", study, "--mip"]
    if study == "hosting":
        argv += ["--hosting-buses", "c3"]
    else:
        argv += [
            "--line-candidates",
            "replace",
            "--regulators",
            "1",
            "--discrete-taps",
            "--capacitors",
            "1",
            "--serve-all-demand",
            "--conductors",
            "2:0.5:1,3:0.33:1.6",
        ]
    with pytest.raises(SystemExit) as exc:
        main_mod.main(argv)
    assert exc.value.code in (0, None)
    data = json.loads((out / "tiny.json").read_text())
    assert data["options"]["model_options"]["network_model"] == "lindistflow"
    forced = {
        d.get("forced", False)
        for d in data["system"]["demand_array"]
        if d.get("type") != "export"
    }
    assert forced == {study == "vad"}
    assert len(data["simulation"]["block_array"]) == 24
    if study == "vad":
        assert len(data["system"]["capacitor_array"]) == 1


def test_shortlist(tmp_path: Path) -> None:
    from opendss2gtopt.expansion import lp_build_fractions, shortlist_candidates

    net, planning = _tiny()
    add_vad_candidates(planning, net, capacitors=1)
    add_hosting_candidates(planning, buses=["c3"])
    cands = {
        x["name"]: x
        for arr in ("line_array", "capacitor_array", "generator_array", "battery_array")
        for x in planning["system"].get(arr, [])
        if "expcap" in x and x.get("capacity") == 0
    }
    first = next(n for n in cands if n.endswith("_x2"))
    out = tmp_path / "out"
    (out / "Line").mkdir(parents=True)
    uid = cands[first]["uid"]
    full = cands[first]["expcap"]
    (out / "Line" / "capainst_sol_s0_p0.csv").write_text(
        f'"scenario","stage","uid","value"\n1,1,{uid},{0.5 * full}\n'
    )
    fr = lp_build_fractions(planning, out)
    assert fr[first] == pytest.approx(0.5)
    assert all(fr[n] == 0.0 for n in cands if n != first)
    plain = json.loads(json.dumps(planning))
    dropped = shortlist_candidates(plain, fr, hops=0)
    assert first not in dropped and len(dropped) == len(cands) - 1
    assert not plain["system"].get("capacitor_array")
    assert not any(
        "host" in str(p["generator"])
        for p in plain["system"]["generator_profile_array"]
    )
    wide = json.loads(json.dumps(planning))
    assert len(shortlist_candidates(wide, fr, hops=2)) < len(dropped)


def test_cli_shortlist(tmp_path: Path) -> None:
    lp = tmp_path / "lp"
    (lp / "Line").mkdir(parents=True)
    (lp / "Line" / "capainst_sol_s0_p0.csv").write_text(
        '"scenario","stage","uid","value"\n'
    )
    out = tmp_path / "mip"
    argv = [
        str(DATA / "tiny_feeder.dss"),
        "-o",
        str(out),
        "--study",
        "vad",
        "--mip",
        "--shortlist-from",
        str(lp),
        "--shortlist-hops",
        "0",
    ]
    with pytest.raises(SystemExit) as exc:
        main_mod.main(argv)
    assert exc.value.code in (0, None)
    data = json.loads((out / "tiny.json").read_text())
    assert not [x for x in data["system"]["line_array"] if x.get("type") == "candidate"]
    keep = tmp_path / "keep"
    with pytest.raises(SystemExit) as exc:
        main_mod.main(
            [
                *argv[:2],
                str(keep),
                *argv[3:],
                "--capacitors",
                "1",
                "--shortlist-keep-reactive",
            ]
        )
    assert exc.value.code in (0, None)
    data = json.loads((keep / "tiny.json").read_text())
    assert data["system"].get("capacitor_array")


def test_shortlist_keep_reactive() -> None:
    from opendss2gtopt.expansion import shortlist_candidates

    net, planning = _tiny()
    add_vad_candidates(planning, net, capacitors=1)
    caps = [c["name"] for c in planning["system"]["capacitor_array"]]
    assert caps
    plain = json.loads(json.dumps(planning))
    shortlist_candidates(plain, {}, hops=0)
    assert not plain["system"].get("capacitor_array")
    kept = json.loads(json.dumps(planning))
    dropped = shortlist_candidates(kept, {}, hops=0, keep_reactive=True)
    assert [c["name"] for c in kept["system"]["capacitor_array"]] == caps
    assert not set(caps) & set(dropped)


def test_build_all_candidates() -> None:
    from opendss2gtopt.expansion import build_all_candidates

    net, planning = _tiny()
    add_vad_candidates(planning, net, capacitors=1, line_candidates="replace")
    lines = planning["system"]["line_array"]
    reps = {ln["replaces"]: ln for ln in lines if ln.get("replaces")}
    assert reps
    built = build_all_candidates(planning)
    names = {ln["name"] for ln in built["system"]["line_array"]}
    assert not set(reps) & names  # replaced lines are gone
    for ln in built["system"]["line_array"]:
        assert "expcap" not in ln and "replaces" not in ln
        assert ln.get("capacity", 1.0) > 0.0
    for cap in built["system"]["capacitor_array"]:
        assert cap["capacity"] > 0.0 and "expcap" not in cap
    assert planning["system"]["line_array"] is lines  # input untouched
    assert any(ln.get("replaces") for ln in planning["system"]["line_array"])
    assert build_all_candidates({"system": {"line_array": []}}) == {
        "system": {"line_array": []}
    }


def test_feasible_shortlist_widens() -> None:
    from opendss2gtopt.expansion import feasible_shortlist

    net, planning = _tiny()
    add_vad_candidates(planning, net, capacitors=1)
    n_cands = sum(
        1
        for arr in ("line_array", "capacitor_array", "battery_array")
        for x in planning["system"].get(arr, [])
        if "expcap" in x and x.get("capacity") == 0
    )
    calls: list[int] = []

    def never(_p: dict) -> bool:
        calls.append(1)
        return False

    short, dropped, hops = feasible_shortlist(planning, {}, never, hops=0, max_hops=1)
    assert hops == -1 and not dropped and calls
    got = sum(
        1
        for arr in ("line_array", "capacitor_array", "battery_array")
        for x in short["system"].get(arr, [])
        if "expcap" in x and x.get("capacity") == 0
    )
    assert got == n_cands

    short, dropped, hops = feasible_shortlist(planning, {}, lambda _p: True, hops=0)
    assert hops == 0 and dropped
    assert short["system"]["capacitor_array"]  # kept by keep_reactive
