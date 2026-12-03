# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Voltage-level layering of the decomposed VAD study (no gtopt binary)."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from opendss2gtopt import vad_decomp as vd
from opendss2gtopt import vad_decomp_run as vr
from opendss2gtopt import vad_layers as vl

from .vad_fake import FakeGtopt


@pytest.fixture(name="mesh")
def _mesh() -> dict[str, Any]:
    return vl.network_planning(
        vl.meshed_example_spec(lv_per_mv=1, lv_buses=3), vd.DecompOptions()
    )


def _sys(lines: list[tuple[str, str]], loads: tuple[str, ...] = ()) -> dict[str, Any]:
    buses = sorted({b for ln in lines for b in ln})
    return {
        "bus_array": [
            {
                "uid": i + 1,
                "name": b,
                "voltage": 0.4 if b.startswith("l") else 13.2,
                **({"reference_theta": 0.0} if b == "r" else {}),
            }
            for i, b in enumerate(["r"] + [b for b in buses if b != "r"])
        ],
        "line_array": [
            {"uid": i + 1, "name": f"{a}-{b}", "bus_a": a, "bus_b": b}
            for i, (a, b) in enumerate(lines)
        ],
        "demand_array": [
            {"uid": i + 1, "name": f"d{b}", "bus": b} for i, b in enumerate(loads)
        ],
    }


def test_topology_bridges_and_radial() -> None:
    # r - a - b - a (loop r? no): ring a-b-c-a below r, radial tail c-l1-l2
    s = _sys(
        [
            ("r", "a"),
            ("a", "b"),
            ("b", "c"),
            ("c", "a"),
            ("c", "l1"),
            ("l1", "l2"),
            ("l1", "l2"),
        ],
        loads=("l2",),
    )
    t = vl.topology(s)
    assert t.root == "r"
    assert t.bridge["a"] and t.bridge["l1"] and t.bridge["l2"]
    assert not t.bridge.get("b") or not t.radial["b"]
    assert t.radial["l1"] and not t.radial["a"]
    assert t.subtree("l1") == ["l1", "l2"]
    assert t.max_kv["l1"] == pytest.approx(0.4) and t.loads["a"] == 1
    assert vl.select_heads(s, max_kv=1.0) == ["l1"]
    # 13.2 kV allowed, but a's subtree holds the ring: still l1
    assert vl.select_heads(s, max_kv=20.0) == ["l1"]
    assert vl.select_heads(s, heads=["l2"]) == ["l2"]
    for bad, msg in (
        ("zz", "not in"),
        ("r", "single branch"),
        ("a", "meshed"),
        ("b", "single branch"),
    ):
        with pytest.raises(ValueError, match=msg):
            vl.select_heads(s, heads=[bad])
    with pytest.raises(ValueError, match="max_kv"):
        vl.select_heads(s)
    no_ref = _sys([("x", "y")])
    no_ref["bus_array"][0].pop("reference_theta")
    assert vl.reference_bus(no_ref) == "r"


def test_split_meshed_example(mesh: dict[str, Any]) -> None:
    opt = vd.DecompOptions()
    system = mesh["system"]
    heads = vl.select_heads(system, max_kv=1.0)
    assert sorted(heads) == [f"mv{i}_lv1" for i in range(1, 5)]
    net, cases = vl.split_planning(mesh, opt, heads)
    assert net.model == "kirchhoff" and set(net.attach.values()) == set(heads)
    up_buses = {b["name"] for b in net.system["bus_array"]}
    assert set(heads) <= up_buses and "mv1_lv1_1" not in up_buses
    up_lines = {ln["name"] for ln in net.system["line_array"]}
    assert {"mt1", "at3", "tr1", "mv1_lv1_tr"} <= up_lines
    assert not any(ln.startswith("mv1_lv1_1") for ln in up_lines)
    nbus = sum(len(c.planning["system"]["bus_array"]) - 1 for c in cases)  # - head_src
    assert nbus + len(up_buses) - len(heads) == len(system["bus_array"])
    nd = sum(len(c.planning["system"]["demand_array"]) for c in cases)
    assert nd + len(net.system["demand_array"]) == len(system["demand_array"])
    fc = cases[0]
    assert fc.tag == vl.feeder_tag(fc.head_bus)
    names = [g["name"] for g in fc.planning["system"]["generator_array"]]
    assert vd.SOURCE in names
    assert fc.head_kv == pytest.approx(0.4)
    # the upstream case: DC Kirchhoff, equivalents at the LV heads
    hp = [vd.HeadProfile(c.tag, [0.2] * 24, [0.05] * 24) for c in cases]
    up = vd.build_upstream(opt, fc.planning, hp, net=net)
    mo = up["options"]["model_options"]
    assert "network_model" not in mo and mo["use_kirchhoff"]
    eq = [d for d in up["system"]["demand_array"] if d["name"].endswith("_eq1")]
    assert {d["bus"] for d in eq} == set(heads)
    with pytest.raises(ValueError, match="overlaps"):
        vl.split_planning(mesh, opt, [heads[0], heads[0]])


def test_upstream_lindistflow_fixes_heads(mesh: dict[str, Any]) -> None:
    opt = vd.DecompOptions()
    heads = vl.select_heads(mesh["system"], max_kv=1.0)
    net, cases = vl.split_planning(
        mesh, opt, heads, model="lindistflow", fix_head_voltage=True
    )
    up = vd.build_upstream(opt, cases[0].planning, [], net=net)
    assert up["options"]["model_options"]["network_model"] == "lindistflow"
    fixed = {
        b["name"]
        for b in up["system"]["bus_array"]
        if "vmin_pu" in b and b["vmin_pu"] == b.get("vmax_pu") == opt.head_pu
    }
    assert fixed == set(heads)
    net.model = "nope"
    with pytest.raises(ValueError, match="upstream model"):
        vd.build_upstream(opt, cases[0].planning, [], net=net)


def test_monolithic_and_master_on_mesh(mesh: dict[str, Any], tmp_path: Path) -> None:
    opt = vd.DecompOptions()
    heads = vl.select_heads(mesh["system"], max_kv=1.0)
    net, cases = vl.split_planning(mesh, opt, heads)
    mono = vd.build_monolithic(opt, cases, net)
    assert mono["options"]["model_options"]["network_model"] == "lindistflow"
    links = [
        ln for ln in mono["system"]["line_array"] if ln["name"].endswith("head_link")
    ]
    assert {ln["bus_a"] for ln in links} == set(heads)
    uids = [ln["uid"] for ln in mono["system"]["line_array"]]
    assert len(uids) == len(set(uids))
    hp = [vd.HeadProfile(c.tag, [0.2] * 24, [0.0] * 24) for c in cases]
    cuts = {c.tag: [vd.Cut(1.0, [0.2] * 24, [-50.0] * 24)] for c in cases}
    m = vd.build_upstream(opt, cases[0].planning, hp, cuts=cuts, net=net)
    dn = {g["name"]: g["bus"] for g in m["system"]["generator_array"]}
    assert dn[vd.dn_name(cases[0].tag)] == net.bus_of(cases[0].tag)
    res = vr.run_study(
        cases,
        opt,
        FakeGtopt(tmp_path),
        methods=["two-pass", "benders"],
        mip=False,
        price_iters=1,
        net=net,
    )
    assert res[0].total == pytest.approx(res[1].total)
    assert any(k.startswith("tr") or k.startswith("mv") for k in res[0].built)


def test_load_upstream_json_and_dss(tmp_path: Path) -> None:
    opt = vd.DecompOptions()
    net0 = vd.substation_net(opt)
    path = tmp_path / "up.json"
    path.write_text(
        json.dumps(
            {
                "options": {
                    "model_options": {
                        "network_model": "lindistflow",
                        "loss_segments": 4,
                    }
                },
                "system": net0.system,
            }
        ),
        encoding="utf-8",
    )
    net = vl.load_upstream(path, {"a": vd.UP_MV})
    assert net.bus_of("a") == vd.UP_MV and net.model_options == {"loss_segments": 4}
    bare = tmp_path / "bare.json"
    bare.write_text(json.dumps(net0.system), encoding="utf-8")
    assert vl.load_upstream(bare, {}).model_options is None
    with pytest.raises(ValueError, match="not in the upstream"):
        vl.load_upstream(path, {"a": "nowhere"})
    dss = tmp_path / "mesh.dss"
    dss.write_text(vl.meshed_example_dss(lv_per_mv=1, lv_buses=2), encoding="utf-8")
    net = vl.load_upstream(dss, {"x": "mv2"}, model="lindistflow")
    assert net.model == "lindistflow" and net.bus_of("x") == "mv2"


def test_cli_layering(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    w = tmp_path / "w"
    assert vr.main(["--network", "mesh-example", "-w", str(w), "--write-only"]) == 0
    assert (w / "upstream_network.json").is_file()
    assert len(list(w.glob("feeder_f_*.json"))) == 8
    assert (
        vr.main(
            [
                "--network",
                "mesh-example",
                "--split-at",
                "mv1_lv1,mv2_lv2",
                "-w",
                str(tmp_path / "w2"),
                "--write-only",
            ]
        )
        == 0
    )
    assert len(list((tmp_path / "w2").glob("feeder_f_*.json"))) == 2
    # a prepared planning JSON and an OpenDSS network
    planning = vl.network_planning(
        vl.meshed_example_spec(lv_per_mv=1, lv_buses=2), vd.DecompOptions()
    )
    pj = tmp_path / "net.json"
    pj.write_text(json.dumps(planning), encoding="utf-8")
    assert (
        vr.main(["--network", str(pj), "-w", str(tmp_path / "w3"), "--write-only"]) == 0
    )
    dss = tmp_path / "net.dss"
    dss.write_text(vl.meshed_example_dss(lv_per_mv=1, lv_buses=2), encoding="utf-8")
    assert (
        vr.main(["--network", str(dss), "-w", str(tmp_path / "w4"), "--write-only"])
        == 0
    )
    # errors: missing file, no subtree, feeders and network, no feeders
    assert vr.main(["--network", str(tmp_path / "x.dss"), "-w", str(w)]) == 2
    assert (
        vr.main(["--network", "mesh-example", "--split-kv", "0.1", "-w", str(w)]) == 2
    )
    assert vr.main(["synth10", "--network", "mesh-example", "-w", str(w)]) == 2
    assert vr.main(["-w", str(w)]) == 2
    # stand-alone upstream + attach
    up = tmp_path / "up.json"
    up.write_text(
        json.dumps(vd.substation_net(vd.DecompOptions()).system), encoding="utf-8"
    )
    assert (
        vr.main(
            [
                "synth10",
                "--upstream",
                str(up),
                "--attach",
                "synth10=sub_mv",
                "-w",
                str(tmp_path / "w5"),
                "--write-only",
            ]
        )
        == 0
    )
    assert (
        vr.main(
            [
                "synth10",
                "--upstream",
                str(up),
                "--attach",
                "x=sub_mv",
                "-w",
                str(w),
                "--write-only",
            ]
        )
        == 2
    )
    assert (
        vr.main(
            [
                "synth10",
                "--upstream",
                str(up),
                "--attach",
                "bad",
                "-w",
                str(w),
                "--write-only",
            ]
        )
        == 2
    )
    assert (
        vr.main(
            [
                "synth10",
                "--upstream-model",
                "kirchhoff",
                "-w",
                str(tmp_path / "w6"),
                "--write-only",
            ]
        )
        == 0
    )
    mono = json.loads((tmp_path / "w6" / "monolithic.json").read_text())
    assert mono["system"]["name"] == "vad_monolithic"
    del monkeypatch
